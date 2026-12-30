#pragma once
// Server receive framing shared by BOTH player transports (Asio and Legacy).
// Profile Disabled (default): exactly the legacy PacketValidation::InspectClientPacket, byte for byte.
// Profile DevelopmentFeaturesV1 (net.dev_features_v1.enabled): the explicit allowlist of
// Shared/DevelopmentFeatureFraming.h is added on top: C2S 55 exactly 5 B and C2S 59 exactly 12 B, header-time
// size check, no body inspection (an exact-5 B cap55 with a bad version / unknown bit must reach the central
// FeatureCapsLatch, which soft-disables; the framer never disconnects it). The contiguous opcode ceiling is NOT
// raised. Syntax only: accepted-Hello / connection / latch / world authorization happen in GameServer's ordered
// game-thread dispatch.
#include <DevelopmentFeatureFraming.h>
#include <DevelopmentFeatureProfile.h>
#include <PacketValidation.h>

#include <cstddef>
#include <cstring>

namespace mmo::net {

inline PacketValidation::FrameStatus InspectIngress(const char* bytes, std::size_t available, PacketHeader& header,
                                                    DevelopmentFeatureProfile::Profile profile)
{
    if (profile == DevelopmentFeatureProfile::Profile::Disabled)
        return PacketValidation::InspectClientPacket(bytes, available, header);
#ifdef RTTDISP_MUTANT_FRAMER_ANY_SIZE
    // Mutant: admits 55 / 59 with any body size (must be caught by the transport tests).
    if (available >= sizeof(PacketHeader))
    {
        std::memcpy(&header, bytes, sizeof(header));
        const auto op = static_cast<std::uint16_t>(header.type);
        if (op == ClientFeatureCapabilities::kOpcode || op == ServerProbeWire::kPongOpcode)
            return available - sizeof(PacketHeader) < header.size ? PacketValidation::FrameStatus::Incomplete
                                                                  : PacketValidation::FrameStatus::Ready;
    }
#endif
    return DevelopmentFeatureFraming::InspectClientPacket(bytes, available, header, profile,
                                                          DevelopmentFeatureProfile::kClientBuild);
}

} // namespace mmo::net
