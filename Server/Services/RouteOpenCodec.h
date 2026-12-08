#pragma once

#include "ControlCodec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace mmo::services {

inline constexpr uint16_t RouteOpenVersion = 1;
inline constexpr uint16_t RouteOpenAssuranceVersion = 2;
inline constexpr uint8_t RouteOpenFrontendTlsFlag = 1;
inline constexpr std::size_t RouteOpenRequestBytes = 96;
inline constexpr std::size_t RouteOpenReplyBytes = 104;
using RouteOpenRequestRecord = std::array<uint8_t, RouteOpenRequestBytes>;
using RouteOpenReplyRecord = std::array<uint8_t, RouteOpenReplyBytes>;

struct RouteOpenRequest {
    uint64_t gatewayNode = 0, gatewayBoot = 0;
    uint64_t ownerNode = 0, ownerBoot = 0;
    ControlRegion region;
    uint64_t ownerEpoch = 0;
    uint64_t nonceHi = 0, nonceLo = 0;
    // Appended defaults preserve existing aggregate callsites and v1 bytes.
    uint16_t version = RouteOpenVersion;
    // v2: the authenticated Gateway completed TLS1.2+ on THIS exact routed
    // player connection. Not client authentication, a player flag, or authority
    // created by this codec. v1 carries no such assurance and MUST remain false.
    bool frontendTls = false;
};

enum class RouteOpenStatus : uint16_t { Ok = 0, Refused = 1, NotOwner = 2, Unavailable = 3 };
struct RouteOpenReply {
    RouteOpenRequest request;
    RouteOpenStatus status = RouteOpenStatus::Refused;
};

// Syntax and exact binding only. Certificates authenticate node IDs; a trusted
// authority snapshot must additionally admit the requested boot/region/epoch.
// Neither this codec nor a matching successful reply creates that authority.
inline bool ValidRouteOpenRequest(const RouteOpenRequest& request)
{
    constexpr uint64_t maxBoot = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    return (request.version == RouteOpenVersion || request.version == RouteOpenAssuranceVersion) &&
        (!request.frontendTls || request.version == RouteOpenAssuranceVersion) &&
        request.gatewayNode && request.gatewayBoot && request.gatewayBoot <= maxBoot &&
        request.ownerNode && request.ownerBoot && request.ownerBoot <= maxBoot &&
        control_codec_detail::ValidRegion(request.region) && request.ownerEpoch &&
        (request.nonceHi | request.nonceLo) != 0;
}

inline bool SameRouteOpenRequest(const RouteOpenRequest& a, const RouteOpenRequest& b)
{
    return a.version == b.version && a.frontendTls == b.frontendTls &&
        a.gatewayNode == b.gatewayNode && a.gatewayBoot == b.gatewayBoot &&
        a.ownerNode == b.ownerNode && a.ownerBoot == b.ownerBoot &&
        a.region.world == b.region.world && a.region.map == b.region.map &&
        a.region.region == b.region.region && a.ownerEpoch == b.ownerEpoch &&
        a.nonceHi == b.nonceHi && a.nonceLo == b.nonceLo;
}

inline bool MatchesRouteOpenReply(const RouteOpenRequest& expected, const RouteOpenReply& reply)
{
    return reply.status == RouteOpenStatus::Ok && ValidRouteOpenRequest(expected) &&
        ValidRouteOpenRequest(reply.request) && SameRouteOpenRequest(expected, reply.request);
}

namespace route_open_detail {
template <typename UInt>
inline UInt ReadLe(const uint8_t* data, std::size_t offset)
{
    uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
        value |= static_cast<uint64_t>(data[offset + i]) << (8 * i);
    return static_cast<UInt>(value);
}

template <typename UInt>
inline void WriteLe(uint8_t* data, std::size_t offset, UInt value)
{
    const uint64_t wide = value;
    for (std::size_t i = 0; i < sizeof(UInt); ++i)
        data[offset + i] = static_cast<uint8_t>((wide >> (8 * i)) & 0xffu);
}

inline bool Zero(const uint8_t* data, std::size_t begin, std::size_t end)
{
    for (std::size_t i = begin; i < end; ++i)
        if (data[i] != 0) return false;
    return true;
}

inline bool ValidStatus(RouteOpenStatus status)
{
    return static_cast<uint16_t>(status) <= static_cast<uint16_t>(RouteOpenStatus::Unavailable);
}

inline bool ValidVersion(uint16_t version)
{ return version == RouteOpenVersion || version == RouteOpenAssuranceVersion; }

inline bool ValidFlags(uint16_t version, uint8_t flags)
{
    return version == RouteOpenVersion ? flags == 0 :
        version == RouteOpenAssuranceVersion && (flags & ~RouteOpenFrontendTlsFlag) == 0;
}

inline void Header(uint8_t* data, uint8_t kind, uint16_t size, uint16_t version)
{
    data[0] = 'M'; data[1] = 'M'; data[2] = 'O'; data[3] = kind;
    WriteLe<uint16_t>(data, 4, version);
    WriteLe<uint16_t>(data, 6, size);
}

inline bool HeaderMatches(const uint8_t* data, uint8_t kind, uint16_t size)
{
    return data[0] == 'M' && data[1] == 'M' && data[2] == 'O' && data[3] == kind &&
        ValidVersion(ReadLe<uint16_t>(data, 4)) && ReadLe<uint16_t>(data, 6) == size;
}

inline void WriteRequest(uint8_t* data, const RouteOpenRequest& request)
{
    WriteLe<uint64_t>(data, 16, request.gatewayNode);
    WriteLe<uint64_t>(data, 24, request.gatewayBoot);
    WriteLe<uint64_t>(data, 32, request.ownerNode);
    WriteLe<uint64_t>(data, 40, request.ownerBoot);
    WriteLe<uint64_t>(data, 48, request.region.world);
    WriteLe<uint64_t>(data, 56, request.region.map);
    WriteLe<uint64_t>(data, 64, request.region.region);
    WriteLe<uint64_t>(data, 72, request.ownerEpoch);
    WriteLe<uint64_t>(data, 80, request.nonceHi);
    WriteLe<uint64_t>(data, 88, request.nonceLo);
}

inline RouteOpenRequest ReadRequest(const uint8_t* data)
{
    return {ReadLe<uint64_t>(data, 16), ReadLe<uint64_t>(data, 24),
        ReadLe<uint64_t>(data, 32), ReadLe<uint64_t>(data, 40),
        {ReadLe<uint64_t>(data, 48), ReadLe<uint64_t>(data, 56), ReadLe<uint64_t>(data, 64)},
        ReadLe<uint64_t>(data, 72), ReadLe<uint64_t>(data, 80), ReadLe<uint64_t>(data, 88)};
}
} // namespace route_open_detail

inline RouteOpenRequestRecord EncodeRouteOpenRequest(const RouteOpenRequest& request)
{
    if (!ValidRouteOpenRequest(request))
        throw std::invalid_argument("route open: invalid request binding");
    RouteOpenRequestRecord output{};
    route_open_detail::Header(output.data(), 'R', static_cast<uint16_t>(output.size()), request.version);
    output[8] = request.frontendTls ? RouteOpenFrontendTlsFlag : 0;
    route_open_detail::WriteRequest(output.data(), request);
    return output;
}

inline RouteOpenReplyRecord EncodeRouteOpenReply(const RouteOpenReply& reply)
{
    if (!ValidRouteOpenRequest(reply.request) || !route_open_detail::ValidStatus(reply.status))
        throw std::invalid_argument("route open: invalid reply binding or status");
    RouteOpenReplyRecord output{};
    route_open_detail::Header(output.data(), 'A', static_cast<uint16_t>(output.size()), reply.request.version);
    route_open_detail::WriteLe<uint16_t>(output.data(), 8, static_cast<uint16_t>(reply.status));
    output[10] = reply.request.frontendTls ? RouteOpenFrontendTlsFlag : 0;
    route_open_detail::WriteRequest(output.data(), reply.request);
    return output;
}

// Exact bounded records: no allocation, incremental buffer, player payload
// consumption or state mutation on failure. Callers read exactly the record's
// known byte count and retain following TLS bytes for the player stream.
inline bool DecodeRouteOpenRequest(const uint8_t* data, std::size_t size, RouteOpenRequest& output)
{
    if (!data || size != RouteOpenRequestBytes ||
        !route_open_detail::HeaderMatches(data, 'R', static_cast<uint16_t>(RouteOpenRequestBytes)) ||
        !route_open_detail::ValidFlags(route_open_detail::ReadLe<uint16_t>(data, 4), data[8]) ||
        !route_open_detail::Zero(data, 9, 16)) return false;
    RouteOpenRequest candidate = route_open_detail::ReadRequest(data);
    candidate.version = route_open_detail::ReadLe<uint16_t>(data, 4);
    candidate.frontendTls = (data[8] & RouteOpenFrontendTlsFlag) != 0;
    if (!ValidRouteOpenRequest(candidate)) return false;
    output = candidate;
    return true;
}

inline bool DecodeRouteOpenReply(const uint8_t* data, std::size_t size, RouteOpenReply& output)
{
    if (!data || size != RouteOpenReplyBytes ||
        !route_open_detail::HeaderMatches(data, 'A', static_cast<uint16_t>(RouteOpenReplyBytes)) ||
        !route_open_detail::ValidFlags(route_open_detail::ReadLe<uint16_t>(data, 4), data[10]) ||
        !route_open_detail::Zero(data, 11, 16) || !route_open_detail::Zero(data, 96, 104)) return false;
    RouteOpenReply candidate{route_open_detail::ReadRequest(data),
        static_cast<RouteOpenStatus>(route_open_detail::ReadLe<uint16_t>(data, 8))};
    candidate.request.version = route_open_detail::ReadLe<uint16_t>(data, 4);
    candidate.request.frontendTls = (data[10] & RouteOpenFrontendTlsFlag) != 0;
    if (!ValidRouteOpenRequest(candidate.request) || !route_open_detail::ValidStatus(candidate.status)) return false;
    output = candidate;
    return true;
}

inline bool DecodeRouteOpenRequest(const RouteOpenRequestRecord& data, RouteOpenRequest& output)
{
    return DecodeRouteOpenRequest(data.data(), data.size(), output);
}

inline bool DecodeRouteOpenReply(const RouteOpenReplyRecord& data, RouteOpenReply& output)
{
    return DecodeRouteOpenReply(data.data(), data.size(), output);
}

} // namespace mmo::services
