
#pragma once

#include <string>
#include <string_view>
#include <vector>
#include <mutex>

namespace forge::sec {

class ApiKeyStore {
public:
    // Load keys from a file. Existing keys are replaced only on success.
    bool load(const std::string& filename, std::string* error = nullptr);

    // Check whether a supplied key matches any configured key.
    bool contains(std::string_view key) const;

private:
    std::vector<std::string> keys_;
    mutable std::mutex mutex_;
};

} // namespace forge::sec
