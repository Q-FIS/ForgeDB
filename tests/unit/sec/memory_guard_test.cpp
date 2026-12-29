#include "../../../src/sec/memory_guard.hpp"

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using forge::sec::MemoryAccounting;
using forge::sec::MemoryBudget;
using forge::sec::MemoryLimitExceeded;
using forge::sec::MemoryPaths;
using forge::sec::MemorySource;
using forge::sec::parse_memory_size;
using forge::sec::read_memory_accounting;

struct TempDirGuard {
    fs::path path;
    explicit TempDirGuard(std::string prefix) {
        static std::atomic<int> seq{0};
        path = fs::temp_directory_path() /
               (prefix + "-" + std::to_string(::getpid()) + "-" +
                std::to_string(seq.fetch_add(1, std::memory_order_relaxed)));
        fs::create_directories(path);
    }
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_text(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open()) << "failed to open " << p;
    out << content;
    ASSERT_TRUE(out.good());
}

TEST(MemoryGuardTest, ParseMemorySizeSupportsValidUnitsAndCaseInsensitiveSuffixes) {
    EXPECT_EQ(parse_memory_size("1024"), 1024ULL);
    EXPECT_EQ(parse_memory_size("512b"), 512ULL);
    EXPECT_EQ(parse_memory_size("4K"), 4ULL * 1024ULL);
    EXPECT_EQ(parse_memory_size("2KiB"), 2ULL * 1024ULL);
    EXPECT_EQ(parse_memory_size("500M"), 500ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(parse_memory_size("3mb"), 3ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(parse_memory_size("2G"), 2ULL * 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(parse_memory_size("1gib"), 1024ULL * 1024ULL * 1024ULL);
    EXPECT_EQ(parse_memory_size("1T"), 1024ULL * 1024ULL * 1024ULL * 1024ULL);
}

TEST(MemoryGuardTest, ParseMemorySizeRejectsInvalidInputs) {
    for (const char* bad : {"", "0", "0G", "-5M", " 10M", "10M ", "10X", "abc",
                            "99999999999999999999G", "1000000000T"}) {
        EXPECT_THROW(parse_memory_size(bad), std::invalid_argument) << "input=" << bad;
    }
}

TEST(MemoryGuardTest, ReadMemoryAccountingPrefersBoundedCgroupV2OverRss) {
    TempDirGuard tmp("forge-mem-v2");
    const fs::path statm = tmp.path / "statm";
    const fs::path cg_proc = tmp.path / "cgroup";
    const fs::path cg_root = tmp.path / "sys_cgroup";
    const fs::path scope_dir = cg_root / "user.slice/forgedb.scope";

    write_text(statm, "2000 500 100 10 0 200 0\n");
    write_text(cg_proc, "0::/user.slice/forgedb.scope\n");
    write_text(scope_dir / "memory.current", "104857600\n");
    write_text(scope_dir / "memory.max", "524288000\n");

    MemoryPaths paths;
    paths.statm_path = statm.string();
    paths.cgroup_proc_path = cg_proc.string();
    paths.cgroup_fs_root = cg_root.string();
    paths.page_size = 4096;

    const MemoryAccounting acc = read_memory_accounting(paths);
    EXPECT_EQ(acc.source, MemorySource::cgroup_v2);
    EXPECT_EQ(acc.bytes, 104857600ULL);
    EXPECT_EQ(acc.cgroup_bytes, 104857600ULL);
    EXPECT_EQ(acc.cgroup_limit_bytes, 524288000ULL);
    EXPECT_EQ(acc.rss_bytes, 500ULL * 4096ULL);
}

TEST(MemoryGuardTest, ReadMemoryAccountingFallsBackToRssWhenCgroupIsUnbounded) {
    TempDirGuard tmp("forge-mem-rss");
    const fs::path statm = tmp.path / "statm";
    const fs::path cg_proc = tmp.path / "cgroup";
    const fs::path cg_root = tmp.path / "sys_cgroup";
    const fs::path scope_dir = cg_root / "user.slice";

    write_text(statm, "4000 1200 100 10 0 200 0\n");
    write_text(cg_proc, "0::/user.slice\n");
    write_text(scope_dir / "memory.current", "999999999\n");
    write_text(scope_dir / "memory.max", "max\n");

    MemoryPaths paths;
    paths.statm_path = statm.string();
    paths.cgroup_proc_path = cg_proc.string();
    paths.cgroup_fs_root = cg_root.string();
    paths.page_size = 4096;

    const MemoryAccounting acc = read_memory_accounting(paths);
    EXPECT_EQ(acc.source, MemorySource::proc_rss);
    EXPECT_EQ(acc.bytes, 1200ULL * 4096ULL);
    EXPECT_EQ(acc.rss_bytes, 1200ULL * 4096ULL);
    EXPECT_EQ(acc.cgroup_limit_bytes, 0ULL);
}

TEST(MemoryGuardTest, ReadMemoryAccountingSupportsContainerRootFallbackAndCgroupV1) {
    TempDirGuard tmp("forge-mem-fallback");

    // 1. Container cgroup v2 root fallback when /proc/self/cgroup has an outer path.
    const fs::path statm = tmp.path / "statm";
    const fs::path cg_proc = tmp.path / "cgroup_v2";
    const fs::path cg_root = tmp.path / "cg_v2_root";
    write_text(statm, "100 50 0 0 0 0 0\n");
    write_text(cg_proc, "0::/docker/deadbeef\n");
    write_text(cg_root / "memory.current", "67108864\n");
    write_text(cg_root / "memory.max", "268435456\n");

    MemoryPaths v2_paths{statm.string(), cg_proc.string(), cg_root.string(), 4096};
    const MemoryAccounting v2_acc = read_memory_accounting(v2_paths);
    EXPECT_EQ(v2_acc.source, MemorySource::cgroup_v2);
    EXPECT_EQ(v2_acc.bytes, 67108864ULL);

    // 2. Cgroup v1 memory controller.
    const fs::path cg_v1_proc = tmp.path / "cgroup_v1";
    const fs::path cg_v1_root = tmp.path / "cg_v1_root";
    write_text(cg_v1_proc, "4:cpu,cpuacct:/kubepods\n8:memory:/kubepods/pod1\n");
    write_text(cg_v1_root / "memory/kubepods/pod1/memory.usage_in_bytes", "33554432\n");
    write_text(cg_v1_root / "memory/kubepods/pod1/memory.limit_in_bytes", "134217728\n");

    MemoryPaths v1_paths{statm.string(), cg_v1_proc.string(), cg_v1_root.string(), 4096};
    const MemoryAccounting v1_acc = read_memory_accounting(v1_paths);
    EXPECT_EQ(v1_acc.source, MemorySource::cgroup_v1);
    EXPECT_EQ(v1_acc.bytes, 33554432ULL);
    EXPECT_EQ(v1_acc.cgroup_limit_bytes, 134217728ULL);
}

TEST(MemoryGuardTest, BudgetAllowsUpTo90PercentAndThrowsAbove90Percent) {
    std::uint64_t fake_used = 9000;
    auto reader = [&]() {
        MemoryAccounting acc;
        acc.bytes = fake_used;
        acc.source = MemorySource::proc_rss;
        return acc;
    };

    // Sample on every put here so exact threshold boundary is tested immediately.
    MemoryBudget budget(10000, 0.90, 1, std::chrono::seconds{1}, reader);
    EXPECT_TRUE(budget.enabled());
    EXPECT_EQ(budget.threshold_bytes(), 9000ULL);
    EXPECT_TRUE(budget.allow_put());
    EXPECT_NO_THROW(budget.enforce_put());

    fake_used = 9001;
    EXPECT_FALSE(budget.allow_put());
    EXPECT_THROW(budget.enforce_put(), MemoryLimitExceeded);
}

TEST(MemoryGuardTest, BudgetAmortizesSamplingEvery100PutsOrOneSecond) {
    std::uint64_t fake_used = 100;
    std::atomic<int> reads{0};
    auto now = MemoryBudget::Clock::time_point{std::chrono::seconds{10}};

    auto reader = [&]() {
        reads.fetch_add(1, std::memory_order_relaxed);
        MemoryAccounting acc;
        acc.bytes = fake_used;
        acc.source = MemorySource::proc_rss;
        return acc;
    };
    auto clock_fn = [&]() { return now; };

    MemoryBudget budget(1000, 0.90, 100, std::chrono::seconds{1}, reader, clock_fn);
    EXPECT_EQ(reads.load(), 1);  // initial sample on construction

    fake_used = 950;
    for (int i = 0; i < 99; ++i) {
        EXPECT_TRUE(budget.allow_put());  // still using cached 100 bytes
    }
    EXPECT_EQ(reads.load(), 1);

    // Put #100 triggers sample and sees 950 > 900.
    EXPECT_FALSE(budget.allow_put());
    EXPECT_EQ(reads.load(), 2);

    // Drop usage again; put #101 sees stale 950 until 1s elapses.
    fake_used = 200;
    EXPECT_FALSE(budget.allow_put());
    EXPECT_EQ(reads.load(), 2);

    now += std::chrono::seconds{1};
    EXPECT_TRUE(budget.allow_put());
    EXPECT_EQ(reads.load(), 3);
}

TEST(MemoryGuardTest, RealProcStatmGrowthTriggersLimitWhileStoredChunksRemainSearchable) {
    MemoryPaths rss_only_paths;
    rss_only_paths.cgroup_proc_path = "/nonexistent-forgedb-cgroup";
    const MemoryAccounting baseline = read_memory_accounting(rss_only_paths);
    ASSERT_EQ(baseline.source, MemorySource::proc_rss);
    ASSERT_GT(baseline.rss_bytes, 0ULL);

    // Set limit ~8 MiB above current RSS so allocating and faulting pages pushes
    // past 90% quickly without stressing CI memory.
    const std::uint64_t limit = baseline.rss_bytes + (8ULL * 1024ULL * 1024ULL);
    MemoryBudget budget(
        limit, 0.90, 10, std::chrono::milliseconds{100},
        [rss_only_paths]() { return read_memory_accounting(rss_only_paths); });

    std::vector<std::vector<std::uint8_t>> chunks;
    bool refused = false;
    for (int i = 0; i < 64; ++i) {
        try {
            budget.enforce_put();
        } catch (const MemoryLimitExceeded&) {
            refused = true;
            break;
        }
        std::vector<std::uint8_t> buf(1024ULL * 1024ULL, static_cast<std::uint8_t>(i + 1));
        chunks.push_back(std::move(buf));
    }

    EXPECT_TRUE(refused) << "Expected MemoryLimitExceeded as RSS grew above 90% of " << limit
                         << " (baseline=" << baseline.rss_bytes
                         << ", latest=" << budget.cached_used_bytes() << ")";

    // Reads/searches over already stored chunks still work normally.
    ASSERT_FALSE(chunks.empty());
    EXPECT_EQ(chunks.front().front(), 1U);

    const std::string metrics = budget.format_metrics();
    EXPECT_NE(metrics.find("forge_memory_used_bytes "), std::string::npos);
    EXPECT_NE(metrics.find("forge_memory_limit_bytes " + std::to_string(limit)), std::string::npos);
}

TEST(MemoryGuardTest, ConcurrentPutsAndMetricsStayRaceFree) {
    std::atomic<std::uint64_t> fake_used{500};
    MemoryBudget budget(10000, 0.90, 50, std::chrono::milliseconds{5}, [&]() {
        MemoryAccounting acc;
        acc.bytes = fake_used.load(std::memory_order_relaxed);
        acc.source = MemorySource::cgroup_v2;
        return acc;
    });

    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (int t = 0; t < 6; ++t) {
        workers.emplace_back([&]() {
            for (int i = 0; i < 2000 && !stop.load(std::memory_order_relaxed); ++i) {
                (void)budget.allow_put();
            }
        });
    }
    std::thread scraper([&]() {
        for (int i = 0; i < 50; ++i) {
            const std::string text = budget.format_metrics();
            EXPECT_NE(text.find("forge_memory_limit_bytes 10000"), std::string::npos);
        }
        fake_used.store(9500, std::memory_order_relaxed);
    });

    scraper.join();
    for (auto& w : workers) {
        w.join();
    }
    EXPECT_GE(budget.sample_count(), 1ULL);
}

}  // namespace
