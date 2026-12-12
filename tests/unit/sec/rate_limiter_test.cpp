
#include "forge/security.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>
#include <atomic>
#include <thread>
#include <vector>

namespace {

using Clock = forge::RateLimiter::Clock;

TEST(RateLimiterTest, StartsWithFullBucket) {
    forge::RateLimiter limiter(1.0, 2.0);
    const auto now = Clock::time_point{};

    EXPECT_TRUE(limiter.allow("client", now));
    EXPECT_TRUE(limiter.allow("client", now));
    EXPECT_FALSE(limiter.allow("client", now));
}

TEST(RateLimiterTest, RetryAfterReturnsZeroForUnknownKey) {
    forge::RateLimiter limiter(1.0, 2.0);

    EXPECT_EQ(
        limiter.retry_after("unknown", Clock::time_point{}),
        Clock::duration::zero()
    );
}

TEST(RateLimiterTest, RetryAfterCalculatesRequiredWait) {
    forge::RateLimiter limiter(1.0, 1.0);
    const auto now = Clock::time_point{};

    ASSERT_TRUE(limiter.allow("client", now));
    ASSERT_FALSE(limiter.allow("client", now));

    const auto wait = limiter.retry_after("client", now);

    EXPECT_GE(wait, std::chrono::seconds(1));
}

TEST(RateLimiterTest, RetryAfterAccountsForPartialRefill) {
    forge::RateLimiter limiter(1.0, 1.0);
    const auto now = Clock::time_point{};

    ASSERT_TRUE(limiter.allow("client", now));
    ASSERT_FALSE(limiter.allow("client", now));

    const auto wait = limiter.retry_after(
        "client", now + std::chrono::milliseconds(400)
    );

    EXPECT_GT(wait, Clock::duration::zero());
    EXPECT_LT(wait, std::chrono::seconds(1));
}

TEST(RateLimiterTest, ForgetIdleRemovesInactiveBuckets) {
    forge::RateLimiter limiter(1.0, 2.0);
    const auto now = Clock::time_point{};

    ASSERT_TRUE(limiter.allow("client", now));
    ASSERT_EQ(limiter.tracked_keys(), 1u);

    limiter.forget_idle(
        now + std::chrono::seconds(10),
        std::chrono::seconds(5)
    );

    EXPECT_EQ(limiter.tracked_keys(), 0u);
}

TEST(RateLimiterTest, ForgetIdlePreservesActiveBuckets) {
    forge::RateLimiter limiter(1.0, 2.0);
    const auto now = Clock::time_point{};

    ASSERT_TRUE(limiter.allow("client", now));

    limiter.forget_idle(
        now + std::chrono::seconds(3),
        std::chrono::seconds(5)
    );

    EXPECT_EQ(limiter.tracked_keys(), 1u);
}

TEST(RateLimiterTest, ForgetIdleRemovesOnlyInactiveBuckets) {
    forge::RateLimiter limiter(1.0, 2.0);
    const auto now = Clock::time_point{};

    ASSERT_TRUE(limiter.allow("old-client", now));
    ASSERT_TRUE(limiter.allow(
        "active-client", now + std::chrono::seconds(8)
    ));

    limiter.forget_idle(
        now + std::chrono::seconds(10),
        std::chrono::seconds(5)
    );

    EXPECT_EQ(limiter.tracked_keys(), 1u);
    EXPECT_TRUE(limiter.allow(
        "active-client", now + std::chrono::seconds(10)
    ));
}

TEST(RateLimiterTest, RejectsInvalidConfiguration) {
    EXPECT_THROW(
        forge::RateLimiter(0.0, 2.0),
        std::invalid_argument
    );

    EXPECT_THROW(
        forge::RateLimiter(1.0, 0.0),
        std::invalid_argument
    );
}

TEST(RateLimiterTest, RetryAfterRoundsUpToClockTick) {
    forge::RateLimiter limiter(3.0, 1.0);

    const auto now = Clock::time_point{};

    ASSERT_TRUE(limiter.allow("client", now));
    ASSERT_FALSE(limiter.allow("client", now));

    const auto wait = limiter.retry_after("client", now);

    const auto expected = std::chrono::ceil<Clock::duration>(
        std::chrono::duration<double>(1.0 / 3.0)
    );

    EXPECT_EQ(wait, expected);
}

TEST(RateLimiterTest, AllowsOnlyOneThreadWithOneAvailableToken) {
    forge::RateLimiter limiter(0.001, 1.0);

    const auto now = Clock::time_point{};

    constexpr int thread_count = 16;

    std::atomic<int> allowed{0};

    std::vector<std::thread> threads;

    for (int i = 0; i < thread_count; ++i) {
        threads.emplace_back([&]() {
            if (limiter.allow("shared-client", now)) {
                ++allowed;
            }
        });
    }

    for (auto& thread : threads) {
        thread.join();
    }

    EXPECT_EQ(allowed.load(), 1);
}

} // namespace
