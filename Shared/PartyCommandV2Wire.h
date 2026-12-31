#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

// R57 dormant syntax only. This codec neither admits a release/profile nor
// authorizes an operation. The receiver must verify the current socket episode,
// request ordering, authority and every stable target field before execution.
namespace PartyCommandV2Wire {
inline constexpr std::uint16_t kVersion = 1;
inline constexpr std::uint16_t kKickOpcode = 62;
inline constexpr std::uint16_t kDelegateOpcode = 63;
inline constexpr std::uint16_t kResultOpcode = 1070;
inline constexpr std::size_t kRequestSize = 66;
inline constexpr std::size_t kResultSize = 40;
using RequestBytes = std::array<std::uint8_t,kRequestSize>;
using ResultBytes = std::array<std::uint8_t,kResultSize>;

enum class Command : std::uint8_t { Kick = 62, Delegate = 63 };
enum class Code : std::uint8_t {
    Ok = 0, NotLeader = 1, NotEligible = 2, StaleParty = 3,
    StaleTarget = 4, TargetNotAllowed = 5, RateLimited = 6
};
struct Request {
    std::uint16_t version = kVersion;
    std::uint32_t requestId = 0;
    std::uint64_t episode = 0, partyRef = 0, generation = 0, viewSerial = 0;
    std::uint64_t targetCharRef = 0, targetMemberEpoch = 0, targetPresenceSeq = 0;
    std::uint32_t targetAlias = 0;
};
struct Result {
    std::uint16_t version = kVersion;
    std::uint32_t requestId = 0;
    Command command = Command::Kick;
    Code code = Code::Ok;
    std::uint64_t episode = 0, partyRef = 0, generation = 0, targetCharRef = 0;
};
inline bool Valid(const Request& value) noexcept
{
    // Context and target fields are opaque request values here, including zero
    // or high bits. The handler checks the current episode/authority and emits
    // the specified StaleParty/StaleTarget result; viewSerial is diagnostic.
    return value.version == kVersion && value.requestId;
}
inline bool Valid(const Result& value) noexcept
{
    return value.version == kVersion && value.requestId &&
        (value.command == Command::Kick || value.command == Command::Delegate) &&
        std::uint8_t(value.code) <= std::uint8_t(Code::RateLimited) &&
        value.episode;
}
namespace detail {
template<std::size_t Size>
inline void Put(std::array<std::uint8_t,Size>& bytes,std::size_t& at,std::uint64_t value,unsigned width) noexcept
{
    for (unsigned i = 0; i < width; ++i) bytes[at++] = std::uint8_t(value >> (i * 8));
}
inline std::uint64_t Get(const std::uint8_t* bytes,std::size_t& at,unsigned width) noexcept
{
    std::uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) value |= std::uint64_t(bytes[at++]) << (i * 8);
    return value;
}
}
inline bool EncodeRequest(const Request& value,RequestBytes& out) noexcept
{
    if (!Valid(value)) return false;
    RequestBytes bytes{}; std::size_t at = 0;
    detail::Put(bytes,at,value.version,2); detail::Put(bytes,at,value.requestId,4);
    detail::Put(bytes,at,value.episode,8); detail::Put(bytes,at,value.partyRef,8);
    detail::Put(bytes,at,value.generation,8); detail::Put(bytes,at,value.viewSerial,8);
    detail::Put(bytes,at,value.targetCharRef,8); detail::Put(bytes,at,value.targetMemberEpoch,8);
    detail::Put(bytes,at,value.targetPresenceSeq,8); detail::Put(bytes,at,value.targetAlias,4);
    out = bytes; return true;
}
inline bool DecodeRequest(const void* data,std::size_t size,Request& out) noexcept
{
    if (!data || size != kRequestSize) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(data); std::size_t at = 0; Request value;
    value.version = std::uint16_t(detail::Get(bytes,at,2));
    value.requestId = std::uint32_t(detail::Get(bytes,at,4));
    value.episode = detail::Get(bytes,at,8); value.partyRef = detail::Get(bytes,at,8);
    value.generation = detail::Get(bytes,at,8); value.viewSerial = detail::Get(bytes,at,8);
    value.targetCharRef = detail::Get(bytes,at,8); value.targetMemberEpoch = detail::Get(bytes,at,8);
    value.targetPresenceSeq = detail::Get(bytes,at,8); value.targetAlias = std::uint32_t(detail::Get(bytes,at,4));
    if (!Valid(value)) return false;
    out = value; return true;
}
inline bool EncodeResult(const Result& value,ResultBytes& out) noexcept
{
    if (!Valid(value)) return false;
    ResultBytes bytes{}; std::size_t at = 0;
    detail::Put(bytes,at,value.version,2); detail::Put(bytes,at,value.requestId,4);
    detail::Put(bytes,at,std::uint8_t(value.command),1); detail::Put(bytes,at,std::uint8_t(value.code),1);
    detail::Put(bytes,at,value.episode,8); detail::Put(bytes,at,value.partyRef,8);
    detail::Put(bytes,at,value.generation,8); detail::Put(bytes,at,value.targetCharRef,8);
    out = bytes; return true;
}
inline bool DecodeResult(const void* data,std::size_t size,Result& out) noexcept
{
    if (!data || size != kResultSize) return false;
    const auto* bytes = static_cast<const std::uint8_t*>(data); std::size_t at = 0; Result value;
    value.version = std::uint16_t(detail::Get(bytes,at,2));
    value.requestId = std::uint32_t(detail::Get(bytes,at,4));
    value.command = Command(detail::Get(bytes,at,1)); value.code = Code(detail::Get(bytes,at,1));
    value.episode = detail::Get(bytes,at,8); value.partyRef = detail::Get(bytes,at,8);
    value.generation = detail::Get(bytes,at,8); value.targetCharRef = detail::Get(bytes,at,8);
    if (!Valid(value)) return false;
    out = value; return true;
}
} // namespace PartyCommandV2Wire
