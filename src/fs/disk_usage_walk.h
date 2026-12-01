#pragma once

#include "fs/cancel_token.h"
#include "fs/disk_usage.h"

#include <cstddef>
#include <functional>

namespace luciole {
  struct DiskUsageLimits {
    std::size_t items = 2'000'000;
    std::size_t depth = 128;
  };

  // Worker entry point. Builds a sorted DiskUsageTree with allocated block sizes and hardlink deduplication.
  DiskUsageSnapshot walkDiskUsage(
      const Location& root, const CancelToken& token, const std::function<void(const DiskUsageSnapshot&)>& progress,
      DiskUsageLimits limits = {}
  );
} // namespace luciole
