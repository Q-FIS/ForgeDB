#include "../../../src/sec/auth.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {

class AuthenticatorTest : public ::testing::Test {
protected:
    using Clock = forge::RateLimiter::Clock;

    std::filesystem::path file;

    void SetUp() override {
        auto id = Clock::now().time_since_epoch().count();

        file = std::filesystem::temp_directory_path() /
               ("forge_auth_" + std::to_string(id) + ".txt");
    }

    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove(file, ec);
    }

    void write_file(const std::string& content) {
        std::ofstream out(file);
        ASSERT_TRUE(out.is_open());
        out << content;
        out.close();
        ASSERT_TRUE(out.good());
    }
};

TEST_F(AuthenticatorTest, AcceptsValidKey) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(10.0, 20.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    EXPECT_TRUE(auth.authenticate("valid-key"));
}

TEST_F(AuthenticatorTest, RejectsInvalidKey) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(10.0, 20.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    EXPECT_FALSE(auth.authenticate("wrong-key"));
}

TEST_F(AuthenticatorTest, RejectsKeyWhenNoKeysAreLoaded) {
    write_file("");

    forge::sec::Authenticator auth(10.0, 20.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    EXPECT_FALSE(auth.authenticate("any-key"));
}

TEST_F(AuthenticatorTest, EnforcesRateLimitForValidKey) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(1.0, 2.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto start = Clock::time_point{};

    EXPECT_TRUE(auth.authenticate("valid-key", start));
    EXPECT_TRUE(auth.authenticate("valid-key", start));
    EXPECT_FALSE(auth.authenticate("valid-key", start));
}

TEST_F(AuthenticatorTest, InvalidKeyDoesNotConsumeRateLimitTokens) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(1.0, 2.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto start = Clock::time_point{};

    EXPECT_FALSE(auth.authenticate("wrong-key", start));
    EXPECT_TRUE(auth.authenticate("valid-key", start));
    EXPECT_TRUE(auth.authenticate("valid-key", start));
    EXPECT_FALSE(auth.authenticate("valid-key", start));
}

TEST_F(AuthenticatorTest, AllowsRequestsAfterTokenRefill) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(1.0, 1.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto start = Clock::time_point{};

    EXPECT_TRUE(auth.authenticate("valid-key", start));
    EXPECT_FALSE(auth.authenticate("valid-key", start));

    EXPECT_TRUE(auth.authenticate(
        "valid-key", start + std::chrono::seconds(1)));
}

TEST_F(AuthenticatorTest, CheckReturnsAllowedForValidKey) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(10.0, 20.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto result = auth.check("valid-key", Clock::time_point{});

    EXPECT_EQ(result, forge::sec::Authenticator::Result::Allowed);
}

TEST_F(AuthenticatorTest, CheckReturnsInvalidKeyForUnknownKey) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(10.0, 20.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto result = auth.check("wrong-key", Clock::time_point{});

    EXPECT_EQ(result, forge::sec::Authenticator::Result::InvalidKey);
}

TEST_F(AuthenticatorTest, CheckReturnsRateLimitedWhenLimitExceeded) {
    write_file("valid-key\n");

    forge::sec::Authenticator auth(1.0, 1.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto now = Clock::time_point{};

    EXPECT_EQ(
        auth.check("valid-key", now),
        forge::sec::Authenticator::Result::Allowed
    );

    EXPECT_EQ(
        auth.check("valid-key", now),
        forge::sec::Authenticator::Result::RateLimited
    );
}

TEST_F(AuthenticatorTest, RedactKeyShowsAtMostFourCharacters) {
    EXPECT_EQ(forge::sec::redact_key(""), "(empty)");
    EXPECT_EQ(forge::sec::redact_key("ab"), "a***");
    EXPECT_EQ(forge::sec::redact_key("abcd"), "a***");
    EXPECT_EQ(forge::sec::redact_key("secret-key-1234"), "secr...");
}

TEST_F(AuthenticatorTest, AuthorizeAllowsGetHealthWithoutKey) {
    write_file("valid-key\n");
    forge::sec::Authenticator auth(1.0, 1.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    forge::http::Request req;
    req.method = "GET";
    req.target = "/health";
    EXPECT_FALSE(auth.authorize(req, Clock::time_point{}).has_value());

    req.target = "/health?verbose=1";
    EXPECT_FALSE(auth.authorize(req, Clock::time_point{}).has_value());

    // Non-GET to /health is not exempt.
    req.method = "POST";
    req.target = "/health";
    auto resp = auth.authorize(req, Clock::time_point{});
    ASSERT_TRUE(resp.has_value());
    EXPECT_EQ(resp->status, 401);
}

TEST_F(AuthenticatorTest, AuthorizeRejectsMissingMalformedAndInvalidKeysWith401) {
    write_file("valid-key\n");
    forge::sec::Authenticator auth(10.0, 20.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto now = Clock::time_point{};

    // Missing Authorization header
    forge::http::Request missing;
    missing.method = "POST";
    missing.target = "/v1/search";
    auto r1 = auth.authorize(missing, now);
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->status, 401);
    EXPECT_EQ(r1->body, R"({"error": "missing or invalid API key"})");
    EXPECT_NE(
        std::find(
            r1->headers.begin(), r1->headers.end(),
            forge::http::Header{"WWW-Authenticate", "Bearer"}
        ),
        r1->headers.end()
    );

    // Non-Bearer scheme
    forge::http::Request basic = missing;
    basic.headers.push_back({"Authorization", "Basic dXNlcjpwYXNz"});
    auto r2 = auth.authorize(basic, now);
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r2->status, 401);

    // Empty Bearer token
    forge::http::Request empty_bearer = missing;
    empty_bearer.headers.push_back({"Authorization", "Bearer "});
    auto r3 = auth.authorize(empty_bearer, now);
    ASSERT_TRUE(r3.has_value());
    EXPECT_EQ(r3->status, 401);

    // Wrong key (case-insensitive header and scheme)
    forge::http::Request wrong = missing;
    wrong.headers.push_back({"authorization", "bearer wrong-key"});
    auto r4 = auth.authorize(wrong, now);
    ASSERT_TRUE(r4.has_value());
    EXPECT_EQ(r4->status, 401);
}

TEST_F(AuthenticatorTest, AuthorizeEnforcesRateLimitAndSetsRetryAfterRoundedUp) {
    write_file("valid-key\n");
    // 2 tokens/sec, burst 1 -> after 1 request, next at +100ms needs 0.45s -> Retry-After: 1
    forge::sec::Authenticator auth(2.0, 1.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    forge::http::Request req;
    req.method = "POST";
    req.target = "/v1/search";
    req.headers.push_back({"Authorization", "Bearer valid-key"});

    const auto t0 = Clock::time_point{} + std::chrono::seconds(100);
    EXPECT_FALSE(auth.authorize(req, t0).has_value());

    auto limited = auth.authorize(req, t0 + std::chrono::milliseconds(100));
    ASSERT_TRUE(limited.has_value());
    EXPECT_EQ(limited->status, 429);
    EXPECT_NE(
        std::find(
            limited->headers.begin(), limited->headers.end(),
            forge::http::Header{"Retry-After", "1"}
        ),
        limited->headers.end()
    );

    // After 500ms at 2 req/s, 1 token has refilled.
    EXPECT_FALSE(auth.authorize(req, t0 + std::chrono::milliseconds(500)).has_value());
}

TEST_F(AuthenticatorTest, AuthorizePeriodicCleanupAndConcurrentReloads) {
    write_file("key-a\nkey-b\n");
    forge::sec::Authenticator auth(1000.0, 2000.0);
    ASSERT_TRUE(auth.load_keys(file.string()));

    const auto t0 = Clock::time_point{} + std::chrono::seconds(1000);
    forge::http::Request req_a{"POST", "/v1/search", "HTTP/1.1", {{"Authorization", "Bearer key-a"}}, ""};
    forge::http::Request req_b{"POST", "/v1/search", "HTTP/1.1", {{"Authorization", "Bearer key-b"}}, ""};

    EXPECT_FALSE(auth.authorize(req_a, t0).has_value());
    EXPECT_EQ(auth.tracked_keys(), 1u);

    // After 256 checks at t0 + 15 minutes, idle key-a is evicted.
    const auto t1 = t0 + std::chrono::minutes(15);
    for (int i = 0; i < 256; ++i) {
        EXPECT_FALSE(auth.authorize(req_b, t1).has_value());
    }
    EXPECT_EQ(auth.tracked_keys(), 1u);

    // Concurrent authorize and SIGHUP-style reload under TSan.
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 500; ++i) {
                (void)auth.authorize(req_b, t1);
            }
        });
    }
    for (int i = 0; i < 20; ++i) {
        write_file(i % 2 == 0 ? "key-b\nkey-c\n" : "key-b\n");
        EXPECT_TRUE(auth.load_keys(file.string()));
    }
    for (auto& th : threads) {
        th.join();
    }
}

} // namespace
