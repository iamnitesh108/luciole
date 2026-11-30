// Headless folder totals benchmark: one walkFolderTotals() call per measured run over a native folder.
// Prints one JSON object per measured run on stdout. Usage: luciole-folder-totals-bench <folder> [runs]

#include "fs/file_query.h"
#include "fs/folder_totals_walk.h"

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <print>
#include <string_view>

namespace {
  using Clock = std::chrono::steady_clock;

  double processCpuMs() {
    timespec value{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &value);
    return (static_cast<double>(value.tv_sec) * 1e3) + (static_cast<double>(value.tv_nsec) / 1e6);
  }

  luciole::DirectoryEntry rootEntry(const char* path) {
    luciole::DirectoryEntry entry{
        .place = luciole::Location::fromPath(path), .name = {}, .size = {}, .modifiedSeconds = {}
    };
    const auto facts = luciole::readFileDetails(entry.location(), {});
    entry.type = facts.type;
    entry.setIdentity(facts.identity);
    return entry;
  }
} // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::println(stderr, "usage: {} <folder> [runs]", argv[0]);
    return EXIT_FAILURE;
  }
  int runs = 3;
  if (argc > 2) {
    const std::string_view text(argv[2]);
    if (std::from_chars(text.data(), text.data() + text.size(), runs).ec != std::errc{} || runs < 1) {
      std::println(stderr, "runs must be a positive number");
      return EXIT_FAILURE;
    }
  }
  const auto root = rootEntry(argv[1]);
  const luciole::FolderTotalsLimits unbounded{.items = static_cast<std::size_t>(-1)};
  for (int run = 0; run < runs; ++run) {
    const double cpuStart = processCpuMs();
    const auto start = Clock::now();
    const auto totals = luciole::walkFolderTotals({root}, {}, [](const auto&) {}, unbounded);
    const double wallMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    std::println(
        R"({{"run":{},"wall_ms":{:.1f},"cpu_ms":{:.1f},"bytes":{},"files":{},"folders":{},"links":{},"other":{},)"
        R"("unavailable":{},"changed":{},"partial":{}}})",
        run, wallMs, processCpuMs() - cpuStart, totals.bytes, totals.files, totals.folders, totals.links, totals.other,
        totals.unavailable, totals.changed, totals.partial()
    );
  }
}
