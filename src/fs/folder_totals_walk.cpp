#include "fs/folder_totals_walk.h"

#include "fs/file_query.h"
#include "fs/gio_interop.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <dirent.h>
#include <exception>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace {
  // Callers see one snapshot per this many items, from whichever thread counted them.
  constexpr std::uint64_t kProgressInterval = 64;
  // Small folders finish before a helper thread could start, so only trees past this size are shared.
  constexpr std::size_t kParallelAfterItems = 4096;
  // Each queued folder pins its parent's descriptor; past this a thread walks the next folder itself, depth first.
  constexpr std::size_t kMaxQueuedFolders = 256;
  // Warm trees are bound by kernel CPU time. One thread per physical core (half the SMT siblings) keeps the total
  // CPU time of a single-threaded walk; more threads mostly add lock contention in the kernel.
  constexpr unsigned kMaxThreads = 8;
  unsigned walkThreads() { return std::clamp(std::thread::hardware_concurrency() / 2, 1U, kMaxThreads); }
  // Same size glibc's readdir() uses, but reused per depth instead of allocated per folder.
  constexpr std::size_t kListingBufferBytes = 32 * 1024;

  bool sameStamp(const struct stat& a, const struct stat& b) {
    return luciole::sameIdentity(a, b)
        && a.st_mtim.tv_sec == b.st_mtim.tv_sec
        && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec
        && a.st_ctim.tv_sec == b.st_ctim.tv_sec
        && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec
        && a.st_size == b.st_size;
  }
  // Native path of `name` inside `parent`, the same text Location::child() would resolve to.
  void appendChild(std::string& path, std::string_view name) {
    if (!path.ends_with('/')) {
      path += '/';
    }
    path += name;
  }
  struct DirectoryKeyHash {
    std::size_t operator()(const std::pair<dev_t, ino_t>& key) const noexcept {
      return std::hash<std::uint64_t>{}(key.second ^ (static_cast<std::uint64_t>(key.first) << 32U));
    }
  };
  // A folder held open while it or any of its subfolders is being listed. Renaming or replacing a subfolder
  // changes this folder's timestamps, so one check after the last subfolder finishes covers them all.
  class OpenFolder {
  public:
    // A null `changes` only pins the descriptor, for a root that its caller checks by path instead.
    OpenFolder(luciole::Fd fd, const struct stat& baseline, std::atomic<std::uint64_t>* changes)
        : m_fd(std::move(fd)), m_baseline(baseline), m_changes(changes) {}
    OpenFolder(const OpenFolder&) = delete;
    OpenFolder& operator=(const OpenFolder&) = delete;
    ~OpenFolder() {
      struct stat current{};
      if (m_changes && (::fstat(m_fd.get(), &current) != 0 || !sameStamp(m_baseline, current))) {
        m_changes->fetch_add(1, std::memory_order_relaxed);
      }
    }
    int get() const { return m_fd.get(); }

  private:
    luciole::Fd m_fd;
    struct stat m_baseline{};
    std::atomic<std::uint64_t>* m_changes;
  };
  // A folder still to be listed: `name` inside the pinned `parent`, opened only by the thread that lists it.
  struct FolderTask {
    std::shared_ptr<const OpenFolder> parent;
    std::string name;
    struct stat baseline{};
    std::string path;
    std::size_t depth = 0;
  };
  // Counts one thread gathered since it last reported; merged into the shared snapshot under the report lock.
  struct Tally {
    std::uint64_t bytes = 0, files = 0, folders = 0, links = 0, other = 0;
    std::uint64_t unavailable = 0, unsupported = 0, changed = 0, sinceReport = 0;
    bool overflow = false;
    std::string error;
  };
  // One listing buffer per recursion depth, since a folder walked in place interrupts its parent's listing.
  class ListingBuffers {
  public:
    std::byte* at(std::size_t level) {
      while (m_buffers.size() <= level) {
        m_buffers.push_back(std::make_unique<std::byte[]>(kListingBufferBytes));
      }
      return m_buffers[level].get();
    }

  private:
    std::vector<std::unique_ptr<std::byte[]>> m_buffers;
  };
  struct Worker {
    Tally tally;
    ListingBuffers buffers;
    std::size_t level = 0;
  };

  // Every entry costs one fstatat(); folders are additionally opened once and listed with getdents64(). Folders
  // past the first few thousand items go to a shared stack that helper threads drain, like diskus and gdu. Paths
  // are plain strings built only while another selected root can lie below, so a single-root walk never names
  // entries.
  class Walker {
  public:
    Walker(
        std::vector<luciole::DirectoryEntry> roots, const luciole::CancelToken& token,
        const std::function<void(const luciole::FolderTotalsSnapshot&)>& progress, luciole::FolderTotalsLimits limits
    )
        : m_roots(std::move(roots)), m_token(token), m_progress(progress), m_limits(limits),
          m_maxHelpers(limits.parallel ? walkThreads() - 1 : 0) {
      std::ranges::stable_sort(m_roots, {}, [](const auto& entry) { return entry.location().uri().size(); });
      for (const auto& root : m_roots) {
        if (const auto path = root.location().nativePath()) {
          m_selected.emplace(*path, &root);
        }
      }
      m_result.phase = luciole::FolderTotalsPhase::Running;
    }
    Walker(const Walker&) = delete;
    Walker& operator=(const Walker&) = delete;
    // An escaping exception still stops and joins the helpers before the state they use goes away.
    ~Walker() {
      m_failed.store(true);
      stopHelpers();
    }
    luciole::FolderTotalsSnapshot run() {
      m_progress(m_result);
      Worker worker;
      for (const auto& root : m_roots) {
        if (stopped()) {
          break;
        }
        walkRoot(root, worker);
        report(worker.tally);
      }
      stopHelpers();
      if (m_failure) {
        std::rethrow_exception(m_failure);
      }
      const std::scoped_lock lock(m_reportMutex);
      m_result.limited |= m_limited.load();
      m_result.changed += m_lateChanges.exchange(0);
      m_result.phase =
          m_token.cancelled() ? luciole::FolderTotalsPhase::Cancelled : luciole::FolderTotalsPhase::Complete;
      m_progress(m_result);
      return m_result;
    }

  private:
    void walkRoot(const luciole::DirectoryEntry& root, Worker& worker) {
      const auto location = root.location();
      try {
        if (!location.isNative() || location.isTrash()) {
          ++worker.tally.unsupported;
          return;
        }
        auto path = *location.nativePath();
        if (seenRoot(path)) {
          return;
        }
        auto pinned = luciole::checkedFd(::open(path.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC));
        const auto value = luciole::statFd(pinned.get());
        auto fd = std::make_shared<const OpenFolder>(std::move(pinned), value, nullptr);
        m_scopeDevice = value.st_dev;
        // Helpers only read these per-root values while this root's stack drains below.
        visit(worker, fd, ".", value, path, 0);
        fd.reset();
        drain(worker);
        struct stat current{};
        if (::lstat(path.c_str(), &current) != 0 || !sameStamp(value, current)) {
          ++worker.tally.changed;
        }
      } catch (const luciole::FileErrorException& error) {
        failed(worker.tally, error.error());
      }
    }
    bool seenRoot(const std::string& path) {
      const std::scoped_lock lock(m_rootsMutex);
      return m_seenRoots.contains(path);
    }
    bool stopped() {
      if (m_token.cancelled() || m_failed.load(std::memory_order_relaxed)) {
        return true;
      }
      if (m_items.load(std::memory_order_relaxed) >= m_limits.items
          || (m_limits.deadline && std::chrono::steady_clock::now() >= *m_limits.deadline)) {
        m_limited.store(true, std::memory_order_relaxed);
        return true;
      }
      return false;
    }
    // Claims one item of the limit, so parallel threads together never count more than it allows.
    bool reserveItem() {
      if (m_items.fetch_add(1, std::memory_order_relaxed) < m_limits.items) {
        return true;
      }
      m_limited.store(true, std::memory_order_relaxed);
      return false;
    }
    static void failed(Tally& tally, const luciole::FileError& error) {
      if (error.kind == luciole::FileErrorKind::Cancelled) {
        return;
      }
      if (error.kind == luciole::FileErrorKind::Changed) {
        ++tally.changed;
      } else {
        ++tally.unavailable;
      }
      // Retain only one bounded error regardless of the tree size.
      tally.error = error.message.substr(0, 256);
    }
    static void addBytes(std::uint64_t& total, std::uint64_t delta, bool& overflow) {
      if (delta > std::numeric_limits<std::uint64_t>::max() - total) {
        overflow = true;
      } else {
        total += delta;
      }
    }
    void report(Tally& tally) {
      const std::scoped_lock lock(m_reportMutex);
      addBytes(m_result.bytes, tally.bytes, m_result.overflow);
      m_result.files += tally.files;
      m_result.folders += tally.folders;
      m_result.links += tally.links;
      m_result.other += tally.other;
      m_result.unavailable += tally.unavailable;
      m_result.unsupported += tally.unsupported;
      m_result.changed += tally.changed + m_lateChanges.exchange(0, std::memory_order_relaxed);
      m_result.overflow |= tally.overflow;
      m_result.limited |= m_limited.load(std::memory_order_relaxed);
      if (!tally.error.empty()) {
        m_result.error = std::move(tally.error);
      }
      tally = {};
      // Inside the lock so snapshots stay monotonic and callers never see two threads at once; a paused
      // transfer parks here and every other thread waits behind it.
      m_progress(m_result);
    }
    void counted(Tally& tally) {
      if (++tally.sinceReport >= kProgressInterval) {
        report(tally);
      }
    }
    void validateRoot(const luciole::DirectoryEntry& root, const struct stat& value) const {
      const auto location = root.location();
      const auto details = luciole::readFileDetails(location, m_token);
      const luciole::GioPtr<GFileInfo> info(g_file_query_info(
          luciole::gioFile(location).get(), "unix::device,unix::inode", G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
          luciole::gioCancellable(m_token), nullptr
      ));
      if (m_token.cancelled()) {
        luciole::throwFileError(luciole::FileErrorKind::Cancelled, i18n::tr("common.cancelled-sentence"));
      }
      if (!info
          || !g_file_info_has_attribute(info.get(), "unix::device")
          || !g_file_info_has_attribute(info.get(), "unix::inode")
          || g_file_info_get_attribute_uint32(info.get(), "unix::device") != value.st_dev
          || g_file_info_get_attribute_uint64(info.get(), "unix::inode") != value.st_ino
          || (root.identity() && root.identity() != details.identity)
          || (root.etag() && root.etag() != details.etag)
          || (root.contentRevision && root.contentRevision != details.contentRevision)) {
        luciole::throwFileError(
            luciole::FileErrorKind::Changed, i18n::tr("fs.folder-totals-walk.selected-item-changed-reopen-properties")
        );
      }
    }
    // Only the first root needs no path below it: every other selected root is longer, so it can only be nested.
    bool tracksPaths(std::size_t depth) const { return depth == 0 || m_selected.size() > 1; }
    // Returns false when `path` is a selected root another walk already counted.
    bool claimSelected(const std::string& path, const struct stat& value) {
      const luciole::DirectoryEntry* root = nullptr;
      {
        const std::scoped_lock lock(m_rootsMutex);
        const auto found = m_selected.find(path);
        if (found == m_selected.end()) {
          return true;
        }
        if (!m_seenRoots.insert(path).second) {
          return false;
        }
        root = found->second;
      }
      validateRoot(*root, value);
      return true;
    }
    bool firstVisit(const struct stat& value) {
      const std::scoped_lock lock(m_directoriesMutex);
      return m_directories.emplace(value.st_dev, value.st_ino).second;
    }
    // `value` describes `name` inside `parent`; a folder is opened through that pair only when it is listed.
    void visit(
        Worker& worker, const std::shared_ptr<const OpenFolder>& parent, std::string_view name,
        const struct stat& value, const std::string& path, std::size_t depth
    ) {
      auto& tally = worker.tally;
      if (stopped()) {
        return;
      }
      // Another filesystem mounted inside the tree (a drive, a phone, a container layer): count the
      // mountpoint, never descend. Like du -x, so a stray mount can't blow up the total. This returns
      // before the selected-roots bookkeeping below, so an explicitly selected nested mount is still
      // fully walked when its own depth-0 root is processed.
      if (depth != 0 && S_ISDIR(value.st_mode) && value.st_dev != m_rootDev) {
        if (reserveItem()) {
          ++tally.folders;
          counted(tally);
        }
        return;
      }
      if (tracksPaths(depth) && !claimSelected(path, value)) {
        return;
      }
      if (m_limits.sameDevice && S_ISDIR(value.st_mode) && value.st_dev != m_scopeDevice) {
        ++tally.unsupported; // Nested filesystem: its contents are never traversed or counted.
        return;
      }
      if (!reserveItem()) {
        return;
      }
      if (S_ISDIR(value.st_mode)) {
        if (depth == 0) {
          m_rootDev = value.st_dev;
        }
        if (!firstVisit(value)) {
          ++tally.unavailable; // Directory alias/cycle: no duplicate subtree totals.
        } else {
          tally.folders += depth != 0; // Contents exclude the selected root folders.
          if (depth >= m_limits.depth) {
            m_limited.store(true, std::memory_order_relaxed);
          } else {
            schedule(worker, FolderTask{parent, std::string(name), value, path, depth});
          }
        }
      } else {
        if (S_ISLNK(value.st_mode)) {
          ++tally.links;
        } else if (S_ISREG(value.st_mode)) {
          ++tally.files;
        } else {
          ++tally.other;
        }
        // Special files have no meaningful content length and are never opened; link target lengths count only
        // when the caller asks, since a transfer recreates a link without writing them.
        if (S_ISREG(value.st_mode) || (S_ISLNK(value.st_mode) && m_limits.linkBytes)) {
          if (value.st_size < 0) {
            ++tally.unavailable;
          } else {
            addBytes(tally.bytes, static_cast<std::uint64_t>(value.st_size), tally.overflow);
          }
        }
      }
      counted(tally);
    }
    // Shares the folder once the tree has proven large, otherwise lists it in place.
    void schedule(Worker& worker, FolderTask task) {
      if (task.depth != 0 && m_items.load(std::memory_order_relaxed) >= kParallelAfterItems) {
        std::unique_lock lock(m_queueMutex);
        if (m_queue.size() < kMaxQueuedFolders) {
          m_queue.push_back(std::move(task));
          addHelper(lock);
          lock.unlock();
          m_queueChanged.notify_one();
          return;
        }
      }
      list(worker, task);
    }
    void addHelper(const std::unique_lock<std::mutex>&) {
      if (m_finished || m_helpers.size() >= m_maxHelpers || m_queue.size() <= m_idleHelpers) {
        return;
      }
      try {
        m_helpers.emplace_back([this] { help(); });
      } catch (const std::system_error&) {
        m_maxHelpers = m_helpers.size(); // No more threads available: the existing ones finish the walk.
      }
    }
    void list(Worker& worker, const FolderTask& task) {
      try {
        listChildren(worker, task);
      } catch (const luciole::FileErrorException& error) {
        failed(worker.tally, error.error());
      }
    }
    void listChildren(Worker& worker, const FolderTask& task) {
      if (stopped()) {
        return;
      }
      auto opened = luciole::checkedFd(
          ::openat(task.parent->get(), task.name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
      );
      // The folder was stat'ed by name before opening; refuse to count whatever replaced it in between, which
      // could even be another filesystem.
      if (!luciole::sameIdentity(task.baseline, luciole::statFd(opened.get()))) {
        ++worker.tally.changed;
        return;
      }
      const auto folder = std::make_shared<const OpenFolder>(std::move(opened), task.baseline, &m_lateChanges);
      const bool named = tracksPaths(task.depth + 1);
      std::string childPath;
      std::byte* buffer = worker.buffers.at(worker.level);
      ++worker.level;
      const struct LevelGuard {
        std::size_t& level;
        ~LevelGuard() { --level; }
      } guard{worker.level};
      while (!stopped()) {
        const auto filled = ::getdents64(folder->get(), buffer, kListingBufferBytes);
        if (filled <= 0) {
          if (filled < 0) {
            failed(worker.tally, luciole::errnoError(errno));
          }
          break;
        }
        for (ssize_t offset = 0; offset < filled && !stopped();) {
          const auto* item = reinterpret_cast<const struct dirent64*>(buffer + offset);
          offset += item->d_reclen;
          const std::string_view childName(item->d_name);
          if (childName == "." || childName == "..") {
            continue;
          }
          struct stat value{};
          if (::fstatat(folder->get(), item->d_name, &value, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT) != 0) {
            failed(worker.tally, luciole::errnoError(errno));
            continue;
          }
          if (named) {
            childPath = task.path;
            appendChild(childPath, childName);
          }
          try {
            visit(worker, folder, childName, value, childPath, task.depth + 1);
          } catch (const luciole::FileErrorException& error) {
            failed(worker.tally, error.error());
          }
        }
      }
    }
    // Lists queued folders until none are left and no thread can queue more.
    void drain(Worker& worker) {
      std::unique_lock lock(m_queueMutex);
      while (true) {
        if (m_queue.empty()) {
          if (m_active == 0) {
            m_queueChanged.notify_all();
            return;
          }
          ++m_idleHelpers;
          m_queueChanged.wait(lock, [this] { return !m_queue.empty() || m_active == 0; });
          --m_idleHelpers;
          continue;
        }
        auto task = std::move(m_queue.back());
        m_queue.pop_back();
        ++m_active;
        lock.unlock();
        list(worker, task);
        lock.lock();
        --m_active;
      }
    }
    // A helper drains each root's stack and then waits for the next root, until the walk ends.
    void help() {
      Worker worker;
      try {
        std::unique_lock lock(m_queueMutex);
        while (!m_finished) {
          if (m_queue.empty()) {
            ++m_idleHelpers;
            m_queueChanged.wait(lock, [this] { return m_finished || !m_queue.empty(); });
            --m_idleHelpers;
            continue;
          }
          auto task = std::move(m_queue.back());
          m_queue.pop_back();
          ++m_active;
          lock.unlock();
          list(worker, task);
          lock.lock();
          // Report before going idle: the walk may end as soon as no thread is active.
          if (m_queue.empty()) {
            lock.unlock();
            report(worker.tally);
            lock.lock();
          }
          if (--m_active == 0 && m_queue.empty()) {
            m_queueChanged.notify_all();
          }
        }
      } catch (...) {
        // Anything but a file error is a bug or exhaustion; stop the walk and rethrow it on the caller's thread.
        const std::scoped_lock lock(m_queueMutex);
        if (!m_failure) {
          m_failure = std::current_exception();
        }
        m_failed.store(true);
        --m_active;
        m_queueChanged.notify_all();
      }
    }
    void stopHelpers() {
      std::vector<std::jthread> helpers;
      {
        const std::scoped_lock lock(m_queueMutex);
        m_finished = true;
        helpers = std::move(m_helpers);
      }
      m_queueChanged.notify_all();
      // Joined outside the lock, which the finishing helpers still take.
    }

    std::vector<luciole::DirectoryEntry> m_roots;
    const luciole::CancelToken& m_token;
    const std::function<void(const luciole::FolderTotalsSnapshot&)>& m_progress;
    luciole::FolderTotalsLimits m_limits;
    dev_t m_rootDev = 0;
    dev_t m_scopeDevice = 0;
    std::atomic<std::size_t> m_items = 0;
    std::atomic<bool> m_limited = false;
    std::atomic<bool> m_failed = false;
    // Found by OpenFolder on whichever thread releases a folder last; declared before the queue that holds them.
    std::atomic<std::uint64_t> m_lateChanges = 0;

    std::mutex m_reportMutex;
    luciole::FolderTotalsSnapshot m_result;

    std::mutex m_rootsMutex;
    std::unordered_map<std::string, const luciole::DirectoryEntry*> m_selected;
    std::unordered_set<std::string> m_seenRoots;

    std::mutex m_directoriesMutex;
    std::unordered_set<std::pair<dev_t, ino_t>, DirectoryKeyHash> m_directories;

    std::mutex m_queueMutex;
    std::condition_variable m_queueChanged;
    std::vector<FolderTask> m_queue;
    std::size_t m_active = 0, m_idleHelpers = 0;
    bool m_finished = false;
    std::exception_ptr m_failure;
    std::size_t m_maxHelpers;
    // Last member: joining on destruction happens before anything the helpers use is destroyed.
    std::vector<std::jthread> m_helpers;
  };
} // namespace

luciole::FolderTotalsSnapshot luciole::walkFolderTotals(
    std::vector<DirectoryEntry> roots, const CancelToken& token,
    const std::function<void(const FolderTotalsSnapshot&)>& progress, FolderTotalsLimits limits
) {
  return Walker(std::move(roots), token, progress, limits).run();
}
