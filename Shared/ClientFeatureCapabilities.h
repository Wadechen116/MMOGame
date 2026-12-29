#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

// Agreed C2S55 body syntax only. Callers must first admit the exact paired
// release/profile. This declaration neither activates a feature nor grants
// gameplay authority, and ServerProbeRtt does not prove honest client latency.
namespace ClientFeatureCapabilities {
inline constexpr std::uint16_t kOpcode = 55;
inline constexpr std::uint8_t kBodyVersion = 1;
inline constexpr std::size_t kBodySize = 5;
inline constexpr std::uint32_t DungeonV1 = 1u << 0;
inline constexpr std::uint32_t ServerProbeRtt = 1u << 1;
inline constexpr std::uint32_t kKnownFeatureBits = DungeonV1 | ServerProbeRtt;

struct Declaration { std::uint32_t features = 0; };
using Body = std::array<std::uint8_t,kBodySize>;

constexpr bool Valid(const Declaration& value) noexcept
{
    return (value.features & ~kKnownFeatureBits) == 0;
}
// Query one defined bit, never a caller-supplied combination or unknown mask.
constexpr bool KnownHasFeature(const Declaration& value,std::uint32_t feature) noexcept
{
    return Valid(value) && (feature == DungeonV1 || feature == ServerProbeRtt) &&
        (value.features & feature) != 0;
}

inline bool Encode(const Declaration& value,Body& out) noexcept
{
    if (!Valid(value)) return false;
    Body candidate{};
    candidate[0] = kBodyVersion;
    for (std::size_t i = 0;i < 4;++i)
        candidate[i+1] = std::uint8_t(value.features >> (8*i));
    out = candidate;
    return true;
}
inline bool Decode(const void* data,std::size_t size,Declaration& out) noexcept
{
    if (!data || size != kBodySize) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    if (bytes[0] != kBodyVersion) return false;
    Declaration candidate{};
    for (std::size_t i = 0;i < 4;++i)
        candidate.features |= std::uint32_t(bytes[i+1]) << (8*i);
    if (!Valid(candidate)) return false;
    out = candidate;
    return true;
}
} // namespace ClientFeatureCapabilities
