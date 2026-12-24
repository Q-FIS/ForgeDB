
#include "forge/security.hpp"

#include <gtest/gtest.h>
#include <atomic>
#include <string>
#include <chrono>
#include <thread>
#include <vector>

namespace {

using Clock = forge::RateLimiter::Clock;

// 1. A new client starts with a full bucket.
// The bucket allows exactly 'burst' requests immediately.
TEST(RateLimiterContract, EnforcesBurstLimit) {
    forge::RateLimiter limiter(1.0, 3.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_TRUE(limiter.allow("client-A", start));

    EXPECT_FALSE(limiter.allow("client-A", start));
}

// 2. Tokens refill according to rate_per_second.
TEST(RateLimiterContract, RefillsTokensOverTime) {
    forge::RateLimiter limiter(2.0, 2.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_FALSE(limiter.allow("client-A", start));

    // At 500 ms, 2 tokens/second produces 1 new token.
    const auto later = start + std::chrono::milliseconds(500);

    EXPECT_TRUE(limiter.allow("client-A", later));
    EXPECT_FALSE(limiter.allow("client-A", later));
}

// 3. Different clients must have independent buckets.
TEST(RateLimiterContract, TracksEachKeyIndependently) {
    forge::RateLimiter limiter(1.0, 1.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_FALSE(limiter.allow("client-A", start));

    // Client B has its own full bucket.
    EXPECT_TRUE(limiter.allow("client-B", start));

    EXPECT_EQ(limiter.tracked_keys(), 2U);
}

// 4. retry_after returns zero when a token is available.
TEST(RateLimiterContract, RetryAfterIsZeroWhenTokenIsAvailable) {
    forge::RateLimiter limiter(1.0, 1.0);
    const auto start = Clock::time_point{};

    EXPECT_EQ(
        limiter.retry_after("unknown-client", start),
        Clock::duration::zero()
    );

    EXPECT_EQ(
        limiter.retry_after("client-A", start),
        Clock::duration::zero()
    );
}

// 5. retry_after calculates how long until one token is available.
TEST(RateLimiterContract, CalculatesRetryAfterCorrectly) {
    forge::RateLimiter limiter(2.0, 1.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_FALSE(limiter.allow("client-A", start));

    // After 250 ms, 0.5 tokens have been refilled.
    // Another 250 ms is needed to reach one token.
    const auto check_time = start + std::chrono::milliseconds(250);

    const auto retry = limiter.retry_after("client-A", check_time);

    EXPECT_EQ(retry, std::chrono::milliseconds(250));
}

// 6. Calling retry_after must not modify the bucket.
TEST(RateLimiterContract, RetryAfterDoesNotModifyBucket) {
    forge::RateLimiter limiter(2.0, 1.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_FALSE(limiter.allow("client-A", start));

    const auto check_time = start + std::chrono::milliseconds(250);

    // Repeated calls should calculate the same result.
    EXPECT_EQ(
        limiter.retry_after("client-A", check_time),
        std::chrono::milliseconds(250)
    );

    EXPECT_EQ(
        limiter.retry_after("client-A", check_time),
        std::chrono::milliseconds(250)
    );

    // At 500 ms, one token should be available.
    const auto later = start + std::chrono::milliseconds(500);
    EXPECT_TRUE(limiter.allow("client-A", later));
}

// 7. forget_idle removes keys that have been inactive long enough.
TEST(RateLimiterContract, RemovesIdleKeys) {
    forge::RateLimiter limiter(1.0, 2.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));
    EXPECT_TRUE(limiter.allow("client-B", start));

    EXPECT_EQ(limiter.tracked_keys(), 2U);

    const auto later = start + std::chrono::seconds(10);

    // Activity updates client A's last_seen timestamp.
    EXPECT_TRUE(limiter.allow("client-A", later));

    // Client B has been idle for 10 seconds.
    limiter.forget_idle(later, std::chrono::seconds(5));

    EXPECT_EQ(limiter.tracked_keys(), 1U);

    // Client A should still exist.
    EXPECT_TRUE(limiter.allow("client-A", later));
    EXPECT_FALSE(limiter.allow("client-A", later));
}

// 8. A recently active key must not be removed.
TEST(RateLimiterContract, KeepsRecentlyActiveKeys) {
    forge::RateLimiter limiter(1.0, 2.0);
    const auto start = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client-A", start));

    const auto later = start + std::chrono::seconds(4);

    limiter.forget_idle(later, std::chrono::seconds(5));

    EXPECT_EQ(limiter.tracked_keys(), 1U);
}

// 9. constant_time_equals should return true for equal strings.
TEST(ConstantTimeEqualsContract, ReturnsTrueForEqualStrings) {
    EXPECT_TRUE(forge::constant_time_equals("secret", "secret"));
    EXPECT_TRUE(forge::constant_time_equals("", ""));
}

// 10. It should return false when contents differ.
TEST(ConstantTimeEqualsContract, ReturnsFalseForDifferentStrings) {
    EXPECT_FALSE(forge::constant_time_equals("secret", "secreT"));
    EXPECT_FALSE(forge::constant_time_equals("abc", "abd"));
}

// 11. Different lengths should return false.
TEST(ConstantTimeEqualsContract, ReturnsFalseForDifferentLengths) {
    EXPECT_FALSE(forge::constant_time_equals("secret", "secrets"));
    EXPECT_FALSE(forge::constant_time_equals("abc", ""));
}

// 12. It must correctly compare strings containing null bytes.
TEST(ConstantTimeEqualsContract, HandlesEmbeddedNullBytes) {
    const std::string first("ab\0cd", 5);
    const std::string same("ab\0cd", 5);
    const std::string different("ab\0ce", 5);

    EXPECT_TRUE(forge::constant_time_equals(first, same));
    EXPECT_FALSE(forge::constant_time_equals(first, different));
}

// 13. Concurrent calls must not corrupt the shared bucket state.
TEST(RateLimiterContract, HandlesConcurrentRequestsSafely) {
    constexpr int thread_count = 8;
    constexpr int requests_per_thread = 100;
    constexpr int total_requests =
        thread_count * requests_per_thread;

    // The bucket starts with enough tokens for every request.
    forge::RateLimiter limiter(1.0, total_requests);
    const auto start = Clock::time_point{};

    std::vector<std::thread> threads;
    std::atomic<int> accepted{0};

    for (int i = 0; i < thread_count; ++i) {
        threads.emplace_back([&]() {
            for (int j = 0; j < requests_per_thread; ++j) {
                if (limiter.allow("shared-client", start)) {
                    ++accepted;
                }
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(accepted.load(), total_requests);
    EXPECT_EQ(limiter.tracked_keys(), 1U);
}

} // namespace
