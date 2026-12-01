#include "fs/disk_usage.h"
#include "fs/disk_usage_walk.h"
#include "test_check.h"

#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <glib.h>
#include <print>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {
  namespace fs = std::filesystem;
  using luciole::DiskUsagePhase;

  void pumpUntil(const std::function<bool()>& done) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (!done()) {
      while (g_main_context_iteration(nullptr, false) != 0) {
      }
      TEST_CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  std::uint64_t fileBlocksBytes(const fs::path& path) {
    struct stat st{};
    TEST_CHECK(::lstat(path.c_str(), &st) == 0);
    return st.st_blocks > 0 ? static_cast<std::uint64_t>(st.st_blocks) * 512ULL : 0ULL;
  }

  void testWalkerBasics(const fs::path& root) {
    const auto treeDir = root / "walk-basics";
    fs::create_directories(treeDir / "big");
    fs::create_directories(treeDir / "small");
    fs::create_directories(treeDir / "unreadable");

    {
      std::ofstream out(treeDir / "big" / "payload.bin", std::ios::binary);
      out << std::string(128 * 1024, 'A');
    }
    fs::create_hard_link(treeDir / "big" / "payload.bin", treeDir / "big" / "payload-link.bin");

    {
      std::ofstream out(treeDir / "small" / "note.txt", std::ios::binary);
      out << "hello world";
    }

    const int sparseFd = ::open((treeDir / "small" / "sparse.bin").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    TEST_CHECK(sparseFd >= 0 && ::ftruncate(sparseFd, 1024 * 1024) == 0 && ::close(sparseFd) == 0);

    fs::create_symlink(".", treeDir / "cycle");
    fs::create_symlink("does-not-exist", treeDir / "broken");

    const std::uint64_t payloadAllocated = fileBlocksBytes(treeDir / "big" / "payload.bin");
    const std::uint64_t sparseAllocated = fileBlocksBytes(treeDir / "small" / "sparse.bin");
    TEST_CHECK(payloadAllocated >= 128 * 1024);
    TEST_CHECK(sparseAllocated == 0);

    const bool restricted = ::geteuid() != 0;
    if (restricted) {
      TEST_CHECK(::chmod((treeDir / "unreadable").c_str(), 0000) == 0);
    }

    const auto rootLoc = luciole::Location::fromPath(treeDir.native());
    const auto snap = luciole::walkDiskUsage(rootLoc, {}, [](const auto&) {});

    if (restricted) {
      TEST_CHECK(::chmod((treeDir / "unreadable").c_str(), 0700) == 0);
    }

    TEST_CHECK(snap.phase == DiskUsagePhase::Complete);
    TEST_CHECK(snap.tree != nullptr);
    TEST_CHECK(!snap.tree->nodes.empty());
    TEST_CHECK(snap.tree->filesystemTotalBytes.has_value());
    TEST_CHECK(snap.tree->filesystemFreeBytes.has_value());
    if (restricted) {
      TEST_CHECK(snap.unavailable >= 1);
      TEST_CHECK(snap.partial());
    }

    // Hardlink must be counted once: big/ bytes must be < 2 * payloadAllocated (actually payload + dir blocks).
    const auto bigIdx = snap.tree->findLocation(rootLoc.child("big"));
    TEST_CHECK(bigIdx.has_value());
    TEST_CHECK(snap.tree->nodes[*bigIdx].bytes >= payloadAllocated);
    TEST_CHECK(snap.tree->nodes[*bigIdx].bytes < payloadAllocated * 2);

    // Sparse file has 0 allocated blocks.
    const auto sparseIdx = snap.tree->findLocation(rootLoc.child("small").child("sparse.bin"));
    TEST_CHECK(sparseIdx.has_value());
    TEST_CHECK(snap.tree->nodes[*sparseIdx].bytes == 0);

    // Root children must be sorted descending by bytes, with "big" first.
    const auto& rootNode = snap.tree->nodes[0];
    TEST_CHECK(rootNode.childCount >= 3);
    const auto firstChild = snap.tree->children[rootNode.firstChild];
    TEST_CHECK(snap.tree->nodes[firstChild].name == "big");
    for (std::uint32_t i = 1; i < rootNode.childCount; ++i) {
      const auto prev = snap.tree->children[rootNode.firstChild + i - 1];
      const auto curr = snap.tree->children[rootNode.firstChild + i];
      TEST_CHECK(snap.tree->nodes[prev].bytes >= snap.tree->nodes[curr].bytes);
    }

    // locationOf / pathIndices round-trip.
    const auto noteIdx = snap.tree->findLocation(rootLoc.child("small").child("note.txt"));
    TEST_CHECK(noteIdx.has_value());
    TEST_CHECK(snap.tree->locationOf(*noteIdx) == rootLoc.child("small").child("note.txt"));
    const auto chain = snap.tree->pathIndices(*noteIdx);
    TEST_CHECK(chain.size() == 3);
    TEST_CHECK(chain.front() == 0);
    TEST_CHECK(chain.back() == *noteIdx);
  }

  void testCancellationAndUnsupported(const fs::path& root) {
    const auto unsupported = luciole::walkDiskUsage(luciole::Location::trash(), {}, [](const auto&) {});
    TEST_CHECK(unsupported.phase == DiskUsagePhase::Unsupported);
    TEST_CHECK(unsupported.tree == nullptr);

    luciole::CancelToken token;
    token.cancel();
    const auto cancelled =
        luciole::walkDiskUsage(luciole::Location::fromPath(root.native()), token, [](const auto&) {});
    TEST_CHECK(cancelled.phase == DiskUsagePhase::Cancelled);
  }

  void testLimitsCountsAndPacking(const fs::path& root) {
    const auto dir = root / "limits";
    fs::create_directories(dir);
    for (const auto* name : {"a.bin", "b.bin", "c.bin"}) {
      std::ofstream(dir / name) << std::string(8192, 'x');
    }
    const auto rootLoc = luciole::Location::fromPath(dir.native());

    // Root plus three files is four items: an exact fit is not reported as limited, one fewer is.
    const auto exact = luciole::walkDiskUsage(rootLoc, {}, [](const auto&) {}, {.items = 4});
    TEST_CHECK(exact.phase == DiskUsagePhase::Complete && !exact.limited);
    TEST_CHECK(exact.tree->nodes[0].childCount == 3);
    const auto cut = luciole::walkDiskUsage(rootLoc, {}, [](const auto&) {}, {.items = 3});
    TEST_CHECK(cut.limited);
    TEST_CHECK(cut.tree->nodes[0].childCount == 2);

    // Symlinks are listed but are not files.
    fs::create_directories(dir / "sub");
    std::ofstream(dir / "sub" / "d.bin") << std::string(4096, 'y');
    fs::create_symlink("a.bin", dir / "link");
    const auto snap = luciole::walkDiskUsage(rootLoc, {}, [](const auto&) {});
    TEST_CHECK(snap.files == 4 && snap.tree->nodes[0].files == 4);
    TEST_CHECK(snap.tree->nodes[0].folders == 1);

    // Every non-root node is exactly one child reference, each child list is sorted by size and points back.
    const auto& tree = *snap.tree;
    std::size_t references = 0;
    for (std::uint32_t i = 0; i < tree.nodes.size(); ++i) {
      const auto& node = tree.nodes[i];
      references += node.childCount;
      for (std::uint32_t c = 0; c < node.childCount; ++c) {
        const auto child = tree.children[node.firstChild + c];
        TEST_CHECK(tree.nodes[child].parent == i);
        if (c > 0) {
          TEST_CHECK(tree.nodes[tree.children[node.firstChild + c - 1]].bytes >= tree.nodes[child].bytes);
        }
      }
    }
    TEST_CHECK(references == tree.nodes.size() - 1 && tree.children.size() == references);
  }

  void testServiceLifecycle(const fs::path& root) {
    const auto dir = root / "service";
    fs::create_directories(dir / "sub");
    std::ofstream(dir / "sub" / "a.bin") << std::string(16384, 'x');

    luciole::DiskUsageService service;
    int notifications = 0;
    service.setChangedCallback([&] { ++notifications; });

    // Network check refuses before walking.
    service.setNetworkFilesystemCheck([](const std::string&) { return true; });
    TEST_CHECK(service.start(luciole::Location::fromPath(dir.native())));
    pumpUntil([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().phase == DiskUsagePhase::Unsupported);

    // Normal scan completes.
    service.setNetworkFilesystemCheck([](const std::string&) { return false; });
    TEST_CHECK(service.start(luciole::Location::fromPath(dir.native())));
    pumpUntil([&] { return !service.busy(); });
    TEST_CHECK(service.snapshot().phase == DiskUsagePhase::Complete);
    TEST_CHECK(service.snapshot().tree != nullptr);
    TEST_CHECK(notifications > 0);
  }
} // namespace

int main() {
  const auto base = fs::temp_directory_path() / ("luciole-disk-usage-test-" + std::to_string(::getpid()));
  fs::remove_all(base);
  fs::create_directories(base);

  testWalkerBasics(base);
  testCancellationAndUnsupported(base);
  testLimitsCountsAndPacking(base);
  testServiceLifecycle(base);

  fs::remove_all(base);
  std::println("disk_usage_test passed");
  return 0;
}
