#pragma once

#include "Protocol.h"
#include "ChatTextRules.h"
#include <cstddef>
#include <cstring>
#include <string_view>

// Syntax only. Membership, capability, target/session identity, request ordering
// and authorization must still be checked against authoritative Core state.
namespace PartyRules {
inline constexpr uint16_t LegacyVersion = 1;
inline constexpr uint16_t Version = 2;
inline constexpr uint16_t LootVersion = 3;
inline constexpr uint8_t VitalsFull = 1;
inline constexpr uint8_t ShieldAvailable = 1;
inline constexpr uint8_t MaxMembers = 7;
inline constexpr uint32_t MaxInviteTtlMs = 600000;

template<std::size_t N> inline bool Name(const char (&value)[N])
{
    const auto* end = static_cast<const char*>(std::memchr(value, '\0', N));
    if (!end || end == value) return false;
    const auto length = std::size_t(end - value);
    if (!ChatTextRules::Valid(std::string_view(value, length))) return false;
    for (std::size_t i = length + 1; i < N; ++i) if (value[i] != '\0') return false;
    return true;
}

inline bool SupportedVersion(uint16_t version) { return version == LegacyVersion || version == Version || version == LootVersion; }
inline bool SupportsVitals(uint16_t version) { return version == Version || version == LootVersion; }
inline bool SupportsLoot(uint16_t version) { return version == LootVersion; }
inline bool Valid(const C2S_PartyCapabilities& p) { return SupportedVersion(p.version); }
inline bool Valid(const C2S_PartyInvite& p) { return p.requestId && p.targetAlias; }
inline bool Valid(const C2S_PartyRespond& p) { return p.requestId && p.inviteId && p.accept <= 1; }
inline bool Valid(const C2S_PartyLeave& p) { return p.requestId && p.expectedPartyId; }
inline bool Valid(const C2S_PartyKick& p) { return p.requestId && p.expectedPartyId && p.targetAlias; }
inline bool Valid(const C2S_PartySync& p) { return p.requestId != 0; }
inline bool Valid(const C2S_PartyCreate& p) { return p.requestId && p.expectedPartyId == 0; }
inline bool Valid(const C2S_PartyDelegate& p) { return p.requestId && p.expectedPartyId && p.targetAlias; }
inline bool Valid(const C2S_PartyLootMode& p)
{ return p.requestId && p.expectedPartyId && p.mode <= uint8_t(PartyLootMode::Random); }
inline bool Valid(const S2C_PartyLootMode& p)
{ return p.mode <= uint8_t(PartyLootMode::Random) && (p.partyId || p.mode == uint8_t(PartyLootMode::Basic)); }
inline bool Valid(const S2C_PartyLootMode& p, uint16_t version)
{ return SupportsLoot(version) && Valid(p); }

inline bool Valid(const S2C_PartyReady& p)
{
    return SupportedVersion(p.version) && p.maxMembers == MaxMembers &&
        p.inviteTtlMs && p.inviteTtlMs <= MaxInviteTtlMs;
}
inline bool Valid(const S2C_PartyResult& p)
{
    if (!p.requestId || p.operation < uint8_t(PartyOperation::Invite) ||
        p.operation > uint8_t(PartyOperation::LootMode) ||
        p.result > uint8_t(PartyResultCode::AlreadyInParty)) return false;
    const auto op = static_cast<PartyOperation>(p.operation);
    if (op == PartyOperation::Respond) return p.inviteId != 0;
    if (op == PartyOperation::Invite && p.result == uint8_t(PartyResultCode::Ok))
        return p.inviteId && p.partyId;
    return p.inviteId == 0;
}
inline bool Valid(const S2C_PartyResult& p, uint16_t version)
{
    return SupportedVersion(version) && Valid(p) &&
        (p.operation != uint8_t(PartyOperation::LootMode) || SupportsLoot(version));
}
inline bool Valid(const S2C_PartyInvite& p)
{
    return p.inviteId && p.inviterAlias && p.partyId && Name(p.inviterName) &&
        p.expiresInMs && p.expiresInMs <= MaxInviteTtlMs;
}
// Ready TTL is session-specific; a consumer validates an invite against that
// advertised value as well as the protocol-wide upper bound.
inline bool Valid(const S2C_PartyInvite& p, uint32_t advertisedTtlMs)
{
    return advertisedTtlMs && advertisedTtlMs <= MaxInviteTtlMs &&
        Valid(p) && p.expiresInMs <= advertisedTtlMs;
}
inline bool Valid(const PartyMember& p) { return p.alias && Name(p.name); }
inline bool Empty(const PartyMember& p)
{
    if (p.alias) return false;
    for (const char byte : p.name) if (byte != '\0') return false;
    return true;
}
inline bool Valid(const S2C_PartySnapshot& p)
{
    if (p.memberCount > MaxMembers || p.reason > uint8_t(PartySnapshotReason::Disbanded) ||
        (p.reason == uint8_t(PartySnapshotReason::Sync) && p.subjectAlias)) return false;
    if (p.memberCount == 0) {
        if (p.partyId || p.leaderAlias) return false;
    } else if (!p.partyId || !p.leaderAlias || p.leaderAlias != p.members[0].alias) return false;
    for (std::size_t i = 0; i < MaxMembers; ++i) {
        if (i >= p.memberCount) {
            if (!Empty(p.members[i])) return false;
            continue;
        }
        if (!Valid(p.members[i])) return false;
        for (std::size_t j = 0; j < i; ++j) if (p.members[i].alias == p.members[j].alias) return false;
    }
    return true;
}
inline bool Valid(const S2C_PartyInviteClosed& p)
{
    return p.inviteId && p.reason <= uint8_t(PartyInviteCloseReason::Offline);
}
inline bool Valid(const PartyMemberVitals& p)
{
    if (!p.alias || p.hpMax <= 0 || p.hp < 0 || p.hp > p.hpMax || (p.fields & ~ShieldAvailable)) return false;
    if (!(p.fields & ShieldAvailable)) return p.shield == 0 && p.shieldMax == 0;
    return p.shieldMax > 0 && p.shield >= 0 && p.shield <= p.shieldMax;
}
inline bool Empty(const PartyMemberVitals& p)
{
    return !p.alias && !p.hp && !p.hpMax && !p.shield && !p.shieldMax && !p.fields;
}
inline bool Valid(const S2C_PartyMemberVitals& p)
{
    if ((p.flags & ~VitalsFull) || p.count > MaxMembers) return false;
    if (!p.count) {
        if (p.partyId || p.flags != VitalsFull) return false;
    } else if (!p.partyId) return false;
    for (std::size_t i = 0; i < MaxMembers; ++i) {
        if (i >= p.count) {
            if (!Empty(p.members[i])) return false;
        } else {
            if (!Valid(p.members[i])) return false;
            for (std::size_t j = 0; j < i; ++j) if (p.members[i].alias == p.members[j].alias) return false;
        }
    }
    return true;
}
} // namespace PartyRules
