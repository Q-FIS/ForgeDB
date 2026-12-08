// Implementation of forge::Client and forge::url_encode (component CLI; issue CLI-1).

// Include the public CLI-1 contract header declaring Client, HttpReply, and url_encode.
#include "forge/client.hpp"

// Standard algorithm utilities (e.g., std::transform for lowercasing header names).
#include <algorithm>
// Character classification/conversion functions (std::tolower).
#include <cctype>
// Standard exception types (std::runtime_error, std::exception).
#include <stdexcept>
// std::string and std::stoll/std::stoi/std::stoull conversions.
#include <string>
// Non-owning string slices used in request parameters and helpers.
#include <string_view>

namespace forge {
namespace {

// Converts every ASCII character in `text` to lowercase for case-insensitive HTTP header checks.
std::string lowercase(std::string text) {
    // Transform each byte in place using unsigned char cast to avoid UB on negative chars.
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    // Return the lowercased copy.
    return text;
}

// Removes leading and trailing ASCII whitespace (" \t\r\n") from a header name or value.
std::string trim(std::string text) {
    // Find the index of the first non-whitespace character.
    const auto first = text.find_first_not_of(" \t\r\n");

    // If the entire string is whitespace, return an empty string.
    if (first == std::string::npos) {
        return "";
    }

    // Find the index of the last non-whitespace character.
    const auto last = text.find_last_not_of(" \t\r\n");
    // Slice and return the trimmed substring.
    return text.substr(first, last - first + 1);
}

// Holds one parsed HTTP reply together with whether the server asked to close the connection.
struct ParsedResponse {
    HttpReply reply;                 // Parsed HTTP status code and response body.
    bool connection_closed = false;  // True if response headers contained "Connection: close".
};

// Reads one complete HTTP/1.x response (status line, headers, and Content-Length body) from `socket`.
ParsedResponse read_response(const Socket& socket) {
    // Accumulate raw bytes read from the TCP stream until headers and body are complete.
    std::string buffer;
    // Reusable stack buffer for each recv_some() system call wrapper.
    char temp[4096];

    // Step 1: Read until the blank line ("\r\n\r\n") that terminates HTTP headers.
    std::size_t header_end = std::string::npos;

    while ((header_end = buffer.find("\r\n\r\n")) == std::string::npos) {
        // Read the next chunk of bytes available on the socket.
        const std::size_t n = recv_some(socket, temp);

        // Zero bytes means the server closed the TCP connection before finishing headers.
        if (n == 0) {
            throw std::runtime_error("Server closed connection before sending HTTP headers");
        }

        // Append the newly received bytes to our accumulator buffer.
        buffer.append(temp, n);

        // Guard against unbounded memory growth on malformed/unterminated headers (1 MiB cap).
        if (buffer.size() > 1024 * 1024) {
            throw std::runtime_error("HTTP headers are too large");
        }
    }

    // Extract the header section (before "\r\n\r\n") and any body prefix that arrived with it.
    const std::string headers = buffer.substr(0, header_end);
    std::string body = buffer.substr(header_end + 4);

    // Step 2: Parse the HTTP status line (e.g., "HTTP/1.1 200 OK").
    const auto line_end = headers.find("\r\n");
    // Isolate just the first line from the header block.
    const std::string status_line =
        headers.substr(0, line_end == std::string::npos
                              ? headers.size()
                              : line_end);

    // Locate the space separating the HTTP version ("HTTP/1.1") from the status code.
    const auto first_space = status_line.find(' ');

    // Reject malformed status lines with no space.
    if (first_space == std::string::npos) {
        throw std::runtime_error("Invalid HTTP status line");
    }

    // Locate the optional space separating the status code from the reason phrase.
    const auto second_space = status_line.find(' ', first_space + 1);

    // Extract the numeric status token between the two spaces (or to end of line).
    const std::string status_text =
        status_line.substr(first_space + 1,
                           second_space == std::string::npos
                               ? std::string::npos
                               : second_space - first_space - 1);

    // Convert the status code token strictly to an int.
    int status = 0;

    try {
        // Track how many characters std::stoi consumed so trailing garbage is rejected.
        std::size_t used = 0;
        status = std::stoi(status_text, &used);

        // Ensure the entire status token was numeric (e.g., reject "200abc").
        if (used != status_text.size()) {
            throw std::runtime_error("Invalid HTTP status code");
        }
    } catch (const std::exception&) {
        throw std::runtime_error("Invalid HTTP status code");
    }

    // Step 3: Parse Content-Length and Connection headers line by line.
    // Sentinel value meaning Content-Length has not been seen yet.
    std::size_t content_length = std::string::npos;
    // Assume HTTP/1.1 keep-alive unless "Connection: close" is explicitly present.
    bool connection_closed = false;

    // Start scanning immediately after the status line's "\r\n".
    std::size_t position =
        line_end == std::string::npos ? headers.size() : line_end + 2;

    while (position < headers.size()) {
        // Find the end of the current header line.
        const auto end = headers.find("\r\n", position);

        // Extract one header line without its trailing CRLF.
        const std::string line =
            headers.substr(position,
                           end == std::string::npos
                               ? std::string::npos
                               : end - position);

        // Split "Name: Value" on the first colon.
        const auto colon = line.find(':');

        if (colon != std::string::npos) {
            // Normalize header name to lowercase and trim surrounding whitespace.
            const std::string name = lowercase(trim(line.substr(0, colon)));
            // Trim whitespace around the header value.
            const std::string value = trim(line.substr(colon + 1));

            // Parse Content-Length strictly and cap at 64 MiB for safety.
            if (name == "content-length") {
                try {
                    std::size_t used = 0;
                    const auto length = std::stoull(value, &used);

                    // Reject non-numeric Content-Length values or excessively large responses.
                    if (used != value.size() ||
                        length > 64ULL * 1024 * 1024) {
                        throw std::runtime_error("Invalid Content-Length");
                    }

                    content_length = static_cast<std::size_t>(length);
                } catch (const std::exception&) {
                    throw std::runtime_error("Invalid Content-Length");
                }
            }

            // Detect if the server intends to close the TCP connection after this response.
            if (name == "connection" &&
                lowercase(value) == "close") {
                connection_closed = true;
            }
        }

        // Stop if we just processed the final header line.
        if (end == std::string::npos) {
            break;
        }

        // Advance past "\r\n" to the start of the next header line.
        position = end + 2;
    }

    // ForgeDB's HTTP contract always uses Content-Length framing (no Transfer-Encoding).
    if (content_length == std::string::npos) {
        throw std::runtime_error("HTTP response has no Content-Length");
    }

    // Step 4: Read any remaining body bytes until `body` reaches `content_length`.
    while (body.size() < content_length) {
        // Receive the next chunk from the socket.
        const std::size_t n = recv_some(socket, temp);

        // EOF before receiving all Content-Length bytes means the response was truncated.
        if (n == 0) {
            throw std::runtime_error("Server closed connection before sending the complete body");
        }

        // Append received body bytes.
        body.append(temp, n);
    }

    // Trim any extra bytes beyond content_length if more arrived in the buffer.
    body.resize(content_length);

    // Return the complete HttpReply and keep-alive status.
    return {{status, std::move(body)}, connection_closed};
}

}  // namespace

// Store host and port without connecting yet; the first request opens the socket.
Client::Client(std::string host, std::uint16_t port)
    : host_(std::move(host)),
      port_(port) {
}

// Sends one HTTP/1.1 request and returns the response, reconnecting once on a stale keep-alive socket.
HttpReply Client::request(std::string_view method,
                          std::string_view path,
                          std::string_view body) {
    // Remember if we already had an open socket; only an existing socket gets a single reconnect retry.
    const bool had_connection = socket_.valid();
    // Try up to 2 times when reusing an existing connection, or once on a brand-new connection.
    const int max_attempts = had_connection ? 2 : 1;

    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        try {
            // Lazily connect when no active socket is open.
            if (!socket_.valid()) {
                socket_ = connect_tcp(host_, port_);
            }

            // Build the HTTP/1.1 request message in a single string before sending.
            std::string request_data;

            // Request line: "<METHOD> <PATH> HTTP/1.1\r\n".
            request_data += method;
            request_data += " ";
            request_data += path;
            request_data += " HTTP/1.1\r\n";

            // Required HTTP/1.1 Host header.
            request_data += "Host: ";
            request_data += host_;
            request_data += ":";
            request_data += std::to_string(port_);
            request_data += "\r\n";

            // Request persistent connection reuse across calls on this Client.
            request_data += "Connection: keep-alive\r\n";

            // Always specify exact payload byte length.
            request_data += "Content-Length: ";
            request_data += std::to_string(body.size());
            request_data += "\r\n";

            // Include JSON Content-Type whenever a non-empty request body is present.
            if (!body.empty()) {
                request_data += "Content-Type: application/json\r\n";
            }

            // Blank line ends headers, followed immediately by the raw body bytes.
            request_data += "\r\n";
            request_data += body;

            // Transmit the complete request over TCP.
            send_all(socket_, request_data);

            // Read and parse the full HTTP response.
            ParsedResponse response = read_response(socket_);

            // Close and discard our socket if the server asked to close the connection.
            if (response.connection_closed) {
                socket_ = Socket{};
            }

            // Return the HTTP status code and response body to the caller.
            return response.reply;

        } catch (...) {
            // Reset the failed or half-closed socket so a retry opens a clean TCP connection.
            socket_ = Socket{};

            // Re-throw if we have no retries left (fresh connection failed, or retry also failed).
            if (attempt + 1 >= max_attempts) {
                throw;
            }
        }
    }

    // Unreachable fallback to satisfy control-flow checks.
    throw std::runtime_error("HTTP request failed");
}

// Percent-encodes `text` for a URL path segment using uppercase hex (%XX).
std::string url_encode(std::string_view text) {
    // Uppercase hexadecimal digits required by include/forge/client.hpp.
    static constexpr char hex[] = "0123456789ABCDEF";

    // Output buffer for the encoded string.
    std::string result;
    // Reserve at least the input length to avoid small reallocations.
    result.reserve(text.size());

    // Inspect each raw byte (cast to unsigned char so high-bit UTF-8 bytes work properly).
    for (unsigned char c : text) {
        // Keep unreserved characters and ':' unencoded per include/forge/client.hpp.
        const bool allowed =
            (c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '.' || c == '_' ||
            c == '~' || c == ':';

        if (allowed) {
            // Copy safe ASCII byte directly.
            result += static_cast<char>(c);
        } else {
            // Encode every other byte (including '/', '?', '#', '%', space, UTF-8 bytes) as %XX.
            result += '%';
            result += hex[c >> 4];
            result += hex[c & 0x0F];
        }
    }

    // Return the percent-encoded path string.
    return result;
}

}  // namespace forge
