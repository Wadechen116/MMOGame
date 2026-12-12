#pragma once
#include <cstdint>

// Packet capability only; importing this header does not change the server's
// default required client build or the client's published release identity.
namespace HitEventReleaseRules {
inline constexpr uint32_t kBuildId = 2;

// Pass the build recorded after a successful ClientHello. A claimed build,
// server configuration, or an absent Hello must not enable this opcode.
// Build 1 framing rejects opcode 1049; future builds require explicit review.
inline constexpr bool SupportsHitEvents(uint32_t acceptedClientBuild)
{ return acceptedClientBuild == kBuildId; }
} // namespace HitEventReleaseRules
