#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

// Dormant S2C1065 body codec for dungeon-wire.md Rev4 (d64f7fb).
// This codec does not enable framing, a profile, a capability or a subscription.
// The caller owns catalog membership/completeness, authenticated character/world
// scope, coherent snapshot versions, request correlation and per-key merging.
namespace DungeonLockoutWire {
inline constexpr std::uint16_t kOpcode = 1065;
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kHeaderSize = 20;
inline constexpr std::size_t kRowSize = 12;
inline constexpr std::size_t kMaxRows = 16;
inline constexpr std::size_t kMaxBodySize = kHeaderSize + kRowSize * kMaxRows;
static_assert(kMaxBodySize == 212, "Rev4 body bound");

enum class Kind : std::uint8_t { Push = 0, QueryReply = 1 };
struct Row {
    std::uint32_t templateMap = 0;
    std::uint8_t difficulty = 0;
    std::uint8_t entriesLeft = 0; // 255 means unlimited, not a finite quota.
    std::uint32_t boundSeq = 0;
};
struct Message {
    Kind kind = Kind::Push;
    bool complete = false;
    std::uint16_t status = 0;
    std::uint32_t requestId = 0;
    std::uint32_t snapshotVersion = 0;
    std::uint32_t periodEndsInMs = 0;
    std::uint8_t count = 0;
    std::array<Row, kMaxRows> rows{};
};
struct Body {
    std::array<std::uint8_t, kMaxBodySize> bytes{};
    std::size_t size = 0;
};

constexpr bool KnownStatus(std::uint16_t value) noexcept
{
    return value <= 17 || (value >= 0x100 && value <= 0x102) ||
        value == 0x104 || value == 0x105;
}

inline bool Valid(const Message& value) noexcept
{
    if (value.count > kMaxRows || !KnownStatus(value.status)) return false;
    if (value.kind == Kind::Push) {
        if (value.complete || value.status != 0 || value.requestId != 0) return false;
    } else if (value.kind == Kind::QueryReply) {
        if (value.requestId == 0) return false;
    } else return false;
    if (value.status != 0) {
        // Owner clarification 2026-12-30: errors have canonical flags=0.
        // Callers must bypass state merging for every nonzero-status result.
        return !value.complete && value.count == 0 && value.snapshotVersion == 0 && value.periodEndsInMs == 0;
    }
    if (value.snapshotVersion == 0) return false;
    for (std::size_t i = 0; i < value.count; ++i) {
        const auto& row = value.rows[i];
        if (row.templateMap == 0 || row.difficulty > 3 || row.boundSeq > 0x7fffffffU) return false;
        for (std::size_t j = 0; j < i; ++j)
            if (row.templateMap == value.rows[j].templateMap && row.difficulty == value.rows[j].difficulty)
                return false;
    }
    return true;
}

namespace detail {
inline void Put16(std::uint8_t* p, std::uint16_t value) noexcept
{
    for (unsigned i = 0; i < 2; ++i) p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}
inline void Put32(std::uint8_t* p, std::uint32_t value) noexcept
{
    for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}
inline std::uint16_t Get16(const std::uint8_t* p) noexcept
{
    return static_cast<std::uint16_t>(std::uint16_t(p[0]) | (std::uint16_t(p[1]) << 8));
}
inline std::uint32_t Get32(const std::uint8_t* p) noexcept
{
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= std::uint32_t(p[i]) << (8 * i);
    return value;
}
} // namespace detail

// Both operations are transactional: failure leaves the entire output unchanged.
inline bool Encode(const Message& value, Body& out) noexcept
{
    if (!Valid(value)) return false;
    Body candidate{};
    candidate.size = kHeaderSize + kRowSize * value.count;
    auto* p = candidate.bytes.data();
    p[0] = kVersion;
    p[1] = value.count;
    p[2] = static_cast<std::uint8_t>(value.kind);
    p[3] = value.complete ? 1 : 0;
    detail::Put16(p + 4, value.status);
    detail::Put32(p + 8, value.requestId);
    detail::Put32(p + 12, value.snapshotVersion);
    detail::Put32(p + 16, value.periodEndsInMs);
    for (std::size_t i = 0; i < value.count; ++i) {
        auto* r = p + kHeaderSize + kRowSize * i;
        detail::Put32(r, value.rows[i].templateMap);
        r[4] = value.rows[i].difficulty;
        r[5] = value.rows[i].entriesLeft;
        detail::Put32(r + 8, value.rows[i].boundSeq);
    }
    out = candidate;
    return true;
}

inline bool Decode(const void* data, std::size_t size, Message& out) noexcept
{
    if (!data || size < kHeaderSize || size > kMaxBodySize) return false;
    const auto* p = static_cast<const std::uint8_t*>(data);
    if (p[0] != kVersion || p[1] > kMaxRows || size != kHeaderSize + kRowSize * p[1] ||
        p[2] > 1 || p[3] > 1 || detail::Get16(p + 6) != 0) return false;
    Message candidate{};
    candidate.count = p[1];
    candidate.kind = static_cast<Kind>(p[2]);
    candidate.complete = p[3] != 0;
    candidate.status = detail::Get16(p + 4);
    candidate.requestId = detail::Get32(p + 8);
    candidate.snapshotVersion = detail::Get32(p + 12);
    candidate.periodEndsInMs = detail::Get32(p + 16);
    for (std::size_t i = 0; i < candidate.count; ++i) {
        const auto* r = p + kHeaderSize + kRowSize * i;
        if (detail::Get16(r + 6) != 0) return false;
        candidate.rows[i] = {detail::Get32(r), r[4], r[5], detail::Get32(r + 8)};
    }
    if (!Valid(candidate)) return false;
    out = candidate;
    return true;
}
} // namespace DungeonLockoutWire
