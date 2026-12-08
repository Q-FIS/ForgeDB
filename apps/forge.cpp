// forge: the command-line client for ForgeDB (component CLI; issue CLI-1).

// Include the C++ HTTP client and URL encoder contract.
#include "forge/client.hpp"

// std::isfinite for rejecting NaN/Inf values inside vector numbers.
#include <cmath>
// Fixed-width integer type std::uint16_t for TCP port numbers.
#include <cstdint>
// Base std::exception and std::invalid_argument for error handling.
#include <exception>
// std::cout and std::cerr for printing API replies and error messages.
#include <iostream>
// std::numeric_limits<int> for checking integer bounds safely.
#include <limits>
#include <stdexcept>
// std::string, std::stoll, std::stof for argument parsing.
#include <string>
#include <string_view>
// std::vector<float> for parsed embedding vectors.
#include <vector>

// nlohmann/json for constructing properly escaped JSON request bodies.
#include <nlohmann/json.hpp>

// Convenient alias for nlohmann::json.
using json = nlohmann::json;

namespace {

// Usage help printed to stderr whenever the user supplies an invalid command line (exit code 2).
const char* USAGE =
    "Usage:\n"
    "  forge [--host HOST] [--port PORT] health\n"
    "  forge [--host HOST] [--port PORT] put "
    "--id ID --doc DOC --text TEXT --vector 1,2,3 [--meta K=V]...\n"
    "  forge [--host HOST] [--port PORT] get ID\n"
    "  forge [--host HOST] [--port PORT] search "
    "[--vector 1,2,3] [--text TEXT] [--mode M] [--k N]\n";

// Throws std::invalid_argument so main() prints USAGE and exits with status code 2.
[[noreturn]] void usage_error(const std::string& message) {
    throw std::invalid_argument(message);
}

// Parses a signed 32-bit integer strictly, rejecting trailing characters or out-of-range values.
int parse_integer(const std::string& value, const std::string& name) {
    try {
        // Record how many characters std::stoll consumed.
        std::size_t used = 0;
        long long number = std::stoll(value, &used);

        // Reject partial parses (e.g., "10abc") and integers outside 32-bit int range.
        if (used != value.size() ||
            number < std::numeric_limits<int>::min() ||
            number > std::numeric_limits<int>::max()) {
            usage_error("Invalid " + name + ": " + value);
        }

        // Safe narrowing cast after explicit bounds check.
        return static_cast<int>(number);
    } catch (const std::invalid_argument&) {
        // Preserve the usage error thrown above.
        throw;
    } catch (...) {
        // Convert std::out_of_range or other std::stoll errors into a uniform usage error.
        usage_error("Invalid " + name + ": " + value);
    }
}

// Parses a comma-separated vector string (e.g., "1,0,0") into finite floats.
std::vector<float> parse_vector(const std::string& value) {
    // Accumulates parsed float elements.
    std::vector<float> result;

    // Cursor tracking the start of the current comma-separated number.
    std::size_t start = 0;

    // Loop using <= so a trailing comma (e.g., "1,2,") enters once more and fails on empty piece.
    while (start <= value.size()) {
        // Locate the next comma separator, if any.
        const std::size_t comma = value.find(',', start);

        // Slice out the current number substring.
        const std::string piece =
            value.substr(start,
                         comma == std::string::npos
                             ? std::string::npos
                             : comma - start);

        // Reject empty components such as "", ",1", or "1,,2".
        if (piece.empty()) {
            usage_error("Vector contains an empty number");
        }

        try {
            // Track parsed character count so "1abc" is rejected instead of parsed as 1.
            std::size_t used = 0;
            float number = std::stof(piece, &used);

            // Reject trailing non-numeric characters as well as NaN/Inf values.
            if (used != piece.size() || !std::isfinite(number)) {
                usage_error("Invalid vector number: " + piece);
            }

            // Store the validated float value.
            result.push_back(number);
        } catch (const std::invalid_argument&) {
            // Re-throw usage errors untouched.
            throw;
        } catch (...) {
            // Convert std::out_of_range or invalid float strings into usage errors.
            usage_error("Invalid vector number: " + piece);
        }

        // Stop after processing the final segment.
        if (comma == std::string::npos) {
            break;
        }

        // Advance past the comma to the next component.
        start = comma + 1;
    }

    // Ensure at least one float was parsed.
    if (result.empty()) {
        usage_error("Vector must not be empty");
    }

    // Return the parsed float vector.
    return result;
}

// Parses one "--meta KEY=VALUE" argument and inserts it into the `meta` JSON object.
void parse_meta(const std::string& value, json& meta) {
    // Locate the first '=' separating key and value (values may contain '=').
    const std::size_t equal = value.find('=');

    // Require '=' and a non-empty key before it.
    if (equal == std::string::npos || equal == 0) {
        usage_error("Metadata must use KEY=VALUE format: " + value);
    }

    // Split into key and value strings.
    const std::string key = value.substr(0, equal);
    const std::string val = value.substr(equal + 1);

    // Record the key-value pair in the JSON object.
    meta[key] = val;
}

// Ensures an option flag has a following value argument in argv.
void require_value(int i, int argc, const std::string& option) {
    if (i + 1 >= argc) {
        usage_error("Missing value for " + option);
    }
}

// Parses command-specific CLI flags, selects HTTP method/path, and returns the JSON body (or null).
json build_body(int argc, char* argv[], int start,
                const std::string& command,
                std::string& path,
                std::string& method) {
    // ---- `forge health` ----------------------------------------------------
    if (command == "health") {
        // Reject unexpected positional arguments or flags after `health`.
        if (start != argc) {
            usage_error("health does not accept extra arguments");
        }

        // Map to GET /health with no request body.
        method = "GET";
        path = "/health";
        return nullptr;
    }

    // ---- `forge put ...` ---------------------------------------------------
    if (command == "put") {
        // Variables holding parsed put fields.
        std::string id;
        std::string doc;
        std::string text;
        std::vector<float> vector;
        // Initialize meta as an empty JSON object `{}` so omitting --meta still sends `{}`.
        json meta = json::object();

        // Track which required options were provided.
        bool has_id = false;
        bool has_doc = false;
        bool has_text = false;
        bool has_vector = false;

        // Parse every option following `put`.
        for (int i = start; i < argc; ++i) {
            const std::string option = argv[i];

            if (option == "--id") {
                require_value(i, argc, option);
                id = argv[++i];
                has_id = true;
            } else if (option == "--doc") {
                require_value(i, argc, option);
                doc = argv[++i];
                has_doc = true;
            } else if (option == "--text") {
                require_value(i, argc, option);
                text = argv[++i];
                has_text = true;
            } else if (option == "--vector") {
                require_value(i, argc, option);
                vector = parse_vector(argv[++i]);
                has_vector = true;
            } else if (option == "--meta") {
                require_value(i, argc, option);
                parse_meta(argv[++i], meta);
            } else {
                // Fail loudly on unrecognized flags or stray positional arguments.
                usage_error("Unknown put option: " + option);
            }
        }

        // Enforce required fields: --id (non-empty), --doc, --text, and --vector.
        if (!has_id || !has_doc || !has_text || !has_vector || id.empty()) {
            usage_error("put requires --id, --doc, --text and --vector");
        }

        // Map to POST /v1/chunks with the chunk JSON body.
        method = "POST";
        path = "/v1/chunks";

        // The HTTP API names the document field `doc_id`, while the CLI flag is `--doc`.
        return json{
            {"id", id},
            {"doc_id", doc},
            {"text", text},
            {"vector", vector},
            {"meta", meta}
        };
    }

    // ---- `forge get <ID>` --------------------------------------------------
    if (command == "get") {
        // Require exactly one positional ID argument after `get`.
        if (start + 1 != argc) {
            usage_error("get requires exactly one ID");
        }

        const std::string id = argv[start];

        // Reject empty chunk IDs.
        if (id.empty()) {
            usage_error("ID must not be empty");
        }

        // Percent-encode the ID (e.g., '/' -> '%2F') and send GET /v1/chunks/{id}.
        method = "GET";
        path = "/v1/chunks/" + forge::url_encode(id);
        return nullptr;
    }

    // ---- `forge search ...` ------------------------------------------------
    if (command == "search") {
        // Variables holding parsed search parameters.
        std::vector<float> vector;
        std::string text;
        std::string mode;
        // Default number of results matches docs/API.md (k=10).
        int k = 10;

        // Track which optional search criteria/mode flags were supplied.
        bool has_vector = false;
        bool has_text = false;
        bool has_mode = false;

        // Parse every option following `search`.
        for (int i = start; i < argc; ++i) {
            const std::string option = argv[i];

            if (option == "--vector") {
                require_value(i, argc, option);
                vector = parse_vector(argv[++i]);
                has_vector = true;
            } else if (option == "--text") {
                require_value(i, argc, option);
                text = argv[++i];
                has_text = true;
            } else if (option == "--mode") {
                require_value(i, argc, option);
                mode = argv[++i];
                has_mode = true;
            } else if (option == "--k") {
                require_value(i, argc, option);
                k = parse_integer(argv[++i], "k");
            } else {
                // Fail loudly on unrecognized flags or positional args.
                usage_error("Unknown search option: " + option);
            }
        }

        // At least one of --vector or --text must be supplied.
        if (!has_vector && !has_text) {
            usage_error("search requires --vector or --text");
        }

        // Enforce ForgeDB's valid k range [1, 1000].
        if (k < 1 || k > 1000) {
            usage_error("--k must be between 1 and 1000");
        }

        // Auto-select mode when --mode is omitted: hybrid if both, else whichever was given.
        if (!has_mode) {
            if (has_vector && has_text) {
                mode = "hybrid";
            } else if (has_vector) {
                mode = "vector";
            } else {
                mode = "keyword";
            }
        }

        // Validate that explicit --mode is one of the three supported modes.
        if (mode != "vector" && mode != "keyword" && mode != "hybrid") {
            usage_error("Invalid search mode: " + mode);
        }

        // Ensure vector/hybrid searches include --vector.
        if ((mode == "vector" || mode == "hybrid") && !has_vector) {
            usage_error("This search mode requires --vector");
        }

        // Ensure keyword/hybrid searches include --text.
        if ((mode == "keyword" || mode == "hybrid") && !has_text) {
            usage_error("This search mode requires --text");
        }

        // Construct the JSON search request object.
        json request = {
            {"mode", mode},
            {"k", k}
        };

        // Attach vector only when provided.
        if (has_vector) {
            request["vector"] = vector;
        }

        // Attach text only when provided.
        if (has_text) {
            request["text"] = text;
        }

        // Map to POST /v1/search.
        method = "POST";
        path = "/v1/search";

        return request;
    }

    // Any command other than health/put/get/search is a CLI usage error (exit 2).
    usage_error("Unknown command: " + command);
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        // Default connection settings matching ForgeDB server defaults.
        std::string host = "127.0.0.1";
        int port = 8080;

        // Index of the current argument being parsed (skipping argv[0] program name).
        int i = 1;

        // Parse global options (--host, --port) that appear before the subcommand.
        while (i < argc) {
            const std::string option = argv[i];

            if (option == "--host") {
                require_value(i, argc, option);
                host = argv[++i];

                // Reject an empty host string.
                if (host.empty()) {
                    usage_error("Host must not be empty");
                }
                ++i;
            } else if (option == "--port") {
                require_value(i, argc, option);
                port = parse_integer(argv[++i], "port");
                ++i;

                // Validate TCP port number range [1, 65535].
                if (port < 1 || port > 65535) {
                    usage_error("Port must be between 1 and 65535");
                }
            } else {
                // First non-global argument is the subcommand; stop global option parsing.
                break;
            }
        }

        // Require a subcommand after global options.
        if (i >= argc) {
            usage_error("Missing command");
        }

        // Read the subcommand name and advance past it.
        const std::string command = argv[i++];

        // Populated by build_body() with the target HTTP method and request path.
        std::string method;
        std::string path;

        // Parse subcommand options and build the JSON payload (or null for GET).
        json request_body =
            build_body(argc, argv, i, command, path, method);

        // Serialize the JSON object to a UTF-8 string when a body is present.
        std::string body;

        if (!request_body.is_null()) {
            body = request_body.dump();
        }

        // Create a ForgeDB HTTP/1.1 client and send the request.
        forge::Client client(host, static_cast<std::uint16_t>(port));

        forge::HttpReply reply =
            client.request(method, path, body);

        // Always print the raw HTTP response body followed by a newline on stdout.
        std::cout << reply.body << '\n';

        // Exit 0 for any HTTP 2xx success status.
        if (reply.status >= 200 && reply.status < 300) {
            return 0;
        }

        // Print non-2xx HTTP status diagnostic on stderr and exit 1.
        std::cerr << "forge: server returned HTTP "
                  << reply.status << '\n';

        return 1;

    } catch (const std::invalid_argument& e) {
        // Exit 2 for CLI syntax/validation errors, printing the reason and usage text.
        std::cerr << "forge: " << e.what() << '\n';
        std::cerr << USAGE;
        return 2;

    } catch (const std::exception& e) {
        // Exit 1 for network/runtime failures (e.g., connection refused) with a stderr message.
        std::cerr << "forge: " << e.what() << '\n';
        return 1;
    }
}
