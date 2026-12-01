#pragma once

#include "fs/location.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  inline constexpr std::uint32_t kDiskUsageNoParent = std::numeric_limits<std::uint32_t>::max();

  enum class DiskUsagePhase : std::uint8_t { Idle, Running, Complete, Cancelled, Unsupported, Error };

  // Counts fit 32 bits because a tree never holds more nodes than its 32-bit indices can name.
  struct DiskUsageNode {
    // Points into the tree's name storage.
    std::string_view name;
    std::uint64_t bytes = 0;
    std::uint32_t files = 0;
    std::uint32_t folders = 0;
    std::uint32_t parent = kDiskUsageNoParent;
    std::uint32_t firstChild = 0;
    std::uint32_t childCount = 0;
    bool directory = false;
    bool unreadable = false;
  };

  // Nodes in blocks that double in size and never move, so a scan fills them from several threads without copying
  // and memory never holds two copies of the tree while it grows.
  class DiskUsageNodes {
  public:
    DiskUsageNodes() = default;
    DiskUsageNodes(std::initializer_list<DiskUsageNode> nodes);
    DiskUsageNodes(const DiskUsageNodes&) = delete;
    DiskUsageNodes& operator=(const DiskUsageNodes&) = delete;
    DiskUsageNodes(DiskUsageNodes&& other) noexcept;
    DiskUsageNodes& operator=(DiskUsageNodes&& other) noexcept;
    ~DiskUsageNodes();

    DiskUsageNode& operator[](std::size_t index);
    const DiskUsageNode& operator[](std::size_t index) const;
    std::size_t size() const { return m_size; }
    bool empty() const { return m_size == 0; }
    // Writes node `index`. Threads may store different indices at once; nothing reads until they are all done.
    void store(std::size_t index, const DiskUsageNode& node);
    // Every index below `size` must hold a stored node.
    void setSize(std::size_t size) { m_size = size; }

  private:
    static constexpr unsigned kFirstBlockBits = 10;
    static constexpr unsigned kBlockCount = 33 - kFirstBlockBits;
    void release();
    std::array<std::atomic<DiskUsageNode*>, kBlockCount> m_blocks{};
    std::size_t m_size = 0;
  };

  struct DiskUsageTree {
    Location root = Location::fromPath("/");
    DiskUsageNodes nodes;
    std::vector<std::uint32_t> children;
    // Text blocks the node names point into.
    std::vector<std::unique_ptr<char[]>> names;
    std::optional<std::uint64_t> filesystemTotalBytes;
    std::optional<std::uint64_t> filesystemFreeBytes;

    Location locationOf(std::uint32_t index) const;
    std::vector<std::uint32_t> pathIndices(std::uint32_t index) const;
    std::optional<std::uint32_t> findLocation(const Location& target) const;
  };

  struct DiskUsageSnapshot {
    DiskUsagePhase phase = DiskUsagePhase::Idle;
    std::optional<Location> root;
    std::uint64_t bytes = 0;
    std::uint64_t files = 0;
    std::uint64_t folders = 0;
    std::uint64_t unavailable = 0;
    std::uint64_t skippedMounts = 0;
    // Folders renamed or replaced while they were listed, so the tree may not match the disk.
    std::uint64_t changed = 0;
    bool limited = false;
    bool overflow = false;
    bool cancelRequested = false;
    std::string error;
    std::shared_ptr<const DiskUsageTree> tree;

    bool partial() const {
      return unavailable != 0
          || skippedMounts != 0
          || changed != 0
          || limited
          || overflow
          || phase == DiskUsagePhase::Cancelled;
    }
  };

  // Read-only native disk usage scanner for the Disk Usage overlay.
  // Measures allocated disk space (st_blocks * 512), deduplicating hardlinks and staying on one filesystem.
  // A large tree is scanned on up to one thread per physical core.
  class DiskUsageService {
  public:
    DiskUsageService();
    ~DiskUsageService();
    DiskUsageService(const DiskUsageService&) = delete;
    DiskUsageService& operator=(const DiskUsageService&) = delete;

    using NetworkFilesystemCheck = std::function<bool(const std::string& path)>;

    bool start(const Location& root);
    void cancel();
    void clear();
    bool busy() const;
    const DiskUsageSnapshot& snapshot() const;
    void setChangedCallback(std::function<void()> changed);
    void setNetworkFilesystemCheck(NetworkFilesystemCheck check);
    // Items scanned before the result is marked limited; applies from the next start.
    void setItemLimit(std::size_t items);

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
