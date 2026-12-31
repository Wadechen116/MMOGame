#pragma once
// Server receive framing shared by BOTH player transports (Asio and Legacy).
// Profile Disabled (default): exactly the legacy PacketValidation::InspectClientPacket, byte for byte.
// Profile DevelopmentFeaturesV1 (net.dev_features_v1.enabled): the explicit allowlist of
// Shared/DevelopmentFeatureFraming.h is added on top: C2S 55 exactly 5 B and C2S 59 exactly 12 B, header-time
// size check, no body inspection (an exact-5 B cap55 with a bad version / unknown bit must reach the central
// FeatureCapsLatch, which soft-disables; the framer never disconnects it). The contiguous opcode ceiling is NOT
// raised. Syntax only: accepted-Hello / connection / latch / world authorization happen in GameServer's ordered
// game-thread dispatch.
#include "../Net/DungeonDevProfile.h"  // DevelopmentDungeonV1 (lane dadmit, default Disabled)
#include "../Net/TownDevProfile.h"     // DevelopmentTownV1 (lane twire, default Disabled)
#include "../Net/TownAdvDevProfile.h"  // DevelopmentTownV2 (lane server6, default Disabled)
#include <DevelopmentFeatureFraming.h>
#include <DevelopmentFeatureProfile.h>
#include <PacketValidation.h>

#include <cstddef>
#include <cstring>

namespace mmo::net {

// DevelopmentDungeonV1 receive syntax (default Disabled = nothing changes): C2S 55 exactly 5 B and C2S 56 exactly
// 24 B, header-time size check, body never inspected here (version / requestId drops are the ordered dispatcher's).
// Any other size of those opcodes is Invalid (the connection closes, as for any malformed frame).
inline bool InspectDungeonIngress(const char* bytes, std::size_t available, PacketHeader& header,
                                  DungeonDevProfile::Profile dungeon, PacketValidation::FrameStatus& out)
{
    if (!DungeonDevProfile::Enabled(dungeon) || available < sizeof(PacketHeader) || !bytes) return false;
    PacketHeader h{};
    std::memcpy(&h, bytes, sizeof(h));
    const auto op = static_cast<std::uint16_t>(h.type);
    if (!DungeonDevProfile::OwnsClientOpcode(dungeon, op)) return false;
    header = h;
    if (!DungeonDevProfile::AllowsClientFrame(dungeon, op, h.size)) { out = PacketValidation::FrameStatus::Invalid; return true; }
    out = available - sizeof(PacketHeader) < h.size ? PacketValidation::FrameStatus::Incomplete
                                                    : PacketValidation::FrameStatus::Ready;
    return true;
}

// DevelopmentTownV1 receive syntax (default Disabled = nothing changes): C2S 81/13, 82/21, 83/30, 84/35 B exactly,
// header-time size check; any other size of those opcodes is Invalid (the connection closes).
inline bool InspectTownIngress(const char* bytes, std::size_t available, PacketHeader& header,
                               TownDevProfile::Profile town, PacketValidation::FrameStatus& out)
{
    if (!TownDevProfile::Enabled(town) || available < sizeof(PacketHeader) || !bytes) return false;
    PacketHeader h{};
    std::memcpy(&h, bytes, sizeof(h));
    const auto op = static_cast<std::uint16_t>(h.type);
    if (!TownDevProfile::OwnsClientOpcode(town, op)) return false;
    header = h;
#ifndef TWIRE_MUTANT_FRAMER_ANY_SIZE
    if (!TownDevProfile::AllowsClientFrame(town, op, h.size)) { out = PacketValidation::FrameStatus::Invalid; return true; }
#endif
    out = available - sizeof(PacketHeader) < h.size ? PacketValidation::FrameStatus::Incomplete
                                                    : PacketValidation::FrameStatus::Ready;
    return true;
}

// DevelopmentTownV2 receive syntax (lane server6; default Disabled = nothing changes): C2S 85/21, 86/27, 87/25, 88/25 B
// exactly; any other size of those opcodes is Invalid.
inline bool InspectTownAdvIngress(const char* bytes, std::size_t available, PacketHeader& header,
                                  TownAdvDevProfile::Profile adv, PacketValidation::FrameStatus& out)
{
    if (!TownAdvDevProfile::Enabled(adv) || available < sizeof(PacketHeader) || !bytes) return false;
    PacketHeader h{};
    std::memcpy(&h, bytes, sizeof(h));
    const auto op = static_cast<std::uint16_t>(h.type);
    if (!TownAdvDevProfile::OwnsClientOpcode(adv, op)) return false;
    header = h;
    if (!TownAdvDevProfile::AllowsClientFrame(adv, op, h.size)) { out = PacketValidation::FrameStatus::Invalid; return true; }
    out = available - sizeof(PacketHeader) < h.size ? PacketValidation::FrameStatus::Incomplete
                                                    : PacketValidation::FrameStatus::Ready;
    return true;
}

inline PacketValidation::FrameStatus InspectIngress(const char* bytes, std::size_t available, PacketHeader& header,
                                                    DevelopmentFeatureProfile::Profile profile,
                                                    DungeonDevProfile::Profile dungeon = DungeonDevProfile::Profile::Disabled,
                                                    TownDevProfile::Profile town = TownDevProfile::Profile::Disabled,
                                                    TownAdvDevProfile::Profile townAdv = TownAdvDevProfile::Profile::Disabled)
{
    // 85..88 belong to no other profile (lane server6).
    if (PacketValidation::FrameStatus as{}; InspectTownAdvIngress(bytes, available, header, townAdv, as)) return as;
    // 81..84 belong to no other profile.
    if (PacketValidation::FrameStatus ts{}; InspectTownIngress(bytes, available, header, town, ts)) return ts;
    // C2S 55 belongs to both profiles with the same exact 5 B rule, so the order between them changes nothing.
    if (PacketValidation::FrameStatus ds{}; InspectDungeonIngress(bytes, available, header, dungeon, ds)) return ds;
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
