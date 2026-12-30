#pragma once

#include "DevelopmentFeatureProfile.h"
#include "PacketValidation.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

// Opt-in local receive syntax only. This helper changes no transport defaults.
// The ordered application dispatcher must separately enforce accepted Hello,
// current connection identity and the central capability conflict latch.
namespace DevelopmentFeatureFraming {
inline PacketValidation::FrameStatus InspectClientPacket(
    const char* bytes, std::size_t available, PacketHeader& header,
    DevelopmentFeatureProfile::Profile profile, std::uint32_t localBuild)
{
    using Status = PacketValidation::FrameStatus;
    // Header output follows the legacy parser: partial headers leave it alone;
    // complete headers are copied even if their type/size/body is rejected.
    if (!bytes && available != 0) return Status::Invalid;
    if (available < sizeof(PacketHeader)) return Status::Incomplete;
    std::memcpy(&header, bytes, sizeof(header));
    const auto opcode = static_cast<std::uint16_t>(header.type);
    if (opcode == ClientFeatureCapabilities::kOpcode || opcode == ServerProbeWire::kPongOpcode) {
        // Reject the header before waiting for any attacker-selected body.
        if (!DevelopmentFeatureProfile::AllowsClientFrame(profile, localBuild, opcode, header.size))
            return Status::Invalid;
        if (available - sizeof(PacketHeader) < header.size) return Status::Incomplete;
        // All exact-length bodies reach ordered handlers, including invalid
        // cap versions/masks and invalid pong nonces. Inspecting those here
        // would bypass the shared application conflict/error policy.
        return Status::Ready;
    }
    return PacketValidation::InspectClientPacket(bytes, available, header);
}
} // namespace DevelopmentFeatureFraming
