#include <gtest/gtest.h>
#include <string>
#include "forge/http.hpp"

using forge::http::Limits;
using forge::http::ParseStatus;
using forge::http::parse_request;

TEST(HttpLimits, IncompleteHeadersExceedingMaxIs431) {
    Limits limits;
    limits.max_header_bytes = 64;
    
    std::string raw(65,'a');
    auto res = parse_request(raw,limits);

    EXPECT_EQ(res.status, ParseStatus::error);
    EXPECT_EQ(res.error_status, 431);
}

TEST(HttpLimits, HeadersOneByteOverMaxIs431) {
    Limits limits;
    std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    limits.max_header_bytes = req.size()-1;

    auto res = parse_request(req, limits);

    EXPECT_EQ(res.status, ParseStatus::error);
    EXPECT_EQ(res.error_status, 431);
}

TEST(HttpLimits, ContentLengthOverMaxBodyIs413BeforeBodyArrives) {
    Limits limits;
    limits.max_body_bytes = 10;

    std::string req =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 11\r\n"
        "\r\n";
    auto res = parse_request(req, limits);

    EXPECT_EQ(res.status, ParseStatus::error);
    EXPECT_EQ(res.error_status, 413);
}

TEST(HttpLimits, ContentLengthOverflowIs413) {
    Limits limits;
    limits.max_body_bytes = 1024;

    std::string req =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 99999999999999999999999\r\n"
        "\r\n";
    auto res = parse_request(req, limits);

    EXPECT_EQ(res.status, ParseStatus::error);
    EXPECT_EQ(res.error_status, 413);
}

TEST(HttpLimits, ConflictingContentLengthIs400) {
    Limits limits;

    std::string req =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "Content-Length: 10\r\n"
        "\r\n";
    auto res = parse_request(req, limits);

    EXPECT_EQ(res.status, ParseStatus::error);
    EXPECT_EQ(res.error_status, 400);
}

TEST(HttpLimits, IdenticalDuplicateContentLengthIsAllowed) {
    Limits limits;

    std::string req =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Content-Length: 5\r\n"
        "Content-Length: 5\r\n"
        "\r\n"
        "hello";
    auto res = parse_request(req, limits);

    EXPECT_EQ(res.status, ParseStatus::complete);
    EXPECT_EQ(res.request.body, "hello");
}

TEST(HttpLimits, TransferEncodingIs501) {
    Limits limits;

    std::string req =
        "POST / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "0\r\n\r\n";
    auto res = parse_request(req, limits);

    EXPECT_EQ(res.status, ParseStatus::error);
    EXPECT_EQ(res.error_status, 501);
}

TEST(HttpLimits, HeadersExactlyMaxAndBodyExactlyMaxIsComplete) {
    std::string head = "POST / HTTP/1.1\r\nContent-Length: 10\r\n\r\n";
    std::string req = head + "0123456789";
    Limits limits;
    limits.max_header_bytes = head.size();   // body must not count toward this
    limits.max_body_bytes = 10;

    auto res = parse_request(req, limits);
    EXPECT_EQ(res.status, ParseStatus::complete);
    EXPECT_EQ(res.consumed, req.size());
}

TEST(HttpLimits, IncompleteHeadersExactlyMaxNeedsMore) {
    Limits limits;
    limits.max_header_bytes = 64;
    std::string raw(64, 'a');
    EXPECT_EQ(parse_request(raw, limits).status, ParseStatus::need_more);
}

TEST(HttpLimits, PartialBodyNeedsMore) {
    auto res = parse_request("POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nhe", Limits{});
    EXPECT_EQ(res.status, ParseStatus::need_more);
}

TEST(HttpLimits, MalformedContentLengthIs400) {
    for (std::string value : {"", "-5", "+5", "5abc", "5, 5"}) {
        std::string req = "POST / HTTP/1.1\r\nContent-Length: " + value + "\r\n\r\n";
        auto res = parse_request(req, Limits{});
        EXPECT_EQ(res.error_status, 400) << "value: " << value;
    }
}

TEST(HttpLimits, TransferEncodingAnyCaseWithContentLengthIs501) {
    auto res = parse_request(
        "POST / HTTP/1.1\r\nContent-Length: 5\r\ntransfer-encoding: chunked\r\n\r\n", Limits{});
    EXPECT_EQ(res.error_status, 501);
}

TEST(HttpLimits, BareLfOrNulInHeaderValueIs400) {
    for (char bad : {'\n', '\r', '\0'}) {
        std::string req = "GET / HTTP/1.1\r\nX: a";
        req += bad;
        req += "b\r\n\r\n";
        EXPECT_EQ(parse_request(req, Limits{}).error_status, 400);
    }
}

TEST(HttpLimits, ControlCharacterInTargetIs400) {
    auto res = parse_request("GET /a\tb HTTP/1.1\r\n\r\n", Limits{});
    EXPECT_EQ(res.error_status, 400);
}