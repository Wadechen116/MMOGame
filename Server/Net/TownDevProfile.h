#pragma once
// DevelopmentTownV1 (lane twire 2026-12-30; docs/design/town-services-wire-v1.md). Owner: Claude.
// A SEPARATE local opt-in profile: identity = exact Hello tuple (protocol 1, build 5). Default Disabled
// (--net-dev-town-v1 turns it on). Receive syntax admitted on top of the legacy framer: C2S 81/13 B, 82/21 B, 83/30 B,
// 84/35 B only. C2S 80 (capabilities) and the reserved 85..95 stay outside this lane (unknown-opcode path).
// Syntax only: the accepted-Hello / world / NPC range / dialog context / dedupe authorization happen in GameServer's
// ordered dispatch (Server/Town/TownWireService). Shared/TownFeatureProfile.h is Codex's identity; this wraps it.
#include <TownFeatureProfile.h>

#include <cstddef>
#include <cstdint>

namespace TownDevProfile {
using Profile = TownFeatureProfile::Profile;
inline constexpr std::uint32_t kClientBuild = TownFeatureProfile::kClientBuild;
inline constexpr std::uint32_t kReleaseProtocolVersion = TownFeatureProfile::kReleaseProtocolVersion;
static_assert(kClientBuild == 5 && kReleaseProtocolVersion == 1, "DevelopmentTownV1 pins (protocol 1, build 5)");

constexpr bool Enabled(Profile p) noexcept { return TownFeatureProfile::LocalEnabled(p, kClientBuild); }
constexpr bool SessionAccepted(Profile p, std::uint32_t acceptedProtocol, std::uint32_t acceptedBuild) noexcept
{
    return TownFeatureProfile::SessionAccepted(p, kClientBuild, acceptedProtocol, acceptedBuild);
}
constexpr bool OwnsClientOpcode(Profile p, std::uint16_t opcode) noexcept
{
    return Enabled(p) && opcode >= TownServicesWire::kInteractOpcode && opcode <= TownServicesWire::kSellOpcode;
}
// Exact direction, opcode and body size (81..84 only).
constexpr bool AllowsClientFrame(Profile p, std::uint16_t opcode, std::size_t bodySize) noexcept
{
    return OwnsClientOpcode(p, opcode) &&
        TownFeatureProfile::AllowsClientFrame(p, kClientBuild, opcode, bodySize);
}
}  // namespace TownDevProfile
