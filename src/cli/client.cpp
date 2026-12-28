// Implementation of the ForgeDB HTTP/1.1 client declared in include/forge/client.hpp.
//
// How this file works at a high level:
// 1. Client opens a TCP connection using connect_tcp() when the first request is made.
// 2. It keeps that socket open across requests ("HTTP keep-alive") so we do not
//    pay the cost of a new TCP handshake for every request.
// 3. Each HTTP/1.1 request is built as plain text headers followed by optional JSON body bytes.
// 4. Each response is read in two phases: first until the "\r\n\r\n" end-of-headers marker,
//    then the exact number of body bytes specified by Content-Length.
//    We must NOT wait for EOF (recv returning 0) to detect the end of the body,
//    because on a keep-alive connection the server intentionally keeps the socket open!
// 5. If the server had closed an idle kept-alive connection before replying,
//    Client::request reconnects once and retries the request once.

#include "forge/client.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "forge/socket.hpp"

namespace forge {
namespace {

// Size of the temporary stack buffer passed to recv_some() on each read call.
constexpr std::size_t kReadBufferBytes = 8192;

// Safety cap on HTTP response header size (64 KiB) so a broken server cannot
// make the client allocate unbounded memory while searching for "\r\n\r\n".
constexpr std::size_t kMaxHeaderBytes = 64 * 1024;

// Safety cap on HTTP response body size (64 MiB) to guard against absurd Content-Length values.
constexpr std::size_t kMaxBodyBytes = 64 * 1024 * 1024;

// Holds the important values extracted from the response status line and headers.
struct ResponseHeaders {
    int status = 0;                 // HTTP status code (for example: 200, 201, 404, 409).
    std::size_t content_length = 0; // Exact number of bytes in the response body.
    bool close_connection = false;  // True if the server asked to close the connection after this reply.
};

// Returns true if `byte` can appear directly in a URL path segment without percent-encoding.
// Parameter `byte` is unsigned char so bytes >= 128 (such as UTF-8 text) are never negative.
bool is_safe_url_byte(unsigned char byte) {
    if (byte >= 'A' && byte <= 'Z') {
        return true;
    }
    if (byte >= 'a' && byte <= 'z') {
        return true;
    }
    if (byte >= '0' && byte <= '9') {
        return true;
    }
    if (byte == '-' || byte == '.' || byte == '_' || byte == '~' || byte == ':') {
        return true;
    }
    return false;
}

// Converts a single ASCII character to lowercase without depending on system locale.
char to_lower_ascii(char ch) {
    if (ch >= 'A' && ch <= 'Z') {
        return static_cast<char>(ch - 'A' + 'a');
    }
    return ch;
}

// Compares two strings for equality while ignoring uppercase vs lowercase differences.
// HTTP header names (like "Content-Length" vs "content-length") are case-insensitive.
bool equals_ignore_case(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (to_lower_ascii(left[i]) != to_lower_ascii(right[i])) {
            return false;
        }
    }
    return true;
}

// Removes leading and trailing spaces (' ') and horizontal tabs ('\t') from `text`.
// Note: std::string_view is a lightweight non-owning pointer+length view into existing text,
// so remove_prefix / remove_suffix adjust the view bounds without copying any characters.
std::string_view trim_spaces(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1);
    }
    return text;
}

// Checks whether a comma-separated Connection header value contains `target_token` (e.g. "close").
bool connection_header_has(std::string_view header_value, std::string_view target_token) {
    std::size_t start = 0;
    while (start < header_value.size()) {
        // Find the next comma separating Connection tokens.
        std::size_t comma = header_value.find(',', start);
        std::string_view token;
        if (comma == std::string_view::npos) {
            token = header_value.substr(start);
        } else {
            token = header_value.substr(start, comma - start);
        }

        // Trim spaces around the token and compare case-insensitively.
        if (equals_ignore_case(trim_spaces(token), target_token)) {
            return true;
        }

        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return false;
}

// Parses an HTTP status line such as "HTTP/1.1 200 OK" and returns the 3-digit status code.
// Also sets `is_http_10` to true if the server replied with HTTP/1.0 instead of HTTP/1.1.
int parse_status_line(std::string_view status_line, bool& is_http_10) {
    // A valid status line must start with "HTTP/1.0 " or "HTTP/1.1 " followed by 3 digits.
    if (status_line.size() < 12) {
        throw std::runtime_error("Malformed HTTP status line: too short");
    }
    if (!status_line.starts_with("HTTP/1.")) {
        throw std::runtime_error("Malformed HTTP status line: expected HTTP/1.x");
    }
    if (status_line[7] != '0' && status_line[7] != '1') {
        throw std::runtime_error("Unsupported HTTP version in status line");
    }
    if (status_line[8] != ' ') {
        throw std::runtime_error("Malformed HTTP status line: expected space after version");
    }

    // Record whether the server used HTTP/1.0 (which closes connections by default).
    is_http_10 = (status_line[7] == '0');

    // Characters at indices 9, 10, 11 must be the 3 digits of the HTTP status code.
    int status_code = 0;
    for (std::size_t i = 9; i < 12; ++i) {
        char ch = status_line[i];
        if (ch < '0' || ch > '9') {
            throw std::runtime_error("Malformed HTTP status code");
        }
        status_code = status_code * 10 + (ch - '0');
    }

    // After the 3 digits, the line must either end or have a space before the reason phrase.
    if (status_line.size() > 12 && status_line[12] != ' ') {
        throw std::runtime_error("Malformed HTTP status line after status code");
    }
    if (status_code < 100 || status_code > 599) {
        throw std::runtime_error("HTTP status code out of range");
    }

    return status_code;
}

// Parses a non-negative Content-Length string (digits only) into a std::size_t.
std::size_t parse_content_length_value(std::string_view value) {
    if (value.empty()) {
        throw std::runtime_error("Empty Content-Length header");
    }

    std::size_t result = 0;
    const std::size_t max_val = std::numeric_limits<std::size_t>::max();

    for (char ch : value) {
        if (ch < '0' || ch > '9') {
            throw std::runtime_error("Malformed Content-Length header");
        }
        std::size_t digit = static_cast<std::size_t>(ch - '0');

        // Check for integer overflow before multiplying by 10 and adding `digit`.
        if (result > (max_val - digit) / 10) {
            throw std::runtime_error("Content-Length value overflows size_t");
        }
        result = result * 10 + digit;
    }

    if (result > kMaxBodyBytes) {
        throw std::runtime_error("HTTP response body exceeds maximum allowed size");
    }
    return result;
}

// Parses the raw header block (everything before "\r\n\r\n") into a ResponseHeaders struct.
ResponseHeaders parse_response_headers(std::string_view header_block) {
    // The first line up to "\r\n" is always the HTTP status line.
    std::size_t first_line_end = header_block.find("\r\n");
    std::string_view status_line;
    if (first_line_end == std::string_view::npos) {
        status_line = header_block;
    } else {
        status_line = header_block.substr(0, first_line_end);
    }

    ResponseHeaders result;
    bool is_http_10 = false;
    result.status = parse_status_line(status_line, is_http_10);

    // Track whether Content-Length was found and whether Connection specified keep-alive/close.
    bool has_content_length = false;
    std::size_t parsed_length = 0;
    bool saw_close = false;
    bool saw_keep_alive = false;

    // Walk through each remaining header line separated by "\r\n".
    if (first_line_end != std::string_view::npos) {
        std::size_t pos = first_line_end + 2;
        while (pos <= header_block.size()) {
            std::size_t next_line_end = header_block.find("\r\n", pos);
            std::string_view line;
            if (next_line_end == std::string_view::npos) {
                line = header_block.substr(pos);
            } else {
                line = header_block.substr(pos, next_line_end - pos);
            }

            if (!line.empty()) {
                // Every HTTP header has the form "Name: Value".
                std::size_t colon = line.find(':');
                if (colon == std::string_view::npos || colon == 0) {
                    throw std::runtime_error("Malformed HTTP header line");
                }

                std::string_view name = line.substr(0, colon);
                std::string_view value = trim_spaces(line.substr(colon + 1));

                if (equals_ignore_case(name, "content-length")) {
                    std::size_t len = parse_content_length_value(value);
                    // Reject duplicate Content-Length headers if they disagree.
                    if (has_content_length && parsed_length != len) {
                        throw std::runtime_error("Conflicting Content-Length headers");
                    }
                    has_content_length = true;
                    parsed_length = len;
                } else if (equals_ignore_case(name, "transfer-encoding")) {
                    // ForgeDB uses Content-Length, not chunked transfer encoding.
                    throw std::runtime_error("Unsupported Transfer-Encoding in response");
                } else if (equals_ignore_case(name, "connection")) {
                    if (connection_header_has(value, "close")) {
                        saw_close = true;
                    }
                    if (connection_header_has(value, "keep-alive")) {
                        saw_keep_alive = true;
                    }
                }
            }

            if (next_line_end == std::string_view::npos) {
                break;
            }
            pos = next_line_end + 2;
        }
    }

    // Close the local socket after reading if the server sent "Connection: close",
    // or if the server replied using HTTP/1.0 without asking for keep-alive.
    result.close_connection = saw_close || (is_http_10 && !saw_keep_alive);

    if (has_content_length) {
        result.content_length = parsed_length;
    } else if (result.status == 204 || result.status == 304 ||
               (result.status >= 100 && result.status < 200)) {
        // HTTP responses 1xx, 204 (No Content), and 304 (Not Modified) have no body.
        result.content_length = 0;
    } else {
        // On a keep-alive connection, we must know the exact body length via Content-Length
        // because the server will not close the socket at the end of the body.
        throw std::runtime_error("HTTP response missing Content-Length header");
    }

    return result;
}

// Builds the raw HTTP/1.1 request bytes to send over TCP.
std::string build_http_request(std::string_view method,
                               std::string_view path,
                               std::string_view host,
                               std::uint16_t port,
                               std::string_view body) {
    std::string request;

    // 1. Request line: "<METHOD> <PATH> HTTP/1.1\r\n"
    request += method;
    request += ' ';
    request += path;
    request += " HTTP/1.1\r\n";

    // 2. Host header: required in every HTTP/1.1 request.
    request += "Host: ";
    request += host;
    request += ':';
    request += std::to_string(port);
    request += "\r\n";

    // 3. Content-Type header: sent when attaching a JSON request body.
    if (!body.empty()) {
        request += "Content-Type: application/json\r\n";
    }

    // 4. Content-Length header: exact byte length of the request body.
    request += "Content-Length: ";
    request += std::to_string(body.size());
    request += "\r\n";

    // 5. Connection header: ask the server to keep the TCP connection open for reuse.
    request += "Connection: keep-alive\r\n";

    // 6. Blank line ("\r\n") marks the end of headers, followed by the body bytes.
    request += "\r\n";
    request += body;

    return request;
}

// Returns true if a socket system_error indicates the peer closed the TCP connection.
bool is_peer_closed_error(const std::system_error& err) {
    std::error_code code = err.code();
    return code == std::errc::connection_reset ||
           code == std::errc::broken_pipe ||
           code == std::errc::connection_aborted;
}

// Reads from `sock` into `buffer` until the "\r\n\r\n" end-of-headers marker is found.
// Returns the index where "\r\n\r\n" starts.
// If the peer closed a reused connection before sending ANY bytes, sets `should_retry` to true
// and returns std::string::npos so the caller can reconnect once.
std::size_t read_until_headers_end(const Socket& sock,
                                   std::string& buffer,
                                   bool can_retry_idle_close,
                                   bool& should_retry) {
    should_retry = false;
    std::array<char, kReadBufferBytes> temp_chunk{};

    while (true) {
        // Check whether the buffer already contains the blank line ending the headers.
        std::size_t header_end = buffer.find("\r\n\r\n");
        if (header_end != std::string::npos) {
            return header_end;
        }

        // Read the next chunk of bytes from the TCP socket.
        std::size_t bytes_read = 0;
        try {
            // std::span<char>(temp_chunk) creates a safe pointer+size view over our array.
            bytes_read = recv_some(sock, temp_chunk);
        } catch (const std::system_error& err) {
            // If we reused an old connection and got a reset before any response byte arrived,
            // signal that a single reconnect-and-retry is safe.
            if (can_retry_idle_close && buffer.empty() && is_peer_closed_error(err)) {
                should_retry = true;
                return std::string::npos;
            }
            throw;
        }

        // recv_some returning 0 means the server closed the TCP connection (EOF).
        if (bytes_read == 0) {
            if (can_retry_idle_close && buffer.empty()) {
                // Server closed the idle kept-alive connection before replying; retry once.
                should_retry = true;
                return std::string::npos;
            }
            throw std::runtime_error("Server closed connection before sending full HTTP headers");
        }

        // Append only the `bytes_read` valid bytes received into our growing buffer.
        buffer.append(temp_chunk.data(), bytes_read);

        // Protect against malformed responses with infinitely long headers.
        if (buffer.size() > kMaxHeaderBytes && buffer.find("\r\n\r\n") == std::string::npos) {
            throw std::runtime_error("HTTP response headers exceeded maximum allowed size");
        }
    }
}

// Reads any remaining body bytes until `body.size()` reaches `content_length`.
// Note: `body` may already contain the start of the body if it arrived in the same
// TCP packet as the headers.
void read_remaining_body(const Socket& sock, std::string& body, std::size_t content_length) {
    if (body.size() >= content_length) {
        // Trim any extra bytes beyond Content-Length if any arrived.
        body.resize(content_length);
        return;
    }

    // Reserve memory up front so appending chunks avoids repeated reallocations.
    body.reserve(content_length);
    std::array<char, kReadBufferBytes> temp_chunk{};

    while (body.size() < content_length) {
        // Only ask for at most the number of bytes still missing.
        std::size_t remaining = content_length - body.size();
        std::size_t to_read = std::min(temp_chunk.size(), remaining);

        // Pass a span covering just `to_read` bytes of `temp_chunk`.
        std::size_t bytes_read = recv_some(sock, std::span<char>(temp_chunk.data(), to_read));
        if (bytes_read == 0) {
            throw std::runtime_error("Server closed connection in the middle of the response body");
        }

        body.append(temp_chunk.data(), bytes_read);
    }
}

}  // namespace

// Constructor: saves host and port, leaving `socket_` empty (disconnected).
// std::move transfers ownership of `host`'s internal string buffer into `host_` without copying.
Client::Client(std::string host, std::uint16_t port)
    : host_(std::move(host)), port_(port) {}

// Sends one HTTP/1.1 request and returns the complete response.
//
// Keep-alive and retry behaviour (with limitations):
// - If `socket_` is already valid, we reuse it across requests.
// - If `send_all()` fails, we close `socket_` and do NOT retry. Because `send_all()` returns
//   void, we cannot know whether 0 bytes or partial bytes were already sent to the server.
// - If `send_all()` succeeds on a reused connection and the server closes the connection
//   before sending any response bytes (EOF or ECONNRESET with an empty buffer), we close
//   `socket_`, open a fresh TCP connection once, and retry the request at most once.
//   (Limitation: in HTTP/1.1, a server crashing after reading a request but before sending
//   its first response byte looks identical to an idle keep-alive close.)
// - If any response bytes were already received before a disconnect, we never retry.
HttpReply Client::request(std::string_view method, std::string_view path, std::string_view body) {
    // Build the full HTTP/1.1 request text once before sending.
    std::string raw_request = build_http_request(method, path, host_, port_, body);

    // Track whether we have already used our one allowed retry.
    bool has_retried = false;

    while (true) {
        // Remember whether we are reusing a previously opened keep-alive socket.
        bool reused_connection = socket_.valid();

        // Open a new TCP connection if we do not currently have one.
        if (!reused_connection) {
            socket_ = connect_tcp(host_, port_);
        }

        // Send all request bytes. If sending fails, discard the broken socket and rethrow
        // without retrying (to avoid duplicating a potentially partial transmission).
        try {
            send_all(socket_, raw_request);
        } catch (...) {
            socket_ = Socket{};
            throw;
        }

        // Read and parse the HTTP response.
        try {
            std::string raw_buffer;
            bool can_retry = reused_connection && !has_retried;
            bool should_retry = false;

            // Phase 1: Read until we have the complete headers ending with "\r\n\r\n".
            std::size_t header_end =
                read_until_headers_end(socket_, raw_buffer, can_retry, should_retry);

            if (should_retry) {
                // Close the stale socket, mark that we used our single retry, and loop once.
                socket_ = Socket{};
                has_retried = true;
                continue;
            }

            // Phase 2: Parse status code and Content-Length from the header section.
            std::string_view header_block(raw_buffer.data(), header_end);
            ResponseHeaders headers = parse_response_headers(header_block);

            // Phase 3: Any bytes after "\r\n\r\n" already belong to the response body.
            std::string response_body = raw_buffer.substr(header_end + 4);
            read_remaining_body(socket_, response_body, headers.content_length);

            // If the server requested Connection: close, close our socket now so the next
            // call to request() opens a fresh connection cleanly.
            if (headers.close_connection) {
                socket_ = Socket{};
            }

            // Construct the reply; std::move transfers `response_body`'s buffer without copying.
            HttpReply reply;
            reply.status = headers.status;
            reply.body = std::move(response_body);
            return reply;
        } catch (...) {
            // On any read or parse failure, close the socket so it is not reused in a bad state.
            socket_ = Socket{};
            throw;
        }
    }
}

// Percent-encodes `text` byte by byte for safe placement in a URL path segment.
// Unreserved bytes (A-Z, a-z, 0-9, '-', '.', '_', '~') and ':' stay unchanged;
// every other byte (such as '/' or ' ') becomes "%XX" with uppercase hex digits.
std::string url_encode(std::string_view text) {
    const char hex_digits[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(text.size());

    for (char ch : text) {
        // Convert to unsigned char so bit-shifts work cleanly on bytes >= 128.
        unsigned char byte = static_cast<unsigned char>(ch);
        if (is_safe_url_byte(byte)) {
            encoded.push_back(static_cast<char>(byte));
        } else {
            encoded.push_back('%');
            // Upper 4 bits of the byte give the first hex character.
            encoded.push_back(hex_digits[(byte >> 4) & 0x0F]);
            // Lower 4 bits of the byte give the second hex character.
            encoded.push_back(hex_digits[byte & 0x0F]);
        }
    }

    return encoded;
}

}  // namespace forge
