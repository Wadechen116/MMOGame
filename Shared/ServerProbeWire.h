#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

// Disabled development codec. Importing this header enables no packet type.
// The release profile, session/world binding, nonce generation, single pending
// probe, expiry and one-time consumption belong to the integrating caller.
namespace ServerProbeWire {
inline constexpr std::uint16_t kPingOpcode = 1060;
inline constexpr std::uint16_t kPongOpcode = 59;
inline constexpr std::size_t kBodySize = 12;
using Bytes = std::array<std::uint8_t, kBodySize>;
struct Ping { std::uint64_t nonce = 0; std::uint32_t seq = 0; };
struct Pong { std::uint64_t nonce = 0; std::uint32_t seq = 0; };

// Zero nonce is reserved as invalid. The caller must retry generation if its
// random source returns zero. Every sequence value, including wrap to zero,
// is valid. A decoded nonce is not proof of session ownership or network RTT.
namespace detail {
inline bool Encode(std::uint64_t nonce, std::uint32_t seq, Bytes& out) noexcept
{
    out = {};
    if (nonce == 0) return false;
    for (unsigned i = 0; i < 8; ++i) out[i] = std::uint8_t(nonce >> (i * 8));
    for (unsigned i = 0; i < 4; ++i) out[8 + i] = std::uint8_t(seq >> (i * 8));
    return true;
}
template<class Message>
inline bool Decode(const void* body, std::size_t size, Message& out) noexcept
{
    out = {};
    if (!body || size != kBodySize) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(body);
    Message value;
    for (unsigned i = 0; i < 8; ++i) value.nonce |= std::uint64_t(bytes[i]) << (i * 8);
    for (unsigned i = 0; i < 4; ++i) value.seq |= std::uint32_t(bytes[8 + i]) << (i * 8);
    if (value.nonce == 0) return false;
    out = value;
    return true;
}
} // namespace detail

inline bool EncodePing(const Ping& value, Bytes& out) noexcept
{ return detail::Encode(value.nonce, value.seq, out); }
inline bool EncodePong(const Pong& value, Bytes& out) noexcept
{ return detail::Encode(value.nonce, value.seq, out); }
inline bool DecodePing(const void* body, std::size_t size, Ping& out) noexcept
{ return detail::Decode(body, size, out); }
inline bool DecodePong(const void* body, std::size_t size, Pong& out) noexcept
{ return detail::Decode(body, size, out); }
} // namespace ServerProbeWire
