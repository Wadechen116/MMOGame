#pragma once

#include "ClientFeatureCapabilities.h"
#include "ServerProbeWire.h"
#include <cstddef>
#include <cstdint>

// Explicit local opt-in for the immutable DevelopmentFeaturesV1 identity.
// This header changes no published/default build or framing policy. Its frame
// predicates describe EXTRA syntax only; callers retain legacy packet rules.
// Successful Hello, account/world eligibility and the central capability latch
// remain separate authorization requirements. No Party R57 profile is included.
namespace DevelopmentFeatureProfile {
enum class Profile : std::uint8_t { Disabled = 0, DevelopmentFeaturesV1 = 1 };
inline constexpr std::uint32_t kClientBuild = 3;
inline constexpr std::uint32_t kReleaseProtocolVersion = 1;
static_assert(ClientFeatureCapabilities::kBodyVersion == 1 &&
              ClientFeatureCapabilities::kKnownFeatureBits == 3 &&
              ClientFeatureCapabilities::kBodySize == 5,
              "DevelopmentFeaturesV1 pins cap55 version1/knownmask3/5B");
static_assert(ServerProbeWire::kBodySize == 12, "DevelopmentFeaturesV1 pins 12B probes");
static_assert(ClientFeatureCapabilities::kOpcode == 55 && ServerProbeWire::kPongOpcode == 59 &&
              ServerProbeWire::kPingOpcode == 1060, "DevelopmentFeaturesV1 pins exact directional opcodes");

constexpr bool LocalEnabled(Profile profile, std::uint32_t localBuild) noexcept
{
    return profile == Profile::DevelopmentFeaturesV1 && localBuild == kClientBuild;
}

// Pass only the protocol/build recorded after successful Hello acceptance.
// This function compares an exact tuple; it cannot authenticate that evidence.
constexpr bool SessionAccepted(Profile profile, std::uint32_t localBuild,
                               std::uint32_t acceptedProtocol, std::uint32_t acceptedBuild) noexcept
{
    return LocalEnabled(profile, localBuild) && acceptedProtocol == kReleaseProtocolVersion &&
        acceptedBuild == kClientBuild;
}

// Exact direction, opcode and body size. A declared DungeonV1 bit in cap55
// does not add any dungeon packet to this deliberately narrow allowlist.
constexpr bool AllowsClientFrame(Profile profile, std::uint32_t localBuild,
                                 std::uint16_t opcode, std::size_t bodySize) noexcept
{
    return LocalEnabled(profile, localBuild) &&
        ((opcode == ClientFeatureCapabilities::kOpcode && bodySize == ClientFeatureCapabilities::kBodySize) ||
         (opcode == ServerProbeWire::kPongOpcode && bodySize == ServerProbeWire::kBodySize));
}

constexpr bool AllowsServerFrame(Profile profile, std::uint32_t localBuild,
                                 std::uint16_t opcode, std::size_t bodySize) noexcept
{
    return LocalEnabled(profile, localBuild) && opcode == ServerProbeWire::kPingOpcode &&
        bodySize == ServerProbeWire::kBodySize;
}
} // namespace DevelopmentFeatureProfile
