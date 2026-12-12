
#include "api_keys.hpp"
#include "forge/security.hpp"

#include <fstream>
#include <algorithm>
#include <cctype>
#include <utility>

namespace forge::sec {

bool ApiKeyStore::load(const std::string& filename, std::string* error) {
    std::ifstream file(filename);

    if (!file.is_open()) {
        if (error) {
            *error = "Unable to open API key file";
        }
        return false;
    }

    std::vector<std::string> new_keys;
    std::string line;

    while (std::getline(file, line)) {
        // Remove leading whitespace.
        auto start = std::find_if_not(
            line.begin(), line.end(),
            [](unsigned char c) { return std::isspace(c); }
        );

        // Remove trailing whitespace.
        auto end = std::find_if_not(
            line.rbegin(), line.rend(),
            [](unsigned char c) { return std::isspace(c); }
        ).base();

        if (start >= end) {
            continue;
        }

        std::string key(start, end);

        // Ignore comment lines.
        if (key.front() == '#') {
            continue;
        }

        // Avoid storing duplicate keys.
        if (std::find(new_keys.begin(), new_keys.end(), key)
            == new_keys.end()) {
            new_keys.push_back(std::move(key));
        }
    }

    if (file.bad()) {
        if (error) {
            *error = "Error reading API key file";
        }
        return false;
    }

    // Replace the existing key set only after successful reading.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        keys_.swap(new_keys);
    }

    if (error) {
        error->clear();
    }

    return true;
}

bool ApiKeyStore::contains(std::string_view key) const {
    std::lock_guard<std::mutex> lock(mutex_);

    bool found = false;

    // Check every configured key; do not stop at the first match.
    for (const auto& stored_key : keys_) {
        found |= forge::constant_time_equals(key, stored_key);
    }

    return found;
}

} // namespace forge::sec
