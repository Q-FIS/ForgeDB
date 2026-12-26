#include "forge/keyword_index.hpp"

namespace forge {

namespace {

// Checks whether a byte belongs to a word according to KW-1 rules.
bool is_word_byte(unsigned char byte) {
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
           (byte >= '0' && byte <= '9') || byte >= 0x80;
}

// Checks whether a byte represents an ASCII digit.
bool is_digit(unsigned char byte) { return byte >= '0' && byte <= '9'; }

}  // namespace

/// Splits text into lowercase keyword tokens.
///
/// Processes the input byte by byte. ASCII uppercase letters are converted
/// to lowercase, while non-ASCII bytes are preserved. The rupee sign acts
/// as a separator, and commas or dots are retained only between digits.
std::vector<std::string> tokenize(std::string_view text) {
    std::vector<std::string> tokens;
    std::string current;

    for (std::size_t i = 0; i < text.size(); ++i) {
        // The rupee sign is a three-byte UTF-8 separator.
        if (text.compare(i, 3, "\xE2\x82\xB9") == 0) {
            if (!current.empty()) {
                tokens.push_back(current);
                current.clear();
            }
            i += 2;
            continue;
        }

        const auto byte = static_cast<unsigned char>(text[i]);

        if (is_word_byte(byte)) {
            // Convert ASCII uppercase letters to lowercase.
            if (byte >= 'A' && byte <= 'Z') {
                current.push_back(static_cast<char>(byte + ('a' - 'A')));
            } else {
                current.push_back(static_cast<char>(byte));
            }
        } else if ((byte == ',' || byte == '.') && !current.empty() && i > 0 &&
                   i + 1 < text.size() && is_digit(static_cast<unsigned char>(text[i - 1])) &&
                   is_digit(static_cast<unsigned char>(text[i + 1]))) {
            // Keep commas and dots between two digits.
            current.push_back(static_cast<char>(byte));
        } else {
            // Any other byte ends the current token.
            if (!current.empty()) {
                tokens.push_back(current);
                current.clear();
            }
        }
    }

    // Save the final token, if one remains.
    if (!current.empty()) {
        tokens.push_back(current);
    }

    return tokens;
}

}  // namespace forge
