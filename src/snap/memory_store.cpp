#include "forge/store.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace forge {
namespace {

class MemoryStore final : public Store {
public:
    Row add(Chunk chunk) override {
        if (id_to_row_.contains(chunk.id)) {
            throw AlreadyExists("Chunk already exists: " + chunk.id);
        }

        const auto row = static_cast<Row>(chunks_.size());
        auto [it, inserted] = id_to_row_.emplace(chunk.id, row);
        try {
            chunks_.push_back(std::move(chunk));
        } catch (...) {
            id_to_row_.erase(it);
            throw;
        }
        return row;
    }

    const Chunk& at(Row row) const override {
        return chunks_.at(row);
    }

    std::optional<Row> find(std::string_view id) const override {
        const auto it = id_to_row_.find(id);
        if (it == id_to_row_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    std::size_t size() const override {
        return chunks_.size();
    }

private:
    std::vector<Chunk> chunks_;
    std::map<ChunkId, Row, std::less<>> id_to_row_;
};

}  // anonymous namespace

std::unique_ptr<Store> make_memory_store() {
    return std::make_unique<MemoryStore>();
}

}  // namespace forge