#pragma once
// GuildCache: game-thread guild cache maintenance on top of GameData's GuildManager/PlayerManager (owner: Claude).
// Header-only and network-free so it can be unit-tested without sockets (tests/persistence/guild_reconcile_tests.cpp).
// GameServer sends the packets; everything that decides who is a member and who receives guild traffic lives here.
#include "GameData.h"
#include "GuildReconcile.h"
#include "PersistenceService.h"

#include <Protocol.h>

#include <cstdint>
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
    case PacketType::C2S_UseItem:
    case PacketType::C2S_EquipItem:
    case PacketType::C2S_PickupItem:
    case PacketType::C2S_GuildCreate:
    case PacketType::C2S_GuildJoin:
    case PacketType::C2S_GuildLeave:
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
