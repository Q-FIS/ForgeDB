#include "memory_guard.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace forge::sec {
namespace {

constexpr std::uint64_t kCgroupV1UnlimitedThreshold = (1ULL << 60);

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) {
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

bool read_file_exact(const std::string& path, std::string& out) {
    out.clear();
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }

    char buf[4096];
    while (true) {
        const ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<std::size_t>(n));
            if (out.size() > (1U << 20)) {
                ::close(fd);
                return false;
            }
            continue;
        }
        if (n == 0) {
            ::close(fd);
            return true;
        }
        if (errno == EINTR) {
            continue;
        }
        ::close(fd);
        return false;
    }
}

bool parse_u64(std::string_view text, std::uint64_t& value) {
    text = trim(text);
    if (text.empty()) {
        return false;
    }
    const char* begin = text.data();
    const char* end = begin + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, value);
    return ec == std::errc{} && ptr == end;
}

std::string join_cgroup_dir(const std::string& root, std::string_view rel) {
    while (!rel.empty() && rel.front() == '/') {
        rel.remove_prefix(1);
    }
    std::string base = root;
    while (base.size() > 1 && base.back() == '/') {
        base.pop_back();
    }
    if (rel.empty()) {
        return base;
    }
    if (base == "/") {
        return "/" + std::string(rel);
    }
    return base + "/" + std::string(rel);
}

std::uint64_t parse_statm_rss_bytes(std::string_view statm, std::size_t page_size) {
    // /proc/self/statm columns: size resident shared text lib data dt (in pages)
    statm = trim(statm);
    const std::size_t sp1 = statm.find_first_of(" \t\r\n");
    if (sp1 == std::string_view::npos) {
        return 0;
    }
    std::string_view rest = trim(statm.substr(sp1 + 1));
    const std::size_t sp2 = rest.find_first_of(" \t\r\n");
    const std::string_view resident_tok =
        (sp2 == std::string_view::npos) ? rest : rest.substr(0, sp2);

    std::uint64_t resident_pages = 0;
    if (!parse_u64(resident_tok, resident_pages)) {
        return 0;
    }
    const std::uint64_t ps = static_cast<std::uint64_t>(page_size);
    if (ps == 0) {
        return 0;
    }
    if (resident_pages > std::numeric_limits<std::uint64_t>::max() / ps) {
        return std::numeric_limits<std::uint64_t>::max();
    }
    return resident_pages * ps;
}

bool controller_list_has(std::string_view controllers, std::string_view target) {
    while (!controllers.empty()) {
        const std::size_t comma = controllers.find(',');
        const std::string_view tok =
            (comma == std::string_view::npos) ? controllers : controllers.substr(0, comma);
        if (tok == target) {
            return true;
        }
        if (comma == std::string_view::npos) {
            break;
        }
        controllers.remove_prefix(comma + 1);
    }
    return false;
}

bool try_read_cgroup_v2(const std::string& dir, MemoryAccounting& acc) {
    std::string current_raw;
    std::string max_raw;
    if (!read_file_exact(dir + "/memory.current", current_raw) ||
        !read_file_exact(dir + "/memory.max", max_raw)) {
        return false;
    }

    std::uint64_t current = 0;
    if (!parse_u64(current_raw, current)) {
        return false;
    }

    const std::string_view max_tok = trim(max_raw);
    if (max_tok == "max") {
        acc.cgroup_bytes = current;
        acc.cgroup_limit_bytes = 0;
        return false;  // unbounded cgroup (e.g. host slice): fall back to process RSS
    }

    std::uint64_t limit = 0;
    if (!parse_u64(max_tok, limit) || limit == 0) {
        return false;
    }

    acc.cgroup_bytes = current;
    acc.cgroup_limit_bytes = limit;
    acc.bytes = current;
    acc.source = MemorySource::cgroup_v2;
    return true;
}

bool try_read_cgroup_v1(const std::string& dir, MemoryAccounting& acc) {
    std::string usage_raw;
    std::string limit_raw;
    if (!read_file_exact(dir + "/memory.usage_in_bytes", usage_raw) ||
        !read_file_exact(dir + "/memory.limit_in_bytes", limit_raw)) {
        return false;
    }

    std::uint64_t usage = 0;
    std::uint64_t limit = 0;
    if (!parse_u64(usage_raw, usage) || !parse_u64(limit_raw, limit)) {
        return false;
    }
    if (limit == 0 || limit >= kCgroupV1UnlimitedThreshold) {
        acc.cgroup_bytes = usage;
        acc.cgroup_limit_bytes = 0;
        return false;
    }

    acc.cgroup_bytes = usage;
    acc.cgroup_limit_bytes = limit;
    acc.bytes = usage;
    acc.source = MemorySource::cgroup_v1;
    return true;
}

}  // namespace

std::uint64_t parse_memory_size(std::string_view spec) {
    if (spec.empty()) {
        throw std::invalid_argument("--memory-limit: size cannot be empty");
    }
    for (unsigned char ch : spec) {
        if (std::isspace(ch)) {
            throw std::invalid_argument(
                "--memory-limit: size must not contain whitespace: '" +
                std::string(spec) + "'");
        }
    }

    std::uint64_t base = 0;
    const char* begin = spec.data();
    const char* end = begin + spec.size();
    auto [ptr, ec] = std::from_chars(begin, end, base);
    if (ec == std::errc::result_out_of_range) {
        throw std::invalid_argument("--memory-limit: value overflows uint64: '" +
                                    std::string(spec) + "'");
    }
    if (ec != std::errc{} || ptr == begin) {
        throw std::invalid_argument("--memory-limit: invalid numeric size: '" +
                                    std::string(spec) + "'");
    }

    const std::string suffix = to_lower_ascii(spec.substr(static_cast<std::size_t>(ptr - begin)));
    std::uint64_t multiplier = 1;
    if (suffix.empty() || suffix == "b") {
        multiplier = 1;
    } else if (suffix == "k" || suffix == "kb" || suffix == "kib") {
        multiplier = 1024ULL;
    } else if (suffix == "m" || suffix == "mb" || suffix == "mib") {
        multiplier = 1024ULL * 1024ULL;
    } else if (suffix == "g" || suffix == "gb" || suffix == "gib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL;
    } else if (suffix == "t" || suffix == "tb" || suffix == "tib") {
        multiplier = 1024ULL * 1024ULL * 1024ULL * 1024ULL;
    } else {
        throw std::invalid_argument("--memory-limit: unknown unit suffix in '" +
                                    std::string(spec) + "'");
    }

    if (base == 0) {
        throw std::invalid_argument("--memory-limit: limit must be greater than 0");
    }
    if (base > std::numeric_limits<std::uint64_t>::max() / multiplier) {
        throw std::invalid_argument("--memory-limit: byte size overflows uint64: '" +
                                    std::string(spec) + "'");
    }
    return base * multiplier;
}

MemoryAccounting read_memory_accounting(const MemoryPaths& paths) {
    MemoryAccounting acc;

    std::size_t page_size = paths.page_size;
    if (page_size == 0) {
        const long ps = ::sysconf(_SC_PAGESIZE);
        page_size = (ps > 0) ? static_cast<std::size_t>(ps) : 4096U;
    }

    std::string statm_raw;
    const bool have_statm = read_file_exact(paths.statm_path, statm_raw);
    if (have_statm) {
        acc.rss_bytes = parse_statm_rss_bytes(statm_raw, page_size);
    }

    std::string cgroup_raw;
    if (read_file_exact(paths.cgroup_proc_path, cgroup_raw)) {
        std::string v2_rel;
        std::string v1_rel;
        bool has_v2 = false;
        bool has_v1 = false;

        std::istringstream iss(cgroup_raw);
        std::string line;
        while (std::getline(iss, line)) {
            const std::size_t c1 = line.find(':');
            if (c1 == std::string::npos) {
                continue;
            }
            const std::size_t c2 = line.find(':', c1 + 1);
            if (c2 == std::string::npos) {
                continue;
            }
            const std::string_view hier = std::string_view(line).substr(0, c1);
            const std::string_view ctrl = std::string_view(line).substr(c1 + 1, c2 - c1 - 1);
            const std::string_view path = trim(std::string_view(line).substr(c2 + 1));

            if (hier == "0" && ctrl.empty()) {
                v2_rel = std::string(path);
                has_v2 = true;
            } else if (controller_list_has(ctrl, "memory")) {
                v1_rel = std::string(path);
                has_v1 = true;
            }
        }

        if (has_v2) {
            const std::string cgroup_dir = join_cgroup_dir(paths.cgroup_fs_root, v2_rel);
            if (try_read_cgroup_v2(cgroup_dir, acc)) {
                return acc;
            }
            // Container root mount fallback: /proc/self/cgroup may still list a parent
            // host path even when /sys/fs/cgroup holds the container's own files.
            if (cgroup_dir != paths.cgroup_fs_root &&
                try_read_cgroup_v2(paths.cgroup_fs_root, acc)) {
                return acc;
            }
        }

        if (has_v1) {
            const std::string mem_root = join_cgroup_dir(paths.cgroup_fs_root, "memory");
            const std::string v1_dir = join_cgroup_dir(mem_root, v1_rel);
            if (try_read_cgroup_v1(v1_dir, acc)) {
                return acc;
            }
            if (v1_dir != mem_root && try_read_cgroup_v1(mem_root, acc)) {
                return acc;
            }
        }
    }

    if (have_statm) {
        acc.bytes = acc.rss_bytes;
        acc.source = MemorySource::proc_rss;
    }
    return acc;
}

MemoryBudget::MemoryBudget(std::uint64_t limit_bytes,
                           double threshold_ratio,
                           std::size_t sample_every_puts,
                           Clock::duration sample_interval,
                           ReaderFn reader,
                           NowFn now_fn)
    : limit_bytes_(limit_bytes),
      sample_every_puts_(sample_every_puts),
      sample_interval_(sample_interval),
      reader_(std::move(reader)),
      now_fn_(std::move(now_fn)) {
    if (!(threshold_ratio > 0.0 && threshold_ratio <= 1.0)) {
        throw std::invalid_argument("MemoryBudget threshold_ratio must be in (0, 1]");
    }
    if (sample_every_puts_ == 0) {
        throw std::invalid_argument("MemoryBudget sample_every_puts must be >= 1");
    }
    if (!reader_) {
        reader_ = []() { return read_memory_accounting(); };
    }
    if (!now_fn_) {
        now_fn_ = []() { return Clock::now(); };
    }

    if (limit_bytes_ > 0) {
        const long double scaled =
            static_cast<long double>(limit_bytes_) * static_cast<long double>(threshold_ratio);
        threshold_bytes_ = (scaled >= static_cast<long double>(limit_bytes_))
                               ? limit_bytes_
                               : static_cast<std::uint64_t>(scaled);

        std::lock_guard<std::mutex> lock(mu_);
        sample_locked(now_fn_());
    }
}

void MemoryBudget::sample_locked(Clock::time_point now) {
    const MemoryAccounting acc = reader_();
    cached_used_bytes_.store(acc.bytes, std::memory_order_release);
    last_source_.store(static_cast<int>(acc.source), std::memory_order_release);
    const auto ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    last_sample_ns_.store(ns, std::memory_order_release);
    sample_count_.fetch_add(1, std::memory_order_relaxed);
}

bool MemoryBudget::allow_put() {
    if (!enabled()) {
        return true;
    }

    const std::uint64_t count = put_counter_.fetch_add(1, std::memory_order_relaxed) + 1;
    const Clock::time_point now = now_fn_();
    const std::int64_t now_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    const std::int64_t prev_ns = last_sample_ns_.load(std::memory_order_acquire);
    const std::int64_t interval_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(sample_interval_).count();

    const bool count_due = (count % sample_every_puts_) == 0;
    const bool time_due = (now_ns - prev_ns) >= interval_ns;

    if (count_due || time_due) {
        std::unique_lock<std::mutex> lock(mu_, std::try_to_lock);
        if (lock.owns_lock()) {
            const std::int64_t latest_ns = last_sample_ns_.load(std::memory_order_acquire);
            if (count_due || (now_ns - latest_ns) >= interval_ns) {
                sample_locked(now);
            }
        }
    }

    return cached_used_bytes_.load(std::memory_order_acquire) <= threshold_bytes_;
}

void MemoryBudget::enforce_put() {
    if (!allow_put()) {
        const std::uint64_t used = cached_used_bytes_.load(std::memory_order_acquire);
        throw MemoryLimitExceeded(
            "memory limit exceeded: used " + std::to_string(used) +
            " bytes (threshold " + std::to_string(threshold_bytes_) +
            " of " + std::to_string(limit_bytes_) + ")");
    }
}

std::uint64_t MemoryBudget::cached_used_bytes() const noexcept {
    return cached_used_bytes_.load(std::memory_order_acquire);
}

std::uint64_t MemoryBudget::refresh_used_bytes() {
    std::lock_guard<std::mutex> lock(mu_);
    sample_locked(now_fn_());
    return cached_used_bytes_.load(std::memory_order_acquire);
}

std::string MemoryBudget::format_metrics() {
    const std::uint64_t used = refresh_used_bytes();
    return "# HELP forge_memory_used_bytes Current process RSS or bounded cgroup memory usage in bytes\n"
           "# TYPE forge_memory_used_bytes gauge\n"
           "forge_memory_used_bytes " +
           std::to_string(used) +
           "\n# HELP forge_memory_limit_bytes Configured ForgeDB memory limit in bytes (0 if unlimited)\n"
           "# TYPE forge_memory_limit_bytes gauge\n"
           "forge_memory_limit_bytes " +
           std::to_string(limit_bytes_) + "\n";
}

MemorySource MemoryBudget::last_source() const noexcept {
    return static_cast<MemorySource>(last_source_.load(std::memory_order_acquire));
}

std::uint64_t MemoryBudget::sample_count() const noexcept {
    return sample_count_.load(std::memory_order_relaxed);
}

}  // namespace forge::sec
