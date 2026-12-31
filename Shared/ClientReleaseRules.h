#pragma once
#include "Protocol.h"
#include "HitEventReleaseRules.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace ClientReleaseRules {
// The compatibility gate. Change once per incompatible player-protocol release.
inline constexpr uint32_t kReleaseProtocolVersion = 1;
// The existing Root development client keeps Build2. The owner integration
// export defaults to Build1 and enables this define only on client targets.
#ifndef MMO_CLIENT_BUILD_ID
#define MMO_CLIENT_BUILD_ID 2
#endif
static_assert(MMO_CLIENT_BUILD_ID > 0, "client build must be nonzero");
inline constexpr uint32_t kClientBuildId = MMO_CLIENT_BUILD_ID;
// Development successor: build-1 framing rejects the new opcode.
inline constexpr uint32_t kHitEventBuildId = HitEventReleaseRules::kBuildId;
inline constexpr bool SupportsHitEvents(uint32_t acceptedClientBuild)
{ return HitEventReleaseRules::SupportsHitEvents(acceptedClientBuild); }
inline constexpr uint32_t kHelloMagic = 0x314f4d4d; // little-endian bytes "MMO1"
inline constexpr uint16_t kPartyVersion = 2;
inline constexpr uint16_t kMotionVersion = 1;
inline constexpr uint16_t kPortalVersion = 1;
inline constexpr uint16_t kSocialVersion = 1;
using HelloBytes = std::array<uint8_t,12>;
using ResultBytes = std::array<uint8_t,9>;

inline bool Valid(const C2S_ClientHello& value)
{ return value.magic == kHelloMagic && value.releaseProtocolVersion != 0 && value.clientBuild != 0; }
inline bool Valid(const S2C_HelloResult& value)
{ return value.result <= uint8_t(ClientHelloResultCode::Malformed) && value.serverReleaseProtocolVersion != 0 && value.requiredClientBuild != 0; }
inline C2S_ClientHello Hello(uint32_t buildId = kClientBuildId)
{ return {kHelloMagic,kReleaseProtocolVersion,buildId}; }
inline ClientHelloResultCode Classify(const C2S_ClientHello& value,uint32_t requiredClientBuild = kClientBuildId)
{
    if (!Valid(value) || !requiredClientBuild) return ClientHelloResultCode::Malformed;
    return value.releaseProtocolVersion == kReleaseProtocolVersion && value.clientBuild == requiredClientBuild ?
        ClientHelloResultCode::Ok : ClientHelloResultCode::UpdateRequired;
}
// Server configuration must supply a nonzero latest published build. A zero
// configuration produces an invalid result that EncodeResult refuses to emit.
inline S2C_HelloResult ResultFor(const C2S_ClientHello& value,uint32_t requiredClientBuild = kClientBuildId)
{ return {uint8_t(Classify(value,requiredClientBuild)),kReleaseProtocolVersion,requiredClientBuild}; }
inline bool Pinned(const C2S_PartyCapabilities& value) { return value.version == kPartyVersion; }
inline bool Pinned(const C2S_MotionCapabilities& value) { return value.version == kMotionVersion; }
inline bool Pinned(const C2S_PortalCapabilities& value) { return value.version == kPortalVersion; }
inline bool Pinned(const C2S_SocialCapabilities& value) { return value.version == kSocialVersion; }

namespace detail {
inline uint32_t Read32(const uint8_t* bytes)
{
    return uint32_t(bytes[0]) | (uint32_t(bytes[1]) << 8) |
        (uint32_t(bytes[2]) << 16) | (uint32_t(bytes[3]) << 24);
}
inline void Write32(uint8_t* bytes,uint32_t value)
{
    for (unsigned i=0;i<4;++i) bytes[i]=uint8_t((value>>(8*i))&255u);
}
}
// A length-valid malformed hello must reach the server's typed refusal path.
// Therefore DecodeHello only decodes framing; Classify checks magic/version.
inline bool DecodeHello(const void* bytes,std::size_t size,C2S_ClientHello& out)
{
    out={};
    if (!bytes || size!=HelloBytes{}.size()) return false;
    const auto* data=static_cast<const uint8_t*>(bytes);
    out={detail::Read32(data),detail::Read32(data+4),detail::Read32(data+8)};
    return true;
}
inline bool EncodeHello(const C2S_ClientHello& value,HelloBytes& out)
{
    out={};
    if (!Valid(value)) return false;
    detail::Write32(out.data(),value.magic); detail::Write32(out.data()+4,value.releaseProtocolVersion);
    detail::Write32(out.data()+8,value.clientBuild); return true;
}
inline bool DecodeResult(const void* bytes,std::size_t size,S2C_HelloResult& out)
{
    out={};
    if (!bytes || size!=ResultBytes{}.size()) return false;
    const auto* data=static_cast<const uint8_t*>(bytes);
    out={data[0],detail::Read32(data+1),detail::Read32(data+5)}; return Valid(out);
}
inline bool EncodeResult(const S2C_HelloResult& value,ResultBytes& out)
{
    out={};
    if (!Valid(value)) return false;
    out[0]=value.result; detail::Write32(out.data()+1,value.serverReleaseProtocolVersion);
    detail::Write32(out.data()+5,value.requiredClientBuild); return true;
}
} // namespace ClientReleaseRules
