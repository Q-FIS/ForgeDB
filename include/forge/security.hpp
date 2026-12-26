
#pragma once


#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

namespace forge {

/// A token bucket per key (an API key, or a client's IP address).
///
/// Each key's bucket holds up to `burst` tokens and refills at
/// `rate_per_second`, continuously.
///
/// A new key starts with a full bucket.
/// Each allowed request consumes one token.
///
/// Time is passed in so tests can use a fake clock.
/// Thread-safe.
class RateLimiter {
public:
    using Clock = std::chrono::steady_clock;

    /// rate_per_second must be positive and burst must be >= 1.
    RateLimiter(double rate_per_second, double burst);

    /// Consumes one token if available.
    /// Returns false if the bucket has insufficient tokens.
    bool allow(std::string_view key, Clock::time_point now);

    /// Returns the time until one complete token is available.
    Clock::duration retry_after(
        std::string_view key,
        Clock::time_point now
    ) const;

    /// Removes buckets that have been idle for at least `idle`.
    void forget_idle(
        Clock::time_point now,
        Clock::duration idle
    );

    /// Returns the number of currently tracked keys.
    std::size_t tracked_keys() const;

private:
    struct Bucket {
        double tokens;
        Clock::time_point last_refill;
        Clock::time_point last_seen;
    };

    double rate_;
    double burst_;

    mutable std::mutex mutex_;

    std::map<std::string, Bucket, std::less<>> buckets_;
};

/// Compares two secrets without early-exit byte comparison.
bool constant_time_equals(
    std::string_view a,
    std::string_view b
);

/// Drops root privileges to the specified user.
///
/// The caller must perform any operations requiring root privileges
/// (such as binding a privileged port) before calling this function.
///
/// Throws std::runtime_error if the user cannot be found or any
/// privilege-dropping operation fails.
void drop_privileges(const std::string& username);

/// Configures process resource limits.
///
/// Raises the soft RLIMIT_NOFILE limit to its hard limit and
/// disables core dumps.
///
/// Throws std::runtime_error if a required operation fails.
void configure_resource_limits();

/// Enables PR_SET_NO_NEW_PRIVS for the calling thread.
///
/// This should be called before creating worker threads so that
/// subsequently created threads inherit the setting.
///
/// Throws std::runtime_error if the operation fails.
void enable_no_new_privileges();

/// Installs the seccomp syscall allowlist.
///
/// Must be called only after the application's required startup
/// operations and threads have been initialized.
///
/// Throws std::runtime_error if filter installation fails.
void install_seccomp_filter();


} // namespace forge
