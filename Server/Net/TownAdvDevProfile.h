#pragma once
// Lane server6 (2026-12-31): DevelopmentTownV2 (Shared/TownAdvancedProfile.h, Codex identity; docs/design/
// town-advanced-wire-v2.md). Default Disabled; --net-dev-town-v2 turns it on (requires --net-dev-town-v1). Identity =
// exact Hello tuple (protocol 1, build 6). Receive syntax added on top of the legacy + V1 town framer: C2S 85/21 B,
// 86/27 B, 87/25 B, 88/25 B only (81..84 stay with TownDevProfile, same V1 sizes). Syntax only: accepted-Hello /
// character / dialog context / ownership happen in GameServer's ordered dispatch (Server/Town/TownAdvancedService).
#include <TownAdvancedProfile.h>

#include <cstddef>
#include <cstdint>

namespace TownAdvDevProfile {
using Profile = TownAdvancedProfile::Profile;
inline constexpr std::uint32_t kClientBuild = TownAdvancedProfile::kClientBuild;
inline constexpr std::uint32_t kReleaseProtocolVersion = TownAdvancedProfile::kReleaseProtocolVersion;
static_assert(kClientBuild == 6 && kReleaseProtocolVersion == 1, "DevelopmentTownV2 pins (protocol 1, build 6)");

constexpr bool Enabled(Profile p) noexcept { return TownAdvancedProfile::LocalEnabled(p, kClientBuild); }
constexpr bool SessionAccepted(Profile p, std::uint32_t acceptedProtocol, std::uint32_t acceptedBuild) noexcept
{
    return TownAdvancedProfile::SessionAccepted(p, kClientBuild, acceptedProtocol, acceptedBuild);
}
constexpr bool OwnsClientOpcode(Profile p, std::uint16_t opcode) noexcept
{
    return Enabled(p) && opcode >= TownAdvancedWire::kGoddessRestoreOpcode && opcode <= TownAdvancedWire::kPetDismissOpcode;
}
constexpr bool AllowsClientFrame(Profile p, std::uint16_t opcode, std::size_t bodySize) noexcept
{
    return OwnsClientOpcode(p, opcode) && TownAdvancedProfile::AllowsClientFrame(p, kClientBuild, opcode, bodySize);
}
constexpr bool AllowsServerFrame(Profile p, std::uint16_t opcode, std::size_t bodySize) noexcept
{
    return TownAdvancedProfile::AllowsServerFrame(p, kClientBuild, opcode, bodySize);
}
}  // namespace TownAdvDevProfile
