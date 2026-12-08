#pragma once

#include "Protocol.h"
#include <cmath>
#include <cstddef>
#include <limits>

namespace PortalRules {
inline constexpr uint16_t Version = 1;
inline constexpr uint32_t MaxTicketLifetimeMs = 600000,MaxRetryAfterMs = 60000;
inline bool NonzeroBytes(const void* data,std::size_t size)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    if (!bytes) return false;
    for (std::size_t index = 0; index < size; ++index) if (bytes[index]) return true;
    return false;
}
template<std::size_t N> inline bool Nonzero(const uint8_t (&bytes)[N])
{
    return NonzeroBytes(bytes,N);
}
inline bool Destination(uint64_t world,uint32_t map,uint64_t region)
{
    constexpr auto maximum = uint64_t((std::numeric_limits<int64_t>::max)());
    return world && world <= maximum && map && map <= 65535 && region && region <= maximum;
}
inline bool Valid(const C2S_UsePortal& p) { return p.portalId != 0; }
inline bool Valid(const C2S_ClaimTransfer& p) { return Nonzero(p.ticket) && Nonzero(p.attemptId); }
inline bool Valid(const C2S_PortalCapabilities& p) { return p.version == Version; }
inline bool Valid(const C2S_FinalizeTransfer& p) { return Nonzero(p.transferId) && Nonzero(p.attemptId); }
inline bool Valid(const S2C_MapTransfer& p)
{
    return p.version == Version && Nonzero(p.transferId) && Destination(p.world,p.map,p.region) &&
        Nonzero(p.ticket) && p.remainingMs && p.remainingMs <= MaxTicketLifetimeMs;
}
inline bool Valid(const S2C_WrongMapHint& p) { return Destination(p.world,p.map,p.region); }
inline bool Valid(const S2C_TransferResult& p)
{
    if (!Nonzero(p.attemptId) || p.status > uint16_t(TransferStatus::Refused)) return false;
    if (p.status <= uint16_t(TransferStatus::Complete))
        return Nonzero(p.transferId) && p.sessionId && !p.retryAfterMs;
    if (p.sessionId) return false;
    if (p.status == uint16_t(TransferStatus::RetryLater))
        return p.retryAfterMs && p.retryAfterMs <= MaxRetryAfterMs;
    return !p.retryAfterMs;
}
inline bool Valid(const S2C_PlayerRespawn& p)
{
    return p.playerId && std::isfinite(p.x) && std::isfinite(p.y) &&
        p.maxHp > 0 && p.hp > 0 && p.hp <= p.maxHp && p.maxMp >= 0 && p.mp >= 0 && p.mp <= p.maxMp;
}
} // namespace PortalRules
