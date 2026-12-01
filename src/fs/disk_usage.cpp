#include "fs/disk_usage.h"

#include "fs/background_job.h"
#include "fs/disk_usage_walk.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <bit>
#include <glib.h>
#include <limits>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

namespace {
  struct Progress {
    std::mutex mutex;
    luciole::DiskUsageSnapshot value;
  };
} // namespace

// Blocks are raw storage released without running destructors.
static_assert(std::is_trivially_destructible_v<luciole::DiskUsageNode>);

luciole::DiskUsageNodes::DiskUsageNodes(std::initializer_list<DiskUsageNode> nodes) {
  std::size_t index = 0;
  for (const auto& node : nodes) {
    store(index++, node);
  }
  m_size = index;
}

luciole::DiskUsageNodes::DiskUsageNodes(DiskUsageNodes&& other) noexcept { *this = std::move(other); }

luciole::DiskUsageNodes& luciole::DiskUsageNodes::operator=(DiskUsageNodes&& other) noexcept {
  if (this != &other) {
    release();
    for (unsigned block = 0; block < kBlockCount; ++block) {
      m_blocks[block].store(other.m_blocks[block].exchange(nullptr));
    }
    m_size = std::exchange(other.m_size, 0);
  }
  return *this;
}

luciole::DiskUsageNodes::~DiskUsageNodes() { release(); }

void luciole::DiskUsageNodes::release() {
  for (auto& block : m_blocks) {
    ::operator delete(block.exchange(nullptr));
  }
  m_size = 0;
}

namespace {
  struct BlockSlot {
    unsigned block;
    std::size_t offset;
  };
  // Block b holds 2^(first + b) nodes, so the first block stays small and 32-bit indices need few blocks.
  BlockSlot blockSlot(std::size_t index, unsigned firstBits) {
    const auto shifted = static_cast<std::uint64_t>(index) + (std::uint64_t{1} << firstBits);
    const auto block = static_cast<unsigned>(std::bit_width(shifted)) - 1 - firstBits;
    return {block, static_cast<std::size_t>(shifted - (std::uint64_t{1} << (firstBits + block)))};
  }
} // namespace

luciole::DiskUsageNode& luciole::DiskUsageNodes::operator[](std::size_t index) {
  const auto slot = blockSlot(index, kFirstBlockBits);
  return m_blocks[slot.block].load(std::memory_order_relaxed)[slot.offset];
}

const luciole::DiskUsageNode& luciole::DiskUsageNodes::operator[](std::size_t index) const {
  const auto slot = blockSlot(index, kFirstBlockBits);
  return m_blocks[slot.block].load(std::memory_order_relaxed)[slot.offset];
}

void luciole::DiskUsageNodes::store(std::size_t index, const DiskUsageNode& node) {
  const auto slot = blockSlot(index, kFirstBlockBits);
  auto& block = m_blocks[slot.block];
  auto* nodes = block.load(std::memory_order_acquire);
  if (nodes == nullptr) {
    // Untouched pages of a large block stay unbacked, so a scan that ends early never pays for the rest.
    auto* fresh = static_cast<DiskUsageNode*>(
        ::operator new((std::size_t{1} << (kFirstBlockBits + slot.block)) * sizeof(DiskUsageNode))
    );
    if (block.compare_exchange_strong(nodes, fresh, std::memory_order_acq_rel)) {
      nodes = fresh;
    } else {
      ::operator delete(fresh);
    }
  }
  new (nodes + slot.offset) DiskUsageNode(node);
}

luciole::Location luciole::DiskUsageTree::locationOf(std::uint32_t index) const {
  if (nodes.empty() || index >= nodes.size()) {
    return root;
  }
  const auto chain = pathIndices(index);
  Location current = root;
  for (std::size_t i = 1; i < chain.size(); ++i) {
    current = current.child(std::string(nodes[chain[i]].name));
  }
  return current;
}

std::vector<std::uint32_t> luciole::DiskUsageTree::pathIndices(std::uint32_t index) const {
  std::vector<std::uint32_t> chain;
  if (nodes.empty() || index >= nodes.size()) {
    return chain;
  }
  std::uint32_t current = index;
  while (current != kDiskUsageNoParent && current < nodes.size()) {
    chain.push_back(current);
    current = nodes[current].parent;
  }
  std::ranges::reverse(chain);
  return chain;
}

std::optional<std::uint32_t> luciole::DiskUsageTree::findLocation(const Location& target) const {
  if (nodes.empty()) {
    return std::nullopt;
  }
  if (target == root) {
    return 0U;
  }
  const auto rootPath = root.nativePath();
  const auto targetPath = target.nativePath();
  if (!rootPath || !targetPath) {
    return std::nullopt;
  }
  std::string_view rel(*targetPath);
  std::string_view base(*rootPath);
  while (base.size() > 1 && base.back() == '/') {
    base.remove_suffix(1);
  }
  if (base == "/") {
    if (!rel.starts_with('/')) {
      return std::nullopt;
    }
    rel.remove_prefix(1);
  } else {
    if (!rel.starts_with(base)) {
      return std::nullopt;
    }
    rel.remove_prefix(base.size());
    if (rel.empty()) {
      return 0U;
    }
    if (rel.front() != '/') {
      return std::nullopt;
    }
    rel.remove_prefix(1);
  }

  std::uint32_t current = 0;
  while (!rel.empty()) {
    const auto slash = rel.find('/');
    const std::string_view part = slash == std::string_view::npos ? rel : rel.substr(0, slash);
    if (slash == std::string_view::npos) {
      rel = {};
    } else {
      rel.remove_prefix(slash + 1);
    }
    if (part.empty()) {
      continue;
    }
    const auto& node = nodes[current];
    bool found = false;
    for (std::uint32_t i = 0; i < node.childCount; ++i) {
      const auto childIdx = children[node.firstChild + i];
      if (nodes[childIdx].name == part) {
        current = childIdx;
        found = true;
        break;
      }
    }
    if (!found) {
      return std::nullopt;
    }
  }
  return current;
}

struct luciole::DiskUsageService::State : std::enable_shared_from_this<State> {
  DiskUsageSnapshot snapshot;
  CancelToken cancel;
  std::shared_ptr<Progress> progress;
  std::function<void()> changed;
  NetworkFilesystemCheck check;
  std::size_t itemLimit = std::numeric_limits<std::size_t>::max();
  GSource* timer = nullptr;
  std::uint64_t serial = 0;
  bool alive = true;
  bool running = false;

  void notify() const {
    const auto callback = changed;
    if (callback) {
      callback();
    }
  }

  void stopTimer() {
    if (timer != nullptr) {
      g_source_destroy(timer);
      g_source_unref(std::exchange(timer, nullptr));
    }
  }

  void poll(bool sendNotification = true) {
    if (!progress) {
      return;
    }
    DiskUsageSnapshot next;
    {
      const std::scoped_lock lock(progress->mutex);
      next = progress->value;
    }
    next.cancelRequested = snapshot.cancelRequested;
    if (next.phase != snapshot.phase
        || next.bytes != snapshot.bytes
        || next.files != snapshot.files
        || next.folders != snapshot.folders
        || next.unavailable != snapshot.unavailable
        || next.skippedMounts != snapshot.skippedMounts
        || next.changed != snapshot.changed
        || next.tree != snapshot.tree
        || next.error != snapshot.error) {
      snapshot = std::move(next);
      if (sendNotification) {
        notify();
      }
    }
  }

  void startTimer() {
    timer = g_timeout_source_new(100);
    g_source_set_callback(
        timer,
        [](gpointer data) -> gboolean {
          const auto state = static_cast<std::weak_ptr<State>*>(data)->lock();
          if (state && state->alive && state->timer != nullptr) {
            state->poll();
            return state->alive && state->timer != nullptr ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
          }
          return G_SOURCE_REMOVE;
        },
        new std::weak_ptr<State>(weak_from_this()),
        [](gpointer data) { delete static_cast<std::weak_ptr<State>*>(data); }
    );
    g_source_attach(timer, g_main_context_default());
  }
};

luciole::DiskUsageService::DiskUsageService() : m_state(std::make_shared<State>()) {}

luciole::DiskUsageService::~DiskUsageService() {
  m_state->alive = false;
  m_state->changed = {};
  clear();
}

bool luciole::DiskUsageService::start(const Location& root) {
  const auto state = m_state;
  clear();
  state->snapshot.phase = DiskUsagePhase::Running;
  state->snapshot.root = root;
  state->cancel = CancelToken{};
  state->progress = std::make_shared<Progress>();
  state->progress->value = state->snapshot;
  state->running = true;
  state->startTimer();
  state->notify();

  runJob<DiskUsageSnapshot>(
      state->cancel,
      [root, token = state->cancel, progress = state->progress, check = state->check,
       items = state->itemLimit] mutable {
        const auto native = root.nativePath();
        if (check && native && check(*native)) {
          DiskUsageSnapshot unsupported;
          unsupported.phase = DiskUsagePhase::Unsupported;
          unsupported.root = root;
          unsupported.error = i18n::tr("fs.disk-usage.network-filesystems-are-not-supported");
          {
            const std::scoped_lock lock(progress->mutex);
            progress->value = unsupported;
          }
          return unsupported;
        }
        return walkDiskUsage(
            root, token,
            [progress](const DiskUsageSnapshot& value) {
              const std::scoped_lock lock(progress->mutex);
              progress->value = value;
            },
            {.items = items}
        );
      },
      [state, serial = state->serial](auto reply) {
        if (!state->alive || state->serial != serial) {
          return;
        }
        state->running = false;
        state->stopTimer();
        if (reply) {
          state->snapshot = std::move(*reply);
          state->snapshot.cancelRequested = state->cancel.cancelled();
        } else {
          state->poll(false);
          if (state->cancel.cancelled()) {
            state->snapshot.phase = DiskUsagePhase::Cancelled;
          } else {
            state->snapshot.phase = DiskUsagePhase::Error;
            state->snapshot.error = reply.error().message.substr(0, 256);
          }
        }
        state->notify();
      }
  );
  return true;
}

void luciole::DiskUsageService::cancel() {
  if (m_state->running) {
    m_state->cancel.cancel();
    m_state->snapshot.cancelRequested = true;
    m_state->notify();
  }
}

void luciole::DiskUsageService::clear() {
  ++m_state->serial;
  m_state->cancel.cancel();
  m_state->running = false;
  m_state->stopTimer();
  m_state->progress.reset();
  m_state->snapshot = {};
}

bool luciole::DiskUsageService::busy() const { return m_state->running; }

const luciole::DiskUsageSnapshot& luciole::DiskUsageService::snapshot() const { return m_state->snapshot; }

void luciole::DiskUsageService::setChangedCallback(std::function<void()> changed) {
  m_state->changed = std::move(changed);
}

void luciole::DiskUsageService::setNetworkFilesystemCheck(NetworkFilesystemCheck check) {
  m_state->check = std::move(check);
}

void luciole::DiskUsageService::setItemLimit(std::size_t items) { m_state->itemLimit = items; }
