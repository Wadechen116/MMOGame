#pragma once
// DevelopmentDungeonV1 (lane dadmit 2026-12-30; docs/design/dungeon-wire.md rev4 §2 gate 3). Owner: Claude.
// A SEPARATE local opt-in profile from DevelopmentFeaturesV1 (Shared/DevelopmentFeatureProfile.h, Codex-owned):
// identity = exact Hello tuple (protocol 1, build 4). Default Disabled (--net-dev-dungeon-v1 turns it on).
// Receive syntax admitted on top of the legacy framer: C2S 55 exactly 5 B (caps55: the DungeonV1 latch bit) and
// C2S 56 exactly 24 B (dungeon admission). C2S 57/58/64 and C2S 59 stay outside this profile. Syntax only: the
// accepted-Hello / connection / caps latch / catalog / entrance authorization happen in GameServer's ordered dispatch.
#include "DungeonWireCodec.h"
#include <ClientFeatureCapabilities.h>

#include <cstddef>
#include <cstdint>

namespace DungeonDevProfile {
enum class Profile : std::uint8_t { Disabled = 0, DevelopmentDungeonV1 = 1 };
inline constexpr std::uint32_t kClientBuild = 4;
inline constexpr std::uint32_t kReleaseProtocolVersion = 1;
static_assert(DungeonWire::kEnterOpcode == 56 && DungeonWire::kEnterSize == 24, "DevelopmentDungeonV1 pins C2S 56/24B");
static_assert(ClientFeatureCapabilities::kOpcode == 55 && ClientFeatureCapabilities::kBodySize == 5,
              "DevelopmentDungeonV1 pins C2S 55/5B");

constexpr bool Enabled(Profile p) noexcept { return p == Profile::DevelopmentDungeonV1; }

// Pass only the protocol/build recorded after a successful Hello. Exact tuple, never build >=.
constexpr bool SessionAccepted(Profile p, std::uint32_t acceptedProtocol, std::uint32_t acceptedBuild) noexcept
{
    return Enabled(p) && acceptedProtocol == kReleaseProtocolVersion && acceptedBuild == kClientBuild;
}

// True when the opcode belongs to this profile (the framer then decides by size alone).
constexpr bool OwnsClientOpcode(Profile p, std::uint16_t opcode) noexcept
{
    return Enabled(p) && (opcode == ClientFeatureCapabilities::kOpcode || opcode == DungeonWire::kEnterOpcode);
}

// Exact direction, opcode and body size.
constexpr bool AllowsClientFrame(Profile p, std::uint16_t opcode, std::size_t bodySize) noexcept
{
    return Enabled(p) &&
        ((opcode == ClientFeatureCapabilities::kOpcode && bodySize == ClientFeatureCapabilities::kBodySize) ||
         (opcode == DungeonWire::kEnterOpcode && bodySize == DungeonWire::kEnterSize));
}
}  // namespace DungeonDevProfile
