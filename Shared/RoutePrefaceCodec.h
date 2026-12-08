#pragma once
// Credential-free route selection, not account authentication.
// Fixed records; no player packet IDs, sockets, clocks or allocation.
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace mmo::services::route_preface {
inline constexpr std::size_t RequestBytes = 32, ResultBytes = 12;
inline constexpr uint16_t Version = 1;
inline constexpr uint64_t MaxDatabaseId = UINT64_C(0x7fffffffffffffff);
inline constexpr uint64_t MaxMapId = 65535;
inline constexpr uint32_t MaxRetryAfterMs = 60000;
inline constexpr std::array<uint8_t,4> RequestMagic{{'M','M','R','G'}};
inline constexpr std::array<uint8_t,4> ResultMagic{{'M','M','R','R'}};
using RequestRecord = std::array<uint8_t,RequestBytes>;
using ResultRecord = std::array<uint8_t,ResultBytes>;

// All fields deliberately stay uint64_t at the API boundary, like ControlRegion.
// Encode rejects map >65535 BEFORE narrowing to its uint32_t wire field.
struct Selection {
    uint64_t world = 0,map = 0,region = 0;
};
enum class Status : uint16_t {
    Ok = 0, RetryLater = 1, Unavailable = 2, Refused = 3,
    Overloaded = 4, InvalidRequest = 5
};
struct Result {
    Status status = Status::InvalidRequest;
    uint32_t retryAfterMs = 0;
};
enum class DecodeState { Incomplete,Invalid,Ready };
template<class T> struct Prefix {
    DecodeState state = DecodeState::Incomplete;
    std::size_t consumed = 0;
    std::optional<T> value;
};

inline bool Valid(const Selection& value) noexcept
{
    return value.world && value.world <= MaxDatabaseId && value.map && value.map <= MaxMapId &&
        value.region && value.region <= MaxDatabaseId;
}
inline bool Valid(const Result& value) noexcept
{
    if (value.retryAfterMs > MaxRetryAfterMs) return false;
    switch (value.status) {
    case Status::Ok: case Status::Refused: case Status::InvalidRequest:
        return value.retryAfterMs == 0;
    case Status::RetryLater: case Status::Overloaded:
        return value.retryAfterMs != 0;
    case Status::Unavailable:
        return true; // zero means no server-suggested delay, not permission to spin
    default: return false;
    }
}
namespace detail {
template<class T,std::size_t N> inline void Put(std::array<uint8_t,N>& bytes,std::size_t offset,T value) noexcept
{
    static_assert(std::is_unsigned<T>::value && sizeof(T) <= sizeof(uint64_t),"unsigned wire number");
    for (std::size_t index = 0; index < sizeof(T); ++index)
        bytes[offset+index] = uint8_t(uint64_t(value)>>(index*8));
}
template<class T> inline T Get(const uint8_t* bytes,std::size_t offset) noexcept
{
    static_assert(std::is_unsigned<T>::value && sizeof(T) <= sizeof(uint64_t),"unsigned wire number");
    uint64_t value = 0;
    for (std::size_t index = 0; index < sizeof(T); ++index)
        value |= uint64_t(bytes[offset+index])<<(index*8);
    return T(value);
}
inline bool HeaderPrefix(const uint8_t* bytes,std::size_t size,const std::array<uint8_t,4>& magic) noexcept
{
    for (std::size_t index = 0; index < magic.size() && index < size; ++index)
        if (bytes[index] != magic[index]) return false;
    if (size > 4 && bytes[4] != uint8_t(Version)) return false;
    return size <= 5 || bytes[5] == 0;
}
} // namespace detail

// On failure the output record is unchanged. No host-endian POD copies.
inline bool EncodeRequest(const Selection& value,RequestRecord& output) noexcept
{
    if (!Valid(value)) return false;
    RequestRecord bytes{};
    for (std::size_t index = 0; index < RequestMagic.size(); ++index) bytes[index] = RequestMagic[index];
    detail::Put(bytes,4,Version);
    detail::Put(bytes,8,value.world);
    detail::Put(bytes,16,uint32_t(value.map));
    detail::Put(bytes,20,value.region);
    output = bytes; return true;
}
inline bool EncodeResult(const Result& value,ResultRecord& output) noexcept
{
    if (!Valid(value)) return false;
    ResultRecord bytes{};
    for (std::size_t index = 0; index < ResultMagic.size(); ++index) bytes[index] = ResultMagic[index];
    detail::Put(bytes,4,Version);
    detail::Put(bytes,6,uint16_t(value.status));
    detail::Put(bytes,8,value.retryAfterMs);
    output = bytes; return true;
}

// Stream contract: Ready consumes exactly32/12 bytes, even with a coalesced
// following player login/frame. Incomplete/Invalid consumes0 and has no value.
// The caller owns buffering, one original absolute deadline, connection quota,
// deployment allowlist, Registry/RouteOpen admission and all account auth.
inline Prefix<Selection> DecodeRequestPrefix(const void* input,std::size_t size) noexcept
{
    if (!input && size) return {DecodeState::Invalid,0,std::nullopt};
    const auto* bytes = static_cast<const uint8_t*>(input);
    if (!detail::HeaderPrefix(bytes,size,RequestMagic)) return {DecodeState::Invalid,0,std::nullopt};
    for (const std::size_t index : {std::size_t{6},std::size_t{7},std::size_t{28},std::size_t{29},std::size_t{30},std::size_t{31}})
        if (index < size && bytes[index]) return {DecodeState::Invalid,0,std::nullopt};
    if (size < RequestBytes) return {};
    const Selection value{detail::Get<uint64_t>(bytes,8),detail::Get<uint32_t>(bytes,16),detail::Get<uint64_t>(bytes,20)};
    if (!Valid(value)) return {DecodeState::Invalid,0,std::nullopt};
    return {DecodeState::Ready,RequestBytes,value};
}
inline Prefix<Result> DecodeResultPrefix(const void* input,std::size_t size) noexcept
{
    if (!input && size) return {DecodeState::Invalid,0,std::nullopt};
    const auto* bytes = static_cast<const uint8_t*>(input);
    if (!detail::HeaderPrefix(bytes,size,ResultMagic)) return {DecodeState::Invalid,0,std::nullopt};
    if (size < ResultBytes) return {};
    const Result value{Status(detail::Get<uint16_t>(bytes,6)),detail::Get<uint32_t>(bytes,8)};
    if (!Valid(value)) return {DecodeState::Invalid,0,std::nullopt};
    return {DecodeState::Ready,ResultBytes,value};
}
// Exact records reject both truncation and trailing bytes. Output unchanged on
// failure; use the prefix APIs for network streams that may contain more data.
inline bool DecodeRequestExact(const void* bytes,std::size_t size,Selection& output) noexcept
{
    if (size != RequestBytes) return false;
    const auto decoded = DecodeRequestPrefix(bytes,size);
    if (decoded.state != DecodeState::Ready) return false;
    output = *decoded.value; return true;
}
inline bool DecodeResultExact(const void* bytes,std::size_t size,Result& output) noexcept
{
    if (size != ResultBytes) return false;
    const auto decoded = DecodeResultPrefix(bytes,size);
    if (decoded.state != DecodeState::Ready) return false;
    output = *decoded.value; return true;
}
} // namespace mmo::services::route_preface
