#pragma once
// GuildCache: game-thread guild cache maintenance on top of GameData's GuildManager/PlayerManager (owner: Claude).
// Header-only and network-free so it can be unit-tested without sockets (tests/persistence/guild_reconcile_tests.cpp).
// GameServer sends the packets; everything that decides who is a member and who receives guild traffic lives here.
#include "GameData.h"
#include "GuildReconcile.h"
#include "PersistenceService.h"
#include "GuildKickRules.h"

#include <Protocol.h>

#include <cstdint>
#include <unordered_set>
#include <vector>

namespace mmo::core {

// Inputs refused while the character is held for an authoritative reload (economy, combat, items, guild).
// Movement and chat continue.
inline bool RefusedWhileReconciling(PacketType type)
{
    switch (type)
    {
    case PacketType::C2S_Attack:
    case PacketType::C2S_UseSkill:
    case PacketType::C2S_ActionV1:
    case PacketType::C2S_UseItem:
    case PacketType::C2S_EquipItem:
    case PacketType::C2S_PickupItem:
    case PacketType::C2S_GuildCreate:
    case PacketType::C2S_GuildJoin:
    case PacketType::C2S_GuildLeave:
    case PacketType::C2S_GuildSetRank:
    case PacketType::C2S_GuildTransferLeader:
    case PacketType::C2S_GuildKick:
        return true;
    default:
        return false;
    }
}

inline uint32_t OnlineSessionOf(int64_t characterDbId)
{
    uint32_t found = 0;
    PlayerManager::GetInstance().ForEachPlayer([&](uint32_t id, PlayerEntity& p) {
        if (p.characterCreated && p.characterDbId == characterDbId) found = id;
    });
    return found;
}

// Applies a definitive guild snapshot (guildError == Ok only) to the cache and to online players' guildId.
// Members of `rec` are detached from any other cached guild first (a character is in at most one guild).
// Returns the session ids of online members before the update (for notifications).
inline std::vector<uint32_t> SyncGuildCache(uint32_t guildId, bool exists, const persist::GuildRecord& rec)
{
    std::vector<uint32_t> before;
    if (Guild* old = GuildManager::GetInstance().GetGuild(guildId))
        for (auto& m : old->members)
            if (m.playerId) before.push_back(m.playerId);

    if (!exists)
    {
        GuildManager::GetInstance().Erase(guildId);
        PlayerManager::GetInstance().ForEachPlayer([&](uint32_t, PlayerEntity& p) {
            if (p.guildId == guildId) p.guildId = 0;
        });
        return before;
    }
    std::vector<GuildManager::CachedMember> members;
    uint32_t masterSession = 0;
    for (const auto& m : rec.members)
    {
        GuildManager::GetInstance().DetachCharacter(m.characterId, guildId);
        uint32_t sid = OnlineSessionOf(m.characterId);
        GuildRank rank = m.rank == persist::GuildRank::Leader ? GuildRank::Master :
                         m.rank == persist::GuildRank::Officer ? GuildRank::Officer : GuildRank::Member;
        if (rank == GuildRank::Master) masterSession = sid;
        members.push_back({ m.characterId, m.name, rank, sid });
    }
    GuildManager::GetInstance().Upsert(guildId, rec.name.c_str(), masterSession, members);
    PlayerManager::GetInstance().ForEachPlayer([&](uint32_t, PlayerEntity& p) {
        if (!p.characterCreated) return;
        bool member = false;
        for (const auto& m : rec.members) member = member || m.characterId == p.characterDbId;
        if (member) p.guildId = guildId;
        else if (p.guildId == guildId) p.guildId = 0;
    });
    return before;
}

// ---- Guild administration (C2S_GuildSetRank / C2S_GuildTransferLeader) ----
// Game-thread precheck from the cache. The wire id is an ONLINE session id: it is resolved here, once, to the
// target's durable characterDbId, which is what the persistence request carries (never re-resolved later).
// The DAL re-authorizes in its transaction; this only refuses obviously invalid requests early.
enum class GuildAdminCheck { Ok, NotInGuild, NotLeader, InvalidRank, Self, TargetOffline, TargetNotMember };

struct GuildAdminTarget {
    GuildAdminCheck check = GuildAdminCheck::Ok;
    uint32_t guildId = 0;
    int64_t targetCharacter = 0;
};

inline GuildAdminTarget PrecheckGuildAdmin(const PlayerEntity& actor, uint32_t targetSession, bool transfer, uint8_t rank)
{
    GuildAdminTarget r;
    r.guildId = actor.guildId;
    Guild* guild = actor.guildId ? GuildManager::GetInstance().GetGuild(actor.guildId) : nullptr;
    if (!guild) { r.check = GuildAdminCheck::NotInGuild; return r; }
    bool leader = false;
    for (const auto& m : guild->members)
        if (m.characterDbId == actor.characterDbId && m.rank == GuildRank::Master) leader = true;
    if (!leader) { r.check = GuildAdminCheck::NotLeader; return r; }
    if (!transfer && rank != 0 && rank != 1) { r.check = GuildAdminCheck::InvalidRank; return r; }
    PlayerEntity* target = PlayerManager::GetInstance().GetPlayer(targetSession);
    if (!target || !target->characterCreated || target->characterDbId == 0) { r.check = GuildAdminCheck::TargetOffline; return r; }
    if (target->characterDbId == actor.characterDbId) { r.check = GuildAdminCheck::Self; return r; }
    bool member = false;
    for (const auto& m : guild->members)
        if (m.characterDbId == target->characterDbId) member = true;
    if (!member || target->guildId != actor.guildId) { r.check = GuildAdminCheck::TargetNotMember; return r; }
    r.targetCharacter = target->characterDbId;
    return r;
}

inline const char* GuildAdminCheckMessage(GuildAdminCheck c)
{
    switch (c) {
    case GuildAdminCheck::NotInGuild: return "Not in a guild";
    case GuildAdminCheck::NotLeader: return "Only the guild leader can do that";
    case GuildAdminCheck::InvalidRank: return "Invalid rank";
    case GuildAdminCheck::Self: return "Cannot target yourself";
    case GuildAdminCheck::TargetOffline: return "Target is not online";
    case GuildAdminCheck::TargetNotMember: return "Target is not in your guild";
    default: return "";
    }
}

// Definitive DAL refusals of a guild admin request (lease loss is handled separately: 410 + disconnect).
inline const char* GuildAdminErrorMessage(persist::Error e)
{
    switch (e) {
    case persist::Error::NotAuthorized: return "Only the guild leader can do that";
    case persist::Error::NotInGuild: return "Target is not in your guild";
    case persist::Error::NotFound: return "Guild not found";
    case persist::Error::InvalidInput: return "Invalid rank";
    default: return "Server error";
    }
}

// ---- Guild kick (C2S_GuildKick) ----
// Game-thread precheck from the cache, same shape as PrecheckGuildAdmin: the wire id is an ONLINE session id (an
// offline member cannot be addressed until the protocol carries DB ids), resolved here once to its characterDbId.
// The rank rule is persist::GuildKickDecision on the cached ranks; the DAL re-decides on the durable ranks in-tx.
enum class GuildKickCheck { Ok, NotInGuild, NoPermission, Self, TargetOffline, TargetNotMember, TargetOutranks };

struct GuildKickTarget {
    GuildKickCheck check = GuildKickCheck::Ok;
    uint32_t guildId = 0;
    int64_t targetCharacter = 0;
};

inline int PersistRankOf(GuildRank r)
{
    return r == GuildRank::Master ? int(persist::GuildRank::Leader) :
           r == GuildRank::Officer ? int(persist::GuildRank::Officer) : int(persist::GuildRank::Member);
}

inline GuildKickTarget PrecheckGuildKick(const PlayerEntity& actor, uint32_t targetSession)
{
    GuildKickTarget r;
    r.guildId = actor.guildId;
    Guild* guild = actor.guildId ? GuildManager::GetInstance().GetGuild(actor.guildId) : nullptr;
    if (!guild) { r.check = GuildKickCheck::NotInGuild; return r; }
    int actorRank = -1;
    for (const auto& m : guild->members)
        if (m.characterDbId == actor.characterDbId) actorRank = PersistRankOf(m.rank);
    if (actorRank < 0) { r.check = GuildKickCheck::NotInGuild; return r; }
    if (actorRank != int(persist::GuildRank::Officer) && actorRank != int(persist::GuildRank::Leader))
    { r.check = GuildKickCheck::NoPermission; return r; }
    PlayerEntity* target = PlayerManager::GetInstance().GetPlayer(targetSession);
    if (!target || !target->characterCreated || target->characterDbId == 0) { r.check = GuildKickCheck::TargetOffline; return r; }
    if (target->characterDbId == actor.characterDbId) { r.check = GuildKickCheck::Self; return r; }
    int targetRank = -1;
    for (const auto& m : guild->members)
        if (m.characterDbId == target->characterDbId) targetRank = PersistRankOf(m.rank);
    if (targetRank < 0 || target->guildId != actor.guildId) { r.check = GuildKickCheck::TargetNotMember; return r; }
    if (persist::GuildKickDecision(actorRank, targetRank, false) != persist::Error::Ok)
    { r.check = GuildKickCheck::TargetOutranks; return r; }
    r.targetCharacter = target->characterDbId;
    return r;
}

inline const char* GuildKickCheckMessage(GuildKickCheck c)
{
    switch (c) {
    case GuildKickCheck::NotInGuild: return "Not in a guild";
    case GuildKickCheck::NoPermission: return "Only the guild leader or an officer can kick";
    case GuildKickCheck::Self: return "Cannot kick yourself";
    case GuildKickCheck::TargetOffline: return "Target is not online";
    case GuildKickCheck::TargetNotMember: return "Target is not in your guild";
    case GuildKickCheck::TargetOutranks: return "You cannot kick a member of equal or higher rank";
    default: return "";
    }
}

// Definitive DAL refusals of a kick (lease loss is handled separately: 410 + disconnect).
inline const char* GuildKickErrorMessage(persist::Error e)
{
    switch (e) {
    case persist::Error::NotAuthorized: return "You cannot kick that member";
    case persist::Error::NotInGuild: return "Target is not in your guild";
    case persist::Error::NotFound: return "Guild not found";
    default: return "Server error";
    }
}

// One guild admin request in flight per actor character (no request id on the wire: serialize, refuse with Busy).
class GuildAdminInflight {
public:
    bool TryBegin(int64_t character) { return set_.insert(character).second; }
    void End(int64_t character) { set_.erase(character); }
    bool Busy(int64_t character) const { return set_.count(character) != 0; }
private:
    std::unordered_set<int64_t> set_;
};

struct ReloadedGuildChange
{
    uint32_t oldGuildId = 0;           // player.guildId before the reload
    uint32_t newGuildId = 0;           // authoritative guild (0 = none)
    std::vector<uint32_t> leftGuilds;  // cached guilds the character was removed from
};

// Applies the guild part of an applicable reload (ReloadApplicable(rep) must be true): first removes the
// character's member/session binding from every other cached guild, then applies the authoritative guild (or
// none). Guild chat and member updates computed afterwards see only the corrected cache.
inline ReloadedGuildChange ApplyReloadedGuildCache(PlayerEntity& player, const persist::Reply& rep)
{
    ReloadedGuildChange c;
    c.oldGuildId = player.guildId;
    c.newGuildId = ReloadedGuildId(rep);
    c.leftGuilds = GuildManager::GetInstance().DetachCharacter(player.characterDbId, c.newGuildId);
    if (c.newGuildId != 0)
        SyncGuildCache(c.newGuildId, true, rep.guild);  // sets player.guildId and binds its session
    else
        player.guildId = 0;
    return c;
}

} // namespace mmo::core
