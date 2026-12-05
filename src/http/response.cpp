// src/http/response.cpp
//
// Builds HTTP responses: status reason phrases, the Response::json / text /
// error helpers, and serialize(), which turns a Response into the exact bytes
// that go on the wire.

#include "forge/http.hpp"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace forge::http {

// Maps a status code to its reason phrase. Any status not listed in the
// contract table returns "Unknown".
std::string_view reason_phrase(int status) {
    switch (status) {
        case 200:
            return "OK";
        case 201:
            return "Created";
        case 400:
            return "Bad Request";
        case 404:
            return "Not Found";
        case 405:
            return "Method Not Allowed";
        case 409:
            return "Conflict";
        case 413:
            return "Content Too Large";
        case 431:
            return "Request Header Fields Too Large";
        case 500:
            return "Internal Server Error";
        case 501:
            return "Not Implemented";
        case 503:
            return "Service Unavailable";
        default:
            return "Unknown";
    }
}

// Builds a response with a JSON Content-Type. The body is taken as-is; the
// caller is responsible for it being valid JSON.
Response Response::json(int status, std::string body) {
    Response res;
    res.status = status;
    res.headers.push_back(Header{"Content-Type", "application/json"});
    res.body = std::move(body);
    return res;
}

// Builds a response with a plain-text Content-Type.
Response Response::text(int status, std::string body) {
    Response res;
    res.status = status;
    res.headers.push_back(Header{"Content-Type", "text/plain; charset=utf-8"});
    res.body = std::move(body);
    return res;
}

namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

// Appends `input` to `out`, escaped so it is safe inside a JSON string
// (between the surrounding double quotes).
//
// Escapes applied:
//   double quote      -> \"
//   backslash         -> \\ (two backslashes)
//   newline           -> \n
//   carriage return   -> \r
//   tab               -> \t
//   other bytes < 0x20 -> \u00XX
// All other bytes (including those >= 0x80, e.g. UTF-8) pass through unchanged.

void append_json_escaped(std::string& out, std::string_view input) {
    out.reserve(out.size() + input.size());

    // unsigned char so bytes >= 0x80 are never treated as negative values.
    for (unsigned char ch : input) {
        switch (ch) {
            case '"':
                out.append("\\\"");
                break;
            case '\\':
                out.append("\\\\");
                break;
            case '\n':
                out.append("\\n");
                break;
            case '\r':
                out.append("\\r");
                break;
            case '\t':
                out.append("\\t");
                break;
            default:
                if (ch < 0x20) {
                    // Remaining control characters: \u00XX with two hex digits.
                    out.append("\\u00");
                    out.push_back(kHexDigits[(ch >> 4) & 0x0F]);
                    out.push_back(kHexDigits[ch & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
}

}  // namespace

// Builds a JSON error response: {"error": "<message>"}.
// The message is escaped, so quotes, newlines etc. still yield valid JSON.
Response Response::error(int status, std::string_view message) {
    std::string body;
    // 24 is slack for the fixed text: {"error": " ... "} plus a few escapes.
    body.reserve(message.size() + 24);
    body.append("{\"error\": \"");
    append_json_escaped(body, message);
    body.append("\"}");
    return Response::json(status, std::move(body));
}

// Serializes a response into the exact bytes sent on the wire:
//
//   HTTP/1.1 <status> <reason>\r\n
//   <each header in order>\r\n
//   Content-Length: <n>\r\n
//   Connection: keep-alive | close\r\n
//   \r\n
//   <body>
//
// Content-Length uses body.size(), never strlen, so bodies containing '\0'
// are preserved byte for byte.
std::string serialize(const Response& response, bool keep_alive) {
    const std::string_view reason = reason_phrase(response.status);
    const std::string status_str = std::to_string(response.status);
    const std::string content_length_str = std::to_string(response.body.size());
    const std::string_view conn_line =
        keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";

    // Size of all user headers: "Name: Value\r\n" -> name + 2 + value + 2.
    std::size_t header_bytes = 0;
    for (const auto& h : response.headers) {
        header_bytes += h.name.size() + 2 + h.value.size() + 2;
    }

    // Exact final length, so the string allocates only once:
    //   "HTTP/1.1 " (9) + status + " " (1) + reason + "\r\n" (2)
    //   + headers + "Content-Length: " (16) + length digits + "\r\n" (2)
    //   + connection line (includes its own "\r\n") + blank line "\r\n" (2)
    //   + body
    const std::size_t total_size = 9 + status_str.size() + 1 + reason.size() + 2 +
                                   header_bytes + 16 + content_length_str.size() + 2 +
                                   conn_line.size() + 2 + response.body.size();

    std::string out;
    out.reserve(total_size);

    // Status line.
    out.append("HTTP/1.1 ");
    out.append(status_str);
    out.push_back(' ');
    out.append(reason);
    out.append("\r\n");

    // Headers, in the order they were added.
    for (const auto& h : response.headers) {
        out.append(h.name);
        out.append(": ");
        out.append(h.value);
        out.append("\r\n");
    }

    // Framing headers.
    out.append("Content-Length: ");
    out.append(content_length_str);
    out.append("\r\n");
    out.append(conn_line);

    // Blank line ends the headers, then the body follows.
    out.append("\r\n");
    out.append(response.body.data(), response.body.size());

    return out;
}

}  // namespace forge::http