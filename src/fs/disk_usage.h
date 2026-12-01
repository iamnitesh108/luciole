#pragma once

#include "fs/location.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace luciole {
  inline constexpr std::uint32_t kDiskUsageNoParent = std::numeric_limits<std::uint32_t>::max();

  enum class DiskUsagePhase : std::uint8_t { Idle, Running, Complete, Cancelled, Unsupported, Error };

  struct DiskUsageNode {
    std::string name;
    std::uint64_t bytes = 0;
    std::uint64_t files = 0;
    std::uint64_t folders = 0;
    std::uint32_t parent = kDiskUsageNoParent;
    std::uint32_t firstChild = 0;
    std::uint32_t childCount = 0;
    bool directory = false;
    bool unreadable = false;
  };

  struct DiskUsageTree {
    Location root = Location::fromPath("/");
    std::vector<DiskUsageNode> nodes;
    std::vector<std::uint32_t> children;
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
    bool limited = false;
    bool overflow = false;
    bool cancelRequested = false;
    std::string error;
    std::shared_ptr<const DiskUsageTree> tree;

    bool partial() const {
      return unavailable != 0 || skippedMounts != 0 || limited || overflow || phase == DiskUsagePhase::Cancelled;
    }
  };

  // Read-only native disk usage scanner for the Disk Usage overlay.
  // Measures allocated disk space (st_blocks * 512), deduplicating hardlinks and staying on one filesystem.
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

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
