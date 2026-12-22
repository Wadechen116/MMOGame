#pragma once
// Mode A (LocalRoster) death-time award collector. PURE: no I/O, no clock, no RNG, no GameServer state.
// The caller (game thread, at OnMonsterKilled) freezes the killer's map-local PartyCore roster into
// MemberSnapshot values (the killer alone if partyless) and the kill context; this computes who is
// eligible and what each one would receive. It grants nothing (DESIGN-v2 §1, §2, 使用者決定 2026-12-22).
//   Eligible : same map, alive, online, inside the inclusive 18-tile circle around the DEATH position
//              (WorldViewRules::kMinimapRadiusTiles; server x/y are world tiles, TILE_SIZE is client-only).
//              Reuses PartyExperienceRules::FilterEligible (the approved filter).
//   EXP      : LevelDifferenceExpRules::ComposeApproved(baseExp, N, monsterLevel, memberLevel) per member,
//              floored once, min 1 when baseExp > 0.
//   Gold     : gold / N each; the first gold % N members by CharId get +1. N == 0 => the killer gets all gold
//              (user decision 2026-12-22) and no EXP. Solo == N=1 == the legacy single award.
#include "LevelDifferenceExpRules.h"
#include "PartyExperienceRules.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mmo::core::partyaward {

using CharId = int64_t;

struct KillContext {
    CharId killer = 0;
    int64_t monsterLevel = 1;
    int64_t baseExp = 0;   // PendingKill.exp (CheckedV15ExpToI64(monster.expReward))
    uint32_t gold = 0;     // MonsterEntity.goldReward
    uint32_t mapId = 0;
    double x = 0, y = 0;   // death position, world tiles
};

struct MemberSnapshot {
    CharId id = 0;
    int64_t level = 1;
    bool alive = false;
    bool online = false;
    uint32_t mapId = 0;
    double x = 0, y = 0;
};

enum class Status {
    Ok,             // N >= 1, entries hold the frozen eligible list
    EmptyEligible,  // legal roster, nobody eligible: entries = {killer, exp 0, all gold}
    InvalidRoster,  // bad/duplicate id, >7 members, killer missing, bad geometry
    InvalidExp      // ComposeApproved refused (bad level / overflow / negative base)
};

struct Entry {
    CharId id = 0;
    int64_t exp = 0;
    uint32_t gold = 0;
};

struct Result {
    Status status = Status::InvalidRoster;
    std::size_t n = 0;           // frozen eligible count (0..7)
    std::vector<Entry> entries;  // sorted by CharId ascending
    explicit operator bool() const { return status == Status::Ok || status == Status::EmptyEligible; }
};

inline Result Collect(const KillContext& kill, const std::vector<MemberSnapshot>& roster)
{
    namespace pe = PartyExperienceRules;
    Result out;
    if (kill.killer <= 0) return out;
    bool killerListed = false;
    std::vector<pe::MemberSnapshot> snap;
    snap.reserve(roster.size());
    for (const MemberSnapshot& m : roster) {
        if (m.id == kill.killer) killerListed = true;
        pe::MemberSnapshot s;
        s.characterId = m.id;
        s.mapId = m.mapId;
        s.online = m.online;
        s.alive = m.alive;
        s.x = m.x;
        s.y = m.y;
        snap.push_back(s);
    }
    if (!killerListed) return out;
    pe::KillSnapshot ks;
    ks.mapId = kill.mapId;
    ks.x = kill.x;
    ks.y = kill.y;
    const pe::Eligibility el = pe::FilterEligible(ks, snap);
    if (el.status != pe::Status::Ok) return out;

    if (el.memberCount == 0) {
        out.status = Status::EmptyEligible;
        out.entries.push_back({ kill.killer, 0, kill.gold });
        return out;
    }
    const std::size_t n = el.memberCount;
    const uint32_t share = kill.gold / static_cast<uint32_t>(n);
    const uint32_t extra = kill.gold % static_cast<uint32_t>(n);
    for (std::size_t i = 0; i < n; ++i) {
        const CharId id = el.ids[i];
        int64_t level = 0;
        for (const MemberSnapshot& m : roster)
            if (m.id == id) { level = m.level; break; }
        const auto award = LevelDifferenceExpRules::ComposeApproved(kill.baseExp, n, kill.monsterLevel, level);
        if (!award) { Result bad; bad.status = Status::InvalidExp; return bad; }
        out.entries.push_back({ id, award.experience, share + (i < extra ? 1u : 0u) });
    }
    out.n = n;
    out.status = Status::Ok;
    return out;
}

} // namespace mmo::core::partyaward
