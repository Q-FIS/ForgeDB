#pragma once

#include "api_keys.hpp"
#include "forge/http.hpp"
#include "forge/security.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace forge::sec {

/// Returns at most the first 4 characters of an API key for safe logging.
std::string redact_key(std::string_view key);

/// Extracts the Bearer token from a request's Authorization header, if present
/// and syntactically valid ("Bearer <non-empty-token>").
std::optional<std::string_view> extract_bearer_token(
    const http::Request& request
);

class Authenticator {
public:
    enum class Result {
        Allowed,
        InvalidKey,
        RateLimited
    };

    Authenticator(double rate_per_second, double burst);

    bool load_keys(
        const std::string& filename,
        std::string* error = nullptr
    );

    // Returns a detailed result for HTTP authentication.
    Result check(
        std::string_view key,
        RateLimiter::Clock::time_point now
    );

    /// Authenticates and rate-limits an incoming HTTP request before routing.
    /// Returns std::nullopt when the request may proceed, or a 401/429
    /// Response when it must be rejected. GET /health is always allowed.
    std::optional<http::Response> authorize(
        const http::Request& request
    );
    std::optional<http::Response> authorize(
        const http::Request& request,
        RateLimiter::Clock::time_point now
    );

    // Existing convenience methods.
    bool authenticate(std::string_view key);

    bool authenticate(
        std::string_view key,
        RateLimiter::Clock::time_point now
    );

    // Returns the remaining wait time for a rate-limited key.
    RateLimiter::Clock::duration retry_after(
        std::string_view key,
        RateLimiter::Clock::time_point now
    ) const;

    // Removes inactive rate-limit entries.
    void forget_idle(
        RateLimiter::Clock::time_point now,
        RateLimiter::Clock::duration idle
    );

    std::size_t tracked_keys() const;

private:
    static constexpr std::uint64_t kCleanupInterval = 256;
    static constexpr auto kIdleTtl = std::chrono::minutes(10);

    ApiKeyStore keys_;
    RateLimiter limiter_;
    std::atomic<std::uint64_t> check_count_{0};
};

} // namespace forge::sec
