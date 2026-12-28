#pragma once
#include "CollisionRules.h"
#include <array>
#include <cstddef>
#include <string>

namespace MapFormat {
constexpr std::size_t kHeaderBytes = 80;
constexpr uint64_t kMaxCells = uint64_t(4096) * 4096;
enum class Error { Ok, Header, Dimensions, Length, Cell, Digest, Resource, File };
struct Map {
    std::shared_ptr<const TerrainCollision::CollisionGrid> grid;
    std::array<uint8_t,32> digest{};
};
struct ByteSpan { const uint8_t* data; std::size_t size; };
struct DigestBackend {
    bool (*sha256)(const ByteSpan* spans, std::size_t count, std::array<uint8_t,32>& out) noexcept = nullptr;
};
// Structural validation precedes allocation and digest work. Uses the mature
// supplied mature hash adapter; no SHA implementation is copied. A missing
// backend fails closed and never publishes an unverified map.
Error Parse(const uint8_t* bytes, std::size_t size, uint32_t expectedMap, DigestBackend backend, Map& out);
Error Read(const std::string& path, uint32_t expectedMap, DigestBackend backend, Map& out);
} // namespace MapFormat
