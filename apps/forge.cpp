// forge: the command-line client for ForgeDB.
//
// How this program works:
// 1. Reads optional global flags (--host and --port) before the command name.
// 2. Identifies the subcommand (health, put, get, search, or load) and validates its flags.
// 3. Builds and sends the HTTP request(s) through forge::Client.
// 4. Prints the server's response (or JSON summary for `load`) on stdout.
// 5. Exits with:
//    - 0 on success (2xx HTTP status, or `load` with 0 failed lines)
//    - 1 on HTTP error, connection failure, file read error, or failed `load` lines
//    - 2 when the command-line syntax or argument values are invalid

#include "forge/client.hpp"

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

// Holds the prepared HTTP request produced by parsing a CLI command.
struct CliRequest {
    std::string method; // HTTP method, such as "GET" or "POST".
    std::string path;   // URL path, such as "/health" or "/v1/chunks/a%2F2".
    std::string body;   // JSON request body (empty string for GET requests).
};

// Prints valid command-line syntax to `out` (stdout for --help, stderr for errors).
void print_usage(std::ostream& out) {
    out << "Usage:\n"
        << "  forge [--host HOST] [--port PORT] health\n"
        << "  forge [--host HOST] [--port PORT] put --id ID --doc DOC --text TEXT --vector V1,V2,... [--meta K=V]...\n"
        << "  forge [--host HOST] [--port PORT] get ID\n"
        << "  forge [--host HOST] [--port PORT] search [--vector V1,V2,...] [--text TEXT] [--mode MODE] [--k N]\n"
        << "  forge [--host HOST] [--port PORT] load FILE.jsonl\n";
}

// Prints an error message and usage help to stderr, then returns exit code 2.
int report_bad_cli(std::string_view message) {
    std::cerr << "forge: " << message << '\n';
    print_usage(std::cerr);
    return 2;
}

// Reads the value that follows a flag (for example, the "8080" after "--port").
// Parameter `index` is passed by reference so this function can advance past the value.
bool read_flag_value(int argc,
                     char* argv[],
                     int& index,
                     std::string_view flag_name,
                     std::string_view& out_value) {
    if (index + 1 >= argc) {
        std::cerr << "forge: missing value after " << flag_name << '\n';
        print_usage(std::cerr);
        return false;
    }
    // Move `index` forward to the value argument and return it as a string_view.
    index = index + 1;
    out_value = argv[index];
    return true;
}

// Parses a non-negative integer made only of ASCII digits and checks [min_val, max_val].
// Rejects empty strings, signs, spaces, or trailing characters (such as "80abc").
bool parse_int_in_range(std::string_view text, int min_val, int max_val, int& out_value) {
    if (text.empty()) {
        return false;
    }

    int value = 0;
    const int int_max = std::numeric_limits<int>::max();

    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        int digit = ch - '0';
        // Guard against overflowing `int` before multiplying by 10.
        if (value > (int_max - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }

    if (value < min_val || value > max_val) {
        return false;
    }

    out_value = value;
    return true;
}

// Returns true if `token` starts with a hexadecimal prefix like "0x" or "-0x".
bool has_hex_prefix(std::string_view token) {
    if (token.size() >= 2 && token[0] == '0' && (token[1] == 'x' || token[1] == 'X')) {
        return true;
    }
    if (token.size() >= 3 && (token[0] == '+' || token[0] == '-') &&
        token[1] == '0' && (token[2] == 'x' || token[2] == 'X')) {
        return true;
    }
    return false;
}

// Parses one numeric token into `out_number`, rejecting whitespace, trailing garbage, and NaN/Inf.
bool parse_single_double(std::string_view token, double& out_number) {
    if (token.empty()) {
        return false;
    }
    // std::strtod skips leading spaces automatically, so reject leading whitespace explicitly.
    if (std::isspace(static_cast<unsigned char>(token[0])) != 0) {
        return false;
    }
    // Only allow standard decimal numbers, not hex floats like "0x1p0".
    if (has_hex_prefix(token)) {
        return false;
    }

    // Copy into a null-terminated std::string because std::strtod expects a C-string.
    std::string token_str(token);
    errno = 0;
    char* end_ptr = nullptr;
    double value = std::strtod(token_str.c_str(), &end_ptr);

    // Check that strtod consumed every character (rejects tokens like "1abc" or "1.0 ").
    const char* expected_end = token_str.c_str() + token_str.size();
    if (end_ptr != expected_end) {
        return false;
    }

    // Reject NaN, +Inf, -Inf, and overflow because JSON cannot represent non-finite floats.
    if (!std::isfinite(value)) {
        return false;
    }

    out_number = value;
    return true;
}

// Parses a comma-separated list of numbers (e.g. "0.1,0.9,0") into `out_vector`.
bool parse_vector(std::string_view text, std::vector<double>& out_vector) {
    if (text.empty()) {
        return false;
    }

    out_vector.clear();
    std::size_t start = 0;

    while (true) {
        std::size_t comma = text.find(',', start);
        std::string_view token;
        if (comma == std::string_view::npos) {
            token = text.substr(start);
        } else {
            token = text.substr(start, comma - start);
        }

        double number = 0.0;
        if (!parse_single_double(token, number)) {
            return false;
        }
        out_vector.push_back(number);

        // If there was no comma, we just parsed the last element.
        if (comma == std::string_view::npos) {
            break;
        }
        // Advance past the comma; a trailing comma like "1,2," yields an empty token next and fails.
        start = comma + 1;
    }

    return !out_vector.empty();
}

// Splits a "K=V" metadata string at the first '=' and adds it to `meta_object`.
bool parse_meta_pair(std::string_view text, nlohmann::json& meta_object) {
    std::size_t eq_pos = text.find('=');

    // Reject if '=' is missing, key before '=' is empty, or value after '=' is empty.
    if (eq_pos == std::string_view::npos || eq_pos == 0 || eq_pos + 1 == text.size()) {
        return false;
    }

    std::string key(text.substr(0, eq_pos));
    std::string value(text.substr(eq_pos + 1));
    meta_object[key] = value;
    return true;
}

// Validates arguments for `forge health` and fills `out_req`.
bool build_health_request(int argc, char* argv[], int index, CliRequest& out_req) {
    if (index < argc) {
        report_bad_cli(std::string("unexpected argument for health: ") + argv[index]);
        return false;
    }
    out_req.method = "GET";
    out_req.path = "/health";
    out_req.body.clear();
    return true;
}

// Parses flags for `forge put` and builds the POST /v1/chunks JSON request.
bool build_put_request(int argc, char* argv[], int index, CliRequest& out_req) {
    bool has_id = false;
    bool has_doc = false;
    bool has_text = false;
    bool has_vector = false;

    std::string id;
    std::string doc_id;
    std::string text;
    std::vector<double> vector_values;
    nlohmann::json meta_object = nlohmann::json::object();

    while (index < argc) {
        std::string_view arg = argv[index];
        std::string_view val;

        if (arg == "--id") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            id = std::string(val);
            has_id = true;
        } else if (arg == "--doc") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            doc_id = std::string(val);
            has_doc = true;
        } else if (arg == "--text") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            text = std::string(val);
            has_text = true;
        } else if (arg == "--vector") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            if (!parse_vector(val, vector_values)) {
                report_bad_cli("invalid --vector (expected comma-separated finite numbers)");
                return false;
            }
            has_vector = true;
        } else if (arg == "--meta") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            if (!parse_meta_pair(val, meta_object)) {
                report_bad_cli("invalid --meta (expected non-empty K=V)");
                return false;
            }
        } else {
            report_bad_cli(std::string("unexpected argument for put: ") + std::string(arg));
            return false;
        }

        index = index + 1;
    }

    if (!has_id || !has_doc || !has_text || !has_vector) {
        report_bad_cli("put requires --id, --doc, --text, and --vector");
        return false;
    }
    if (id.empty()) {
        report_bad_cli("--id must not be empty");
        return false;
    }

    // Use nlohmann::json so special characters (like quotes in `text`) are escaped safely.
    nlohmann::json json_body;
    json_body["id"] = id;
    json_body["doc_id"] = doc_id;
    json_body["text"] = text;
    json_body["vector"] = vector_values;
    json_body["meta"] = meta_object;

    out_req.method = "POST";
    out_req.path = "/v1/chunks";
    out_req.body = json_body.dump();
    return true;
}

// Parses arguments for `forge get ID` and builds GET /v1/chunks/<url_encoded_ID>.
bool build_get_request(int argc, char* argv[], int index, CliRequest& out_req) {
    if (index >= argc) {
        report_bad_cli("get requires an ID argument");
        return false;
    }

    std::string_view id = argv[index];
    index = index + 1;

    if (index < argc) {
        report_bad_cli(std::string("unexpected argument for get: ") + argv[index]);
        return false;
    }
    if (id.empty()) {
        report_bad_cli("get ID must not be empty");
        return false;
    }

    // Percent-encode the ID so characters like '/' stay part of the single {id} path segment.
    out_req.method = "GET";
    out_req.path = "/v1/chunks/" + forge::url_encode(id);
    out_req.body.clear();
    return true;
}

// Parses flags for `forge search` and builds the POST /v1/search JSON request.
bool build_search_request(int argc, char* argv[], int index, CliRequest& out_req) {
    bool has_vector = false;
    bool has_text = false;
    bool has_mode = false;
    bool has_k = false;

    std::vector<double> vector_values;
    std::string text;
    std::string mode;
    int k_value = 10;

    while (index < argc) {
        std::string_view arg = argv[index];
        std::string_view val;

        if (arg == "--vector") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            if (!parse_vector(val, vector_values)) {
                report_bad_cli("invalid --vector (expected comma-separated finite numbers)");
                return false;
            }
            has_vector = true;
        } else if (arg == "--text") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            text = std::string(val);
            has_text = true;
        } else if (arg == "--mode") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            if (val != "vector" && val != "keyword" && val != "hybrid") {
                report_bad_cli("invalid --mode (expected vector, keyword, or hybrid)");
                return false;
            }
            mode = std::string(val);
            has_mode = true;
        } else if (arg == "--k") {
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return false;
            }
            if (!parse_int_in_range(val, 1, 1000, k_value)) {
                report_bad_cli("invalid --k (must be an integer from 1 to 1000)");
                return false;
            }
            has_k = true;
        } else {
            report_bad_cli(std::string("unexpected argument for search: ") + std::string(arg));
            return false;
        }

        index = index + 1;
    }

    if (!has_vector && !has_text) {
        report_bad_cli("search requires --vector, --text, or both");
        return false;
    }

    // Choose default mode when --mode was not given explicitly.
    if (!has_mode) {
        if (has_vector && has_text) {
            mode = "hybrid";
        } else if (has_vector) {
            mode = "vector";
        } else {
            mode = "keyword";
        }
    }

    // Make sure the chosen mode actually has the inputs it requires.
    if ((mode == "vector" || mode == "hybrid") && !has_vector) {
        report_bad_cli(mode + " search requires --vector");
        return false;
    }
    if ((mode == "keyword" || mode == "hybrid") && !has_text) {
        report_bad_cli(mode + " search requires --text");
        return false;
    }

    nlohmann::json json_body;
    json_body["mode"] = mode;
    if (has_vector) {
        json_body["vector"] = vector_values;
    }
    if (has_text) {
        json_body["text"] = text;
    }
    if (has_k) {
        json_body["k"] = k_value;
    }

    out_req.method = "POST";
    out_req.path = "/v1/search";
    out_req.body = json_body.dump();
    return true;
}

// Validates the FILE.jsonl argument for `forge load FILE.jsonl`.
bool parse_load_args(int argc, char* argv[], int index, std::string& out_file_path) {
    if (index >= argc) {
        report_bad_cli("load requires a FILE.jsonl argument");
        return false;
    }

    out_file_path = argv[index];
    index = index + 1;

    if (index < argc) {
        report_bad_cli(std::string("unexpected argument for load: ") + argv[index]);
        return false;
    }
    if (out_file_path.empty()) {
        report_bad_cli("load file path must not be empty");
        return false;
    }
    return true;
}

// Extracts the "error" string from a JSON error reply, or falls back to the raw body / status.
std::string parse_error_message(const forge::HttpReply& reply) {
    try {
        nlohmann::json parsed = nlohmann::json::parse(reply.body);
        if (parsed.is_object() && parsed.contains("error") && parsed["error"].is_string()) {
            return parsed["error"].get<std::string>();
        }
    } catch (const nlohmann::json::parse_error&) {
        // Not valid JSON; fall back below.
    }

    if (!reply.body.empty()) {
        return reply.body;
    }
    return "HTTP " + std::to_string(reply.status);
}

// Streams FILE.jsonl line by line to POST /v1/chunks over one kept-alive Client.
int run_load(const std::string& host, std::uint16_t port, const std::string& file_path) {
    constexpr std::size_t kMaxErrors = 10;
    constexpr std::size_t kProgressEvery = 1000;

    std::ifstream file(file_path);
    if (!file.is_open()) {
        std::cerr << "forge: cannot open file: " << file_path << '\n';
        return 1;
    }

    // Reuse one Client so all chunks go over a single keep-alive TCP connection.
    forge::Client client(host, port);

    std::size_t added = 0;
    std::size_t failed = 0;
    std::size_t sent = 0;
    std::size_t line_num = 0;
    nlohmann::json errors = nlohmann::json::array();

    auto start = std::chrono::steady_clock::now();
    std::string line;

    try {
        while (std::getline(file, line)) {
            line_num = line_num + 1;

            // Strip trailing '\r' so Windows CRLF blank lines become empty and get skipped.
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }

            // Send the line as-is without parsing it on the client.
            forge::HttpReply reply = client.request("POST", "/v1/chunks", line);
            sent = sent + 1;

            if (reply.status >= 200 && reply.status <= 299) {
                added = added + 1;
            } else {
                failed = failed + 1;
                // Keep at most the first 10 errors to bound report size on large broken files.
                if (errors.size() < kMaxErrors) {
                    nlohmann::json entry;
                    entry["line"] = line_num;
                    entry["status"] = reply.status;
                    entry["error"] = parse_error_message(reply);
                    errors.push_back(entry);
                }
            }

            if (sent % kProgressEvery == 0) {
                double elapsed_s =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                std::size_t rate = 0;
                if (elapsed_s > 0.0) {
                    rate = static_cast<std::size_t>(static_cast<double>(sent) / elapsed_s);
                }
                std::cerr << "loaded " << sent << " (" << rate << "/s)\n";
            }
        }
    } catch (const std::exception& err) {
        std::cerr << "forge: " << err.what() << '\n';
        return 1;
    }

    // Distinguish normal EOF from a read failure (for example, when file_path is a directory).
    if (file.bad() || !file.eof()) {
        std::cerr << "forge: error reading file: " << file_path << '\n';
        return 1;
    }

    nlohmann::json report;
    report["added"] = added;
    report["failed"] = failed;
    report["errors"] = errors;
    std::cout << report.dump() << '\n';

    if (failed > 0) {
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    // Default server address and port when --host / --port are omitted.
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080;

    // Step 1: Parse global options that appear before the command name.
    // `index` starts at 1 because argv[0] is the program name ("forge").
    int index = 1;
    while (index < argc) {
        std::string_view arg = argv[index];

        if (arg == "--help" || arg == "-h") {
            print_usage(std::cout);
            return 0;
        }
        if (arg == "--host") {
            std::string_view val;
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return 2;
            }
            if (val.empty()) {
                return report_bad_cli("--host must not be empty");
            }
            host = std::string(val);
            index = index + 1;
        } else if (arg == "--port") {
            std::string_view val;
            if (!read_flag_value(argc, argv, index, arg, val)) {
                return 2;
            }
            int parsed_port = 0;
            if (!parse_int_in_range(val, 1, 65535, parsed_port)) {
                return report_bad_cli("invalid --port (must be an integer from 1 to 65535)");
            }
            port = static_cast<std::uint16_t>(parsed_port);
            index = index + 1;
        } else if (arg.starts_with('-')) {
            return report_bad_cli(std::string("unknown global option: ") + std::string(arg));
        } else {
            // Reached the command name (first non-option argument).
            break;
        }
    }

    if (index >= argc) {
        return report_bad_cli("missing command");
    }

    // Step 2: Identify the command and either run `load` directly or build one HTTP request.
    std::string_view command = argv[index];
    index = index + 1;

    if (command == "load") {
        std::string file_path;
        if (!parse_load_args(argc, argv, index, file_path)) {
            return 2;
        }
        return run_load(host, port, file_path);
    }

    CliRequest request_data;
    bool ok = false;

    if (command == "health") {
        ok = build_health_request(argc, argv, index, request_data);
    } else if (command == "put") {
        ok = build_put_request(argc, argv, index, request_data);
    } else if (command == "get") {
        ok = build_get_request(argc, argv, index, request_data);
    } else if (command == "search") {
        ok = build_search_request(argc, argv, index, request_data);
    } else {
        return report_bad_cli(std::string("unknown command: ") + std::string(command));
    }

    if (!ok) {
        // The command builder already printed an error message and usage to stderr.
        return 2;
    }

    // Step 3: Connect to the server, send the HTTP request, and print the response.
    try {
        forge::Client client(host, port);
        forge::HttpReply reply =
            client.request(request_data.method, request_data.path, request_data.body);

        // Always print the server's response body to stdout followed by a newline.
        std::cout << reply.body << '\n';

        // Exit 0 for 2xx HTTP success codes; exit 1 for 4xx/5xx error responses.
        if (reply.status >= 200 && reply.status <= 299) {
            return 0;
        }

        std::cerr << "forge: server returned HTTP " << reply.status << '\n';
        return 1;
    } catch (const std::exception& err) {
        // Network, connection, or malformed-response errors land here and return exit code 1.
        std::cerr << "forge: " << err.what() << '\n';
        return 1;
    }
}
