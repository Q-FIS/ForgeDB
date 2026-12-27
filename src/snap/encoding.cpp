#include <cstring>

#include "forge/store.hpp"

namespace forge {
namespace {
static_assert(sizeof(float) == sizeof(uint32_t));
static_assert(std::numeric_limits<float>::is_iec559);

std::uint32_t to_u32(std::size_t n, const char* field) {
    if (n > std::numeric_limits<std::uint32_t>::max()) {
        throw std::overflow_error(std::string("encode_chunk: ") + field + " exceeds u32 max");
    }
    return static_cast<std::uint32_t>(n);
}

void put_u32(std::vector<std::byte>& out, std::uint32_t v) {
    // What this does is take the 32-bit integer `v` and break it down into its constituent bytes, then push those bytes onto the `out` vector in little-endian order. Here's a breakdown of each line:
    // 1. `out.push_back(static_cast<std::byte>(v & 0xFFu));`
    //    - This line takes the least significant byte of `v` (the rightmost 8 bits) by performing a bitwise AND operation with `0xFFu` (which is 255 in decimal). It then casts this byte to `std::byte` and pushes it onto the `out` vector.
    // 2. `out.push_back(static_cast<std::byte>((v >> 8) & 0xFFu));`
    //    - This line shifts `v` right by 8 bits (effectively discarding the least significant byte), then takes the next least significant byte (the second byte from the right) using the same bitwise AND operation with `0xFFu`. It casts this byte to `std::byte` and pushes it onto the `out` vector.
    // 3. `out.push_back(static_cast<std::byte>((v >> 16) & 0xFFu));`
    //   - This line shifts `v` right by 16 bits (discarding the two least significant bytes), then takes the next byte (the third byte from the right) using the same bitwise AND operation with `0xFFu`. It casts this byte to `std::byte` and pushes it onto the `out` vector.
    // 4. `out.push_back(static_cast<std::byte>((v >> 24) & 0xFFu));`
    //   - This line shifts `v` right by 24 bits (discarding the three least significant bytes), then takes the most significant byte (the leftmost byte) using the same bitwise AND operation with `0xFFu`. It casts this byte to `std::byte` and pushes it onto the `out` vector.
    // In summary, these four lines of code take a 32-bit unsigned integer and break it down into its four constituent bytes, pushing them onto the `out` vector in little-endian order (least significant byte first).
    out.push_back(static_cast<std::byte>(v & 0xFFu));
    out.push_back(static_cast<std::byte>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::byte>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::byte>((v >> 24) & 0xFFu));
}

void put_f32(std::vector<std::byte>& out, float x) {
    put_u32(out, std::bit_cast<std::uint32_t>(x));
}

void put_string(std::vector<std::byte>& out, std::string_view s, const char* field) {
    put_u32(out, to_u32(s.size(), field));
    if (!s.empty()) {
        const auto bytes = std::as_bytes(std::span<const char>(s.data(), s.size()));
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
}

struct Reader {
    std::span<const std::byte> bytes;
    std::size_t pos = 0;

    [[nodiscard]]
    std::size_t remaining() const noexcept {
        return bytes.size() - pos;
    }

    void need(std::size_t n) const {
        if (n > remaining()) {
            throw std::runtime_error("decode_chunk: truncated input");
        }
    }

    std::uint32_t u32() {
        need(sizeof(std::uint32_t));
        const auto b0 = std::to_integer<std::uint32_t>(bytes[pos]);
        const auto b1 = std::to_integer<std::uint32_t>(bytes[pos + 1]);
        const auto b2 = std::to_integer<std::uint32_t>(bytes[pos + 2]);
        const auto b3 = std::to_integer<std::uint32_t>(bytes[pos + 3]);
        pos += sizeof(std::uint32_t);
        return b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    }

    float f32() {
        return std::bit_cast<float>(u32());
    }

    std::string str() {
        const std::uint32_t len = u32();
        need(len);
        std::string out;
        if (len > 0) {
            out.resize(len);
            std::memcpy(out.data(), bytes.data() + pos, len);
            pos += len;
        }
        return out;
    }
};
}

std::vector<std::byte> encode_chunk(const Chunk& chunk) {
    std::size_t reserve_bytes = 20;  // 5 x u32 headers: id, doc_id, text, vector, meta
    reserve_bytes += chunk.id.size() + chunk.doc_id.size() + chunk.text.size();
    reserve_bytes += chunk.vector.size() * sizeof(std::uint32_t);
    for (const auto& [key, value] : chunk.meta) {
        reserve_bytes += 2 * sizeof(std::uint32_t) + key.size() + value.size();
    }

    std::vector<std::byte> out;
    out.reserve(reserve_bytes);

    put_string(out, chunk.id, "id");
    put_string(out, chunk.doc_id, "doc_id");
    put_string(out, chunk.text, "text");

    put_u32(out, to_u32(chunk.vector.size(), "vector length"));
    for (const float x : chunk.vector) {
        put_f32(out, x);
    }

    put_u32(out, to_u32(chunk.meta.size(), "meta count"));
    for (const auto& [key, value] : chunk.meta) {
        put_string(out, key, "meta key");
        put_string(out, value, "meta value");
    }

    return out;
}

Chunk decode_chunk(const std::span<const std::byte> bytes) {
    Reader r{.bytes = bytes};
    Chunk chunk;

    chunk.id = r.str();
    chunk.doc_id = r.str();
    chunk.text = r.str();

    const std::uint32_t dim = r.u32();
    if (static_cast<std::size_t>(dim) > r.remaining() / sizeof(std::uint32_t)) {
        throw std::runtime_error("decode_chunk: vector length exceeds remaining bytes");
    }
    chunk.vector.reserve(dim);
    for (std::uint32_t i = 0; i < dim; ++i) {
        chunk.vector.push_back(r.f32());
    }

    const std::uint32_t meta_count = r.u32();
    constexpr std::size_t kMinMetaPairBytes = 2 * sizeof(std::uint32_t);
    if (static_cast<std::size_t>(meta_count) > r.remaining() / kMinMetaPairBytes) {
        throw std::runtime_error("decode_chunk: meta count exceeds remaining bytes");
    }
    for (std::uint32_t i = 0; i < meta_count; ++i) {
        std::string key = r.str();
        std::string value = r.str();
        auto [it, inserted] = chunk.meta.emplace(std::move(key), std::move(value));
        if (!inserted) {
            throw std::runtime_error("decode_chunk: duplicate meta key");
        }
    }

    if (r.remaining() != 0) {
        throw std::runtime_error("decode_chunk: trailing bytes after chunk");
    }

    return chunk;
}
}