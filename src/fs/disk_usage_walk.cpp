#include "fs/disk_usage_walk.h"

#include "fs/file_error.h"
#include "fs/posix_fd.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {
  struct CloseDirectory {
    void operator()(DIR* value) const { ::closedir(value); }
  };

  struct DeviceInodeHash {
    std::size_t operator()(const std::pair<dev_t, ino_t>& key) const noexcept {
      const auto h1 = std::hash<std::uint64_t>{}(static_cast<std::uint64_t>(key.first));
      const auto h2 = std::hash<std::uint64_t>{}(static_cast<std::uint64_t>(key.second));
      return h1 ^ (h2 * 0x9E3779B97F4A7C15ULL + (h1 << 6U) + (h1 >> 2U));
    }
  };

  std::uint64_t allocatedBytes(const struct stat& st) {
    if (st.st_blocks <= 0) {
      return 0;
    }
    const auto blocks = static_cast<std::uint64_t>(st.st_blocks);
    constexpr std::uint64_t kBlockSize = 512ULL;
    if (blocks > std::numeric_limits<std::uint64_t>::max() / kBlockSize) {
      return std::numeric_limits<std::uint64_t>::max();
    }
    return blocks * kBlockSize;
  }

  void addSaturating(std::uint64_t& target, std::uint64_t value, bool& overflow) {
    if (value > std::numeric_limits<std::uint64_t>::max() - target) {
      target = std::numeric_limits<std::uint64_t>::max();
      overflow = true;
    } else {
      target += value;
    }
  }

  class Walker {
  public:
    Walker(
        luciole::Location root, const luciole::CancelToken& token,
        const std::function<void(const luciole::DiskUsageSnapshot&)>& progress, luciole::DiskUsageLimits limits
    )
        : m_root(std::move(root)), m_token(token), m_progress(progress), m_limits(limits) {
      m_result.root = m_root;
      m_result.phase = luciole::DiskUsagePhase::Running;
    }

    luciole::DiskUsageSnapshot run() {
      if (!m_root.isNative() || m_root.isTrash() || !m_root.nativePath()) {
        m_result.phase = luciole::DiskUsagePhase::Unsupported;
        m_result.error = i18n::tr("fs.disk-usage-walk.only-local-folders-can-be-analyzed");
        return m_result;
      }

      m_progress(m_result);
      const std::string rootPath = *m_root.nativePath();

      luciole::Fd rootFd;
      struct stat rootStat{};
      try {
        rootFd = luciole::checkedFd(::open(rootPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        rootStat = luciole::statFd(rootFd.get());
      } catch (const luciole::FileErrorException& error) {
        m_result.phase = m_token.cancelled() ? luciole::DiskUsagePhase::Cancelled : luciole::DiskUsagePhase::Error;
        m_result.error = error.error().message.substr(0, 256);
        return m_result;
      }

      m_rootDev = rootStat.st_dev;
      m_directories.emplace(rootStat.st_dev, rootStat.st_ino);

      auto tree = std::make_shared<luciole::DiskUsageTree>();
      tree->root = m_root;
      struct statvfs vfs{};
      if (::fstatvfs(rootFd.get(), &vfs) == 0 && vfs.f_frsize > 0) {
        const auto frsize = static_cast<std::uint64_t>(vfs.f_frsize);
        tree->filesystemTotalBytes = static_cast<std::uint64_t>(vfs.f_blocks) * frsize;
        tree->filesystemFreeBytes = static_cast<std::uint64_t>(vfs.f_bavail) * frsize;
      }

      luciole::DiskUsageNode rootNode;
      rootNode.name = m_root.displayName().value_or(rootPath);
      rootNode.directory = true;
      rootNode.bytes = allocatedBytes(rootStat);
      m_nodes.push_back(std::move(rootNode));
      addSaturating(m_result.bytes, m_nodes[0].bytes, m_result.overflow);
      ++m_items;

      walkDirectory(rootFd.get(), 0, 0);

      rollUpAndPack(*tree);
      m_result.bytes = tree->nodes[0].bytes;
      m_result.files = tree->nodes[0].files;
      m_result.folders = tree->nodes[0].folders;
      m_result.tree = std::move(tree);
      m_result.phase = m_token.cancelled() ? luciole::DiskUsagePhase::Cancelled : luciole::DiskUsagePhase::Complete;
      m_progress(m_result);
      return m_result;
    }

    void recordFailure(const luciole::FileError& error) {
      if (error.kind == luciole::FileErrorKind::Cancelled) {
        return;
      }
      ++m_result.unavailable;
      if (m_result.error.empty()) {
        m_result.error = error.message.substr(0, 256);
      }
    }

    void walkDirectory(int fd, std::uint32_t nodeIndex, std::size_t depth) {
      if (depth >= m_limits.depth) {
        m_result.limited = true;
        return;
      }

      const int descriptor = ::openat(fd, ".", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (descriptor < 0) {
        m_nodes[nodeIndex].unreadable = true;
        recordFailure(luciole::errnoError(errno));
        return;
      }

      const std::unique_ptr<DIR, CloseDirectory> directory(::fdopendir(descriptor));
      if (!directory) {
        const int code = errno;
        ::close(descriptor);
        m_nodes[nodeIndex].unreadable = true;
        recordFailure(luciole::errnoError(code));
        return;
      }

      while (!m_token.cancelled()) {
        errno = 0;
        const auto* item = ::readdir(directory.get());
        if (item == nullptr) {
          if (errno != 0) {
            m_nodes[nodeIndex].unreadable = true;
            recordFailure(luciole::errnoError(errno));
          }
          break;
        }
        const std::string_view nameView(item->d_name);
        if (nameView == "." || nameView == "..") {
          continue;
        }
        // Flag the limit only when an entry is actually left out.
        if (m_items >= m_limits.items) {
          m_result.limited = true;
          break;
        }

        struct stat st{};
        if (::fstatat(::dirfd(directory.get()), item->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
          recordFailure(luciole::errnoError(errno));
          continue;
        }
        if (st.st_dev != m_rootDev) {
          ++m_result.skippedMounts;
          continue;
        }

        const auto childIndex = static_cast<std::uint32_t>(m_nodes.size());
        luciole::DiskUsageNode childNode;
        childNode.name = std::string(nameView);
        childNode.parent = nodeIndex;

        if (S_ISDIR(st.st_mode)) {
          if (!m_directories.emplace(st.st_dev, st.st_ino).second) {
            ++m_result.unavailable;
            continue;
          }
          try {
            const auto childFd =
                luciole::checkedFd(::openat(::dirfd(directory.get()), item->d_name, O_PATH | O_NOFOLLOW | O_CLOEXEC));
            if (!luciole::sameIdentity(st, luciole::statFd(childFd.get()))) {
              recordFailure(luciole::errnoError(ESTALE));
              continue;
            }
            ++m_items;
            childNode.directory = true;
            childNode.bytes = allocatedBytes(st);
            m_nodes.push_back(std::move(childNode));
            ++m_result.folders;
            addSaturating(m_result.bytes, m_nodes[childIndex].bytes, m_result.overflow);
            walkDirectory(childFd.get(), childIndex, depth + 1);
          } catch (const luciole::FileErrorException& error) {
            recordFailure(error.error());
          }
        } else {
          ++m_items;
          const bool regular = S_ISREG(st.st_mode);
          childNode.files = regular ? 1 : 0;
          std::uint64_t size = allocatedBytes(st);
          if (st.st_nlink > 1 && !m_hardlinks.emplace(st.st_dev, st.st_ino).second) {
            size = 0;
          }
          childNode.bytes = size;
          m_nodes.push_back(std::move(childNode));
          if (regular) {
            ++m_result.files;
          }
          addSaturating(m_result.bytes, size, m_result.overflow);
        }

        if (m_items % 128 == 0) {
          m_progress(m_result);
        }
      }
    }

    void rollUpAndPack(luciole::DiskUsageTree& tree) {
      const std::size_t count = m_nodes.size();
      // Nodes are appended in pre-order (parents always precede children), so reverse iteration rolls up bottom-up.
      for (std::size_t i = count; i-- > 1;) {
        const auto parent = m_nodes[i].parent;
        addSaturating(m_nodes[parent].bytes, m_nodes[i].bytes, m_result.overflow);
        m_nodes[parent].files += m_nodes[i].files;
        m_nodes[parent].folders += m_nodes[i].folders + (m_nodes[i].directory ? 1ULL : 0ULL);
      }

      // Counting sort by parent: every non-root node is exactly one child reference.
      std::vector<std::uint32_t> cursor(count, 0);
      for (std::size_t i = 1; i < count; ++i) {
        ++m_nodes[m_nodes[i].parent].childCount;
      }
      std::uint32_t offset = 0;
      for (std::size_t i = 0; i < count; ++i) {
        m_nodes[i].firstChild = offset;
        offset += m_nodes[i].childCount;
      }
      tree.children.resize(count > 0 ? count - 1 : 0);
      for (std::size_t i = 1; i < count; ++i) {
        const auto parent = m_nodes[i].parent;
        tree.children[m_nodes[parent].firstChild + cursor[parent]++] = static_cast<std::uint32_t>(i);
      }
      for (std::size_t i = 0; i < count; ++i) {
        const auto first = tree.children.begin() + m_nodes[i].firstChild;
        std::sort(first, first + m_nodes[i].childCount, [this](std::uint32_t a, std::uint32_t b) {
          if (m_nodes[a].bytes != m_nodes[b].bytes) {
            return m_nodes[a].bytes > m_nodes[b].bytes;
          }
          return m_nodes[a].name < m_nodes[b].name;
        });
      }

      tree.nodes = std::move(m_nodes);
    }

    luciole::Location m_root;
    const luciole::CancelToken& m_token;
    const std::function<void(const luciole::DiskUsageSnapshot&)>& m_progress;
    luciole::DiskUsageLimits m_limits;
    luciole::DiskUsageSnapshot m_result;
    std::vector<luciole::DiskUsageNode> m_nodes;
    std::unordered_set<std::pair<dev_t, ino_t>, DeviceInodeHash> m_directories;
    std::unordered_set<std::pair<dev_t, ino_t>, DeviceInodeHash> m_hardlinks;
    std::size_t m_items = 0;
    dev_t m_rootDev = 0;
  };
} // namespace

luciole::DiskUsageSnapshot luciole::walkDiskUsage(
    const Location& root, const CancelToken& token, const std::function<void(const DiskUsageSnapshot&)>& progress,
    DiskUsageLimits limits
) {
  return Walker(root, token, progress, limits).run();
}
