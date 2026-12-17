// HTTP-3: the router. Picks which handler gets a request.
//
// How it works:
//   1. add() splits each route pattern into segments and stores the route.
//   2. handle() splits the request path the same way and tries the routes in
//      the order they were added.
//   3. A route matches when it has the same number of segments and each one is
//      either equal, or a "{name}" parameter matching a NON-empty segment.
//   4. Parameters are percent-decoded only AFTER a route has fully matched, so
//      an encoded "%2F" can never change which route is chosen.
#include "forge/http.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace forge::http {

namespace {

// Splits a path at '/' into segments. Empty segments are kept on purpose:
//   "/a/b" -> ["", "a", "b"]
//   "/a/"  -> ["", "a", ""]   (so "/a/" does not match "/a")
std::vector<std::string> split_path(std::string_view path) {
    std::vector<std::string> segments;
    std::size_t start = 0;

    while (true) {
        std::size_t pos = path.find('/', start);

        // No more slashes: the rest of the path is the last segment.
        if (pos == std::string_view::npos) {
            segments.emplace_back(path.substr(start));
            break;
        }

        segments.emplace_back(path.substr(start, pos - start));
        start = pos + 1;  // continue just after the slash
    }

    return segments;
}

// Converts one hex character to its value: '7' -> 7, 'a'/'A' -> 10.
// Returns -1 if the character is not a hex digit.
int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Decodes percent-escapes: "%3A" -> ":". A '%' must be followed by exactly
// two hex digits. Returns std::nullopt if the input is malformed.
// A literal '+' stays '+' (turning '+' into a space only applies to queries).
std::optional<std::string> percent_decode(std::string_view input) {
    std::string out;
    out.reserve(input.size());  // the output is never longer than the input

    for (std::size_t i = 0; i < input.size(); ++i) {
        // Ordinary character: copy as is.
        if (input[i] != '%') {
            out.push_back(input[i]);
            continue;
        }

        // Need two more characters after '%' (indexes i+1 and i+2).
        if (i + 2 >= input.size()) {
            return std::nullopt;
        }

        int hi = hex_value(input[i + 1]);
        int lo = hex_value(input[i + 2]);
        if (hi < 0 || lo < 0) {
            return std::nullopt;
        }

        // Combine the two digits into one byte: high * 16 + low.
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;  // skip the two hex digits (the loop's ++i skips the '%')
    }

    return out;
}

// True for a parameter segment such as "{id}": braces around a non-empty name.
bool is_param_segment(std::string_view seg) {
    return seg.size() >= 3 && seg.front() == '{' && seg.back() == '}';
}

}  // namespace

// Registers a route. The pattern is split once here, not on every request.
// Routes are kept in the order added, because the first match wins.
// Note: duplicate parameter names in one pattern (e.g. "/a/{id}/b/{id}") are
// not rejected; the first value is kept.
void Router::add(std::string method, std::string pattern, RouteHandler handler) {
    routes_.push_back(Route{
        .method = std::move(method),
        .segments = split_path(pattern),
        .handler = std::move(handler),
    });
}

Response Router::handle(const Request& request) const {
    // path() has no query string, so "?x=1" never takes part in matching.
    const std::vector<std::string> req_segments = split_path(request.path());

    // Methods of routes whose path matched but whose method did not.
    // Used to build the Allow header if we end up answering 405.
    std::vector<std::string> allowed_methods;

    for (const auto& route : routes_) {
        // Different segment count: this route cannot match.
        if (route.segments.size() != req_segments.size()) {
            continue;
        }

        bool path_matches = true;

        // (name, still-encoded value) pairs captured while matching.
        std::vector<std::pair<std::string, std::string>> raw_params;

        // Compare pattern and request one segment at a time.
        for (std::size_t i = 0; i < route.segments.size(); ++i) {
            const std::string& route_seg = route.segments[i];
            const std::string& req_seg = req_segments[i];

            if (is_param_segment(route_seg)) {
                // A parameter must match a non-empty segment.
                if (req_seg.empty()) {
                    path_matches = false;
                    break;
                }
                // Strip the braces: "{id}" -> "id". Keep the value raw.
                std::string param_name = route_seg.substr(1, route_seg.size() - 2);
                raw_params.emplace_back(std::move(param_name), req_seg);
            } else if (route_seg != req_seg) {
                // A literal segment must be exactly equal.
                path_matches = false;
                break;
            }
        }

        if (!path_matches) {
            continue;
        }

        // The path fits but the method differs. Remember this route's method
        // as one that IS allowed here (once only), then keep looking: a later
        // route may have the right method.
        if (route.method != request.method) {
            if (std::find(allowed_methods.begin(), allowed_methods.end(), route.method) ==
                allowed_methods.end()) {
                allowed_methods.push_back(route.method);
            }
            continue;
        }

        // Path and method both match: decode the parameters now.
        Params params;
        for (const auto& [name, raw_val] : raw_params) {
            auto decoded = percent_decode(raw_val);
            if (!decoded.has_value()) {
                return Response::error(400, "Invalid percent-encoding in path parameter");
            }
            params.emplace(name, std::move(*decoded));
        }

        // Exceptions from the handler are deliberately not caught here.
        return route.handler(request, params);
    }

    // No route handled it. If some route had the right path but another
    // method, answer 405 and list the methods that would work: "GET, DELETE".
    if (!allowed_methods.empty()) {
        std::string allow_header;
        for (std::size_t i = 0; i < allowed_methods.size(); ++i) {
            if (i > 0) {
                allow_header += ", ";
            }
            allow_header += allowed_methods[i];
        }

        Response res = Response::error(405, "Method Not Allowed");
        res.headers.push_back(Header{"Allow", std::move(allow_header)});
        return res;
    }

    // Nothing matched the path at all.
    return Response::error(404, "Not found");
}

}  // namespace forge::http