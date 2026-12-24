
#include "forge/security.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>

namespace forge {

RateLimiter::RateLimiter(
    double rate_per_second,
    double burst
)
    : rate_(rate_per_second),
      burst_(burst)
{
    if (!(rate_ > 0.0) || !(burst_ >= 1.0)) {
        throw std::invalid_argument(
            "rate_per_second must be positive and burst must be at least 1"
        );
    }
}


// Allows a request if at least one token is available.
bool RateLimiter::allow(
    std::string_view key,
    Clock::time_point now
) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = buckets_.find(key);

    // Create a new bucket with full capacity.
    if (it == buckets_.end()) {
        auto result = buckets_.try_emplace(
            std::string(key),
            Bucket{burst_, now, now}
        );

        it = result.first;
    }

    Bucket& bucket = it->second;

    // Lazy token refill.
    if (now > bucket.last_refill) {
        auto elapsed = now - bucket.last_refill;

        double elapsed_seconds =
            std::chrono::duration<double>(elapsed).count();

        bucket.tokens = std::min(
            burst_,
            bucket.tokens + elapsed_seconds * rate_
        );

        bucket.last_refill = now;
    }

    // Update last-seen time.
    bucket.last_seen = now;

    // Consume one token if available.
    if (bucket.tokens >= 1.0) {
        bucket.tokens -= 1.0;
        return true;
    }

    // Do not consume a token when refusing a request.
    return false;
}


// Calculates the time until one complete token is available.
RateLimiter::Clock::duration
RateLimiter::retry_after(
    std::string_view key,
    Clock::time_point now
) const {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = buckets_.find(key);

    // An unknown key starts with a full bucket.
    if (it == buckets_.end()) {
        return Clock::duration::zero();
    }

    const Bucket& bucket = it->second;

    // Work on a local copy.
    double tokens = bucket.tokens;

    // Calculate effective tokens at the supplied time.
    if (now > bucket.last_refill) {
        auto elapsed = now - bucket.last_refill;

        double elapsed_seconds =
            std::chrono::duration<double>(elapsed).count();

        tokens = std::min(
            burst_,
            tokens + elapsed_seconds * rate_
        );
    }

    // A complete token is already available.
    if (tokens >= 1.0) {
        return Clock::duration::zero();
    }

    // Calculate time needed to obtain one token.
    double seconds_needed = (1.0 - tokens) / rate_;

    return std::chrono::ceil<Clock::duration>(
        std::chrono::duration<double>(seconds_needed)
    );
}


// Removes buckets that have been idle for at least the given duration.
void RateLimiter::forget_idle(
    Clock::time_point now,
    Clock::duration idle
) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = buckets_.begin();

    while (it != buckets_.end()) {
        bool old_enough =
            now >= it->second.last_seen &&
            now - it->second.last_seen >= idle;

        if (old_enough) {
            it = buckets_.erase(it);
        } else {
            ++it;
        }
    }
}


// Returns the number of currently tracked keys.
std::size_t RateLimiter::tracked_keys() const {
    std::lock_guard<std::mutex> lock(mutex_);

    return buckets_.size();
}


// Compares two secrets without early-exit byte comparison.
bool constant_time_equals(
    std::string_view a,
    std::string_view b
) {
    // Length is not secret.
    if (a.size() != b.size()) {
        return false;
    }

    unsigned char difference = 0;

    // Examine every byte, regardless of mismatches.
    for (std::size_t i = 0; i < a.size(); ++i) {
        unsigned char ca =
            static_cast<unsigned char>(a[i]);

        unsigned char cb =
            static_cast<unsigned char>(b[i]);

        difference |= static_cast<unsigned char>(ca ^ cb);
    }

    // Check accumulated result only after the loop.
    return difference == 0;
}

} // namespace forge
