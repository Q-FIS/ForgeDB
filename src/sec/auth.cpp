#include "auth.hpp"

#include <algorithm>
#include <cctype>

namespace forge::sec {
namespace {

bool equals_ignore_case(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string_view request_path(std::string_view target) {
    const auto q = target.find('?');
    return q == std::string_view::npos ? target : target.substr(0, q);
}

std::string_view find_header(
    const http::Request& request,
    std::string_view name
) {
    for (const auto& h : request.headers) {
        if (equals_ignore_case(h.name, name)) {
            return h.value;
        }
    }
    return {};
}

http::Response make_unauthorized() {
    http::Response resp;
    resp.status = 401;
    resp.headers = {
        {"Content-Type", "application/json"},
        {"WWW-Authenticate", "Bearer"},
    };
    resp.body = R"({"error": "missing or invalid API key"})";
    return resp;
}

http::Response make_rate_limited(RateLimiter::Clock::duration wait) {
    auto seconds = std::chrono::ceil<std::chrono::seconds>(wait).count();
    if (seconds < 1) {
        seconds = 1;
    }

    http::Response resp;
    resp.status = 429;
    resp.headers = {
        {"Content-Type", "application/json"},
        {"Retry-After", std::to_string(seconds)},
    };
    resp.body = R"({"error": "rate limit exceeded"})";
    return resp;
}

} // namespace

std::string redact_key(std::string_view key) {
    if (key.empty()) {
        return "(empty)";
    }
    if (key.size() <= 4) {
        return std::string(key.substr(0, 1)) + "***";
    }
    return std::string(key.substr(0, 4)) + "...";
}

std::optional<std::string_view> extract_bearer_token(
    const http::Request& request
) {
    const std::string_view auth = find_header(request, "Authorization");
    constexpr std::string_view kPrefix = "Bearer ";
    if (auth.size() <= kPrefix.size()) {
        return std::nullopt;
    }
    if (!equals_ignore_case(auth.substr(0, kPrefix.size()), kPrefix)) {
        return std::nullopt;
    }
    const std::string_view token = auth.substr(kPrefix.size());
    if (token.empty()) {
        return std::nullopt;
    }
    return token;
}

Authenticator::Authenticator(double rate_per_second, double burst)
    : limiter_(rate_per_second, burst) {
}

bool Authenticator::load_keys(
    const std::string& filename,
    std::string* error
) {
    return keys_.load(filename, error);
}

Authenticator::Result Authenticator::check(
    std::string_view key,
    RateLimiter::Clock::time_point now
) {
    // First verify whether the API key is valid.
    if (!keys_.contains(key)) {
        return Result::InvalidKey;
    }

    // Periodically evict idle buckets so memory stays bounded.
    if ((check_count_.fetch_add(1, std::memory_order_relaxed) + 1) %
            kCleanupInterval ==
        0) {
        limiter_.forget_idle(now, kIdleTtl);
    }

    // Then apply the per-key rate limit.
    if (!limiter_.allow(key, now)) {
        return Result::RateLimited;
    }

    return Result::Allowed;
}

std::optional<http::Response> Authenticator::authorize(
    const http::Request& request
) {
    return authorize(request, RateLimiter::Clock::now());
}

std::optional<http::Response> Authenticator::authorize(
    const http::Request& request,
    RateLimiter::Clock::time_point now
) {
    if (request.method == "GET" && request_path(request.target) == "/health") {
        return std::nullopt;
    }

    const auto token = extract_bearer_token(request);
    if (!token.has_value()) {
        return make_unauthorized();
    }

    switch (check(*token, now)) {
        case Result::Allowed:
            return std::nullopt;
        case Result::InvalidKey:
            return make_unauthorized();
        case Result::RateLimited:
            return make_rate_limited(limiter_.retry_after(*token, now));
    }

    return make_unauthorized();
}

bool Authenticator::authenticate(std::string_view key) {
    return authenticate(key, RateLimiter::Clock::now());
}

bool Authenticator::authenticate(
    std::string_view key,
    RateLimiter::Clock::time_point now
) {
    return check(key, now) == Result::Allowed;
}

RateLimiter::Clock::duration Authenticator::retry_after(
    std::string_view key,
    RateLimiter::Clock::time_point now
) const {
    return limiter_.retry_after(key, now);
}

void Authenticator::forget_idle(
    RateLimiter::Clock::time_point now,
    RateLimiter::Clock::duration idle
) {
    limiter_.forget_idle(now, idle);
}

std::size_t Authenticator::tracked_keys() const {
    return limiter_.tracked_keys();
}

} // namespace forge::sec
