#pragma once

#include "fs/cancel_token.h"
#include "fs/folder_totals.h"

#include <chrono>
#include <limits>
#include <optional>

namespace luciole {
  struct FolderTotalsLimits {
    // Unbounded by default so huge trees get an exact total; the walk stays cancellable.
    std::size_t items = std::numeric_limits<std::size_t>::max(), depth = 128;
    // Same-device scope: the walk never descends into a child filesystem; such children count as unsupported.
    bool sameDevice = false;
    // Reaching it stops the walk like the item limit does; unset walks without a time bound.
    std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt;
    // Adds link target lengths to `bytes`, as du does.
    bool linkBytes = true;
    // Lists a large local tree on several threads; a network mount keeps one so the server sees no burst.
    bool parallel = true;
  };
  // Worker entry point. Progress is a bounded value, never a retained per-item result list.
  FolderTotalsSnapshot walkFolderTotals(
      std::vector<DirectoryEntry> roots, const CancelToken& token,
      const std::function<void(const FolderTotalsSnapshot&)>& progress, FolderTotalsLimits limits = {}
  );
} // namespace luciole
