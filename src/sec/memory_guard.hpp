// Internal SEC-8 memory-limit accounting and budget guard.
// Exposed inside forge::sec without modifying lead-owned include/forge/*.hpp yet.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

namespace forge::sec {

/// Raised when a write (`put`) is refused because process or cgroup memory
/// exceeds 90% of `--memory-limit` (mapped by HTTP/API to 507 Insufficient Storage).
struct MemoryLimitExceeded : std::runtime_error {
    using std::runtime_error::runtime_error;
};

/// Parses a human-readable byte size (e.g. "500M", "2G", "512K", "1048576").
/// Accepts K/M/G/T (case-insensitive, optional 'iB' or 'B') in binary multiples
/// of 1024. Throws std::invalid_argument on empty, zero, malformed, or overflow.
std::uint64_t parse_memory_size(std::string_view spec);

/// File paths read for Linux memory accounting; overridable in unit tests.
struct MemoryPaths {
    std::string statm_path = "/proc/self/statm";
    std::string cgroup_proc_path = "/proc/self/cgroup";
    std::string cgroup_fs_root = "/sys/fs/cgroup";
    std::size_t page_size = 0;  // 0 => query sysconf(_SC_PAGESIZE)
};

enum class MemorySource {
    none,
    proc_rss,
    cgroup_v2,
    cgroup_v1,
};

struct MemoryAccounting {
    std::uint64_t bytes = 0;               // effective memory compared against limit
    std::uint64_t rss_bytes = 0;           // resident bytes from /proc/self/statm
    std::uint64_t cgroup_bytes = 0;        // cgroup memory.current / memory.usage_in_bytes
    std::uint64_t cgroup_limit_bytes = 0;  // finite cgroup limit (0 if "max" / unbounded)
    MemorySource source = MemorySource::none;
};

/// Reads process RSS (/proc/self/statm) and cgroup memory counters. Uses the
/// cgroup's current usage when running inside a memory-bounded cgroup (matching
/// the cgroup OOM killer), otherwise uses process resident set size (RSS).
MemoryAccounting read_memory_accounting(const MemoryPaths& paths = {});

/// Thread-safe, amortized memory budget guard for write paths (`put`).
/// Samples Linux memory counters at most once every `sample_every_puts` puts
/// or once per `sample_interval` (whichever comes first) to keep puts fast.
class MemoryBudget {
public:
    using Clock = std::chrono::steady_clock;
    using ReaderFn = std::function<MemoryAccounting()>;
    using NowFn = std::function<Clock::time_point()>;

    explicit MemoryBudget(std::uint64_t limit_bytes,
                          double threshold_ratio = 0.90,
                          std::size_t sample_every_puts = 100,
                          Clock::duration sample_interval = std::chrono::seconds{1},
                          ReaderFn reader = {},
                          NowFn now_fn = {});

    bool enabled() const noexcept { return limit_bytes_ > 0; }
    std::uint64_t limit_bytes() const noexcept { return limit_bytes_; }
    std::uint64_t threshold_bytes() const noexcept { return threshold_bytes_; }

    /// Returns true if a put is allowed (usage <= threshold_bytes) or if disabled.
    /// Amortizes /proc or cgroup reads across `sample_every_puts` or `sample_interval`.
    bool allow_put();

    /// Checks allow_put() and throws MemoryLimitExceeded if over threshold.
    void enforce_put();

    /// Returns the most recently sampled usage without performing I/O.
    std::uint64_t cached_used_bytes() const noexcept;

    /// Forces an immediate refresh of the memory counter and returns bytes used.
    std::uint64_t refresh_used_bytes();

    /// Formats Prometheus gauge lines for `/metrics`:
    /// `forge_memory_used_bytes` and `forge_memory_limit_bytes`.
    std::string format_metrics();

    MemorySource last_source() const noexcept;
    std::uint64_t sample_count() const noexcept;

private:
    void sample_locked(Clock::time_point now);

    std::uint64_t limit_bytes_ = 0;
    std::uint64_t threshold_bytes_ = 0;
    std::size_t sample_every_puts_ = 100;
    Clock::duration sample_interval_{std::chrono::seconds{1}};
    ReaderFn reader_;
    NowFn now_fn_;

    std::atomic<std::uint64_t> put_counter_{0};
    std::atomic<std::uint64_t> cached_used_bytes_{0};
    std::atomic<std::int64_t> last_sample_ns_{0};
    std::atomic<int> last_source_{static_cast<int>(MemorySource::none)};
    std::atomic<std::uint64_t> sample_count_{0};
    mutable std::mutex mu_;
};

}  // namespace forge::sec
