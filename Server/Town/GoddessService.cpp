// Lane comp 2026-12-31. See GoddessService.h.
#include "GoddessService.h"

#include "../World/NpcRegistry.h"

#include <iterator>

namespace mmo::town {

const char* GoddessResultText(GoddessResult r)
{
    switch (r) {
    case GoddessResult::Ok: return "ok";
    case GoddessResult::UnknownNpc: return "unknown npc";
    case GoddessResult::NotGoddess: return "npc is not a goddess";
    case GoddessResult::WrongMap: return "wrong map";
    case GoddessResult::OutOfRange: return "out of range";
    case GoddessResult::BadPosition: return "bad position";
    case GoddessResult::Dead: return "dead (no resurrection)";
    case GoddessResult::InCombat: return "in combat";
    case GoddessResult::OnCooldown: return "on cooldown";
    case GoddessResult::NothingToRestore: return "nothing to restore";
    case GoddessResult::NotEnoughGold: return "not enough gold";
    case GoddessResult::BadState: return "bad state";
    }
    return "?";
}

GoddessOutcome GoddessService::Bless(const world::NpcRegistry& npcs, std::uint32_t npcId, const GoddessSubject& s,
                                     std::uint64_t nowMs)
{
    GoddessOutcome o;
    o.hp = s.hp; o.mp = s.mp; o.ailments = s.ailments;
    auto refuse = [&](GoddessResult r) { o.result = r; return o; };
    if (!s.characterId || s.hpMax <= 0 || s.mpMax < 0 || s.hp < 0 || s.mp < 0 || s.hp > s.hpMax || s.mp > s.mpMax ||
        s.gold < 0)
        return refuse(GoddessResult::BadState);
    const world::NpcDef* def = npcs.ById(npcId);
    if (!def) return refuse(GoddessResult::UnknownNpc);
    if (def->kind != world::NpcKind::Goddess) return refuse(GoddessResult::NotGoddess);
    switch (npcs.Check(s.x, s.y, s.map, npcId)) {
    case world::InteractResult::Ok: break;
    case world::InteractResult::WrongMap: return refuse(GoddessResult::WrongMap);
    case world::InteractResult::OutOfRange: return refuse(GoddessResult::OutOfRange);
    case world::InteractResult::BadPosition: return refuse(GoddessResult::BadPosition);
    default: return refuse(GoddessResult::UnknownNpc);
    }
    if (!s.alive || s.hp == 0) return refuse(GoddessResult::Dead);
    if (s.aggroed) { o.retryAtMs = nowMs + kGoddessCombatLockMs; return refuse(GoddessResult::InCombat); }
    if (s.hadCombat && nowMs < s.lastCombatMs + kGoddessCombatLockMs) {
        o.retryAtMs = s.lastCombatMs + kGoddessCombatLockMs;
        return refuse(GoddessResult::InCombat);
    }
    auto it = lastUse_.find(s.characterId);
    if (it != lastUse_.end() && nowMs < it->second + kGoddessCooldownMs) {
        o.retryAtMs = it->second + kGoddessCooldownMs;
        return refuse(GoddessResult::OnCooldown);
    }
    const std::uint32_t cleared = s.ailments & kGoddessCleansableAilments;
    if (s.hp == s.hpMax && s.mp == s.mpMax && cleared == 0) return refuse(GoddessResult::NothingToRestore);
    if (s.gold < kGoddessGoldCost) return refuse(GoddessResult::NotEnoughGold);
    if (it == lastUse_.end() && lastUse_.size() >= kGoddessMaxTracked) {
        // Bounded: drop entries whose cooldown already elapsed; if still full, refuse rather than grow.
        for (auto e = lastUse_.begin(); e != lastUse_.end();)
            e = nowMs >= e->second + kGoddessCooldownMs ? lastUse_.erase(e) : std::next(e);
        if (lastUse_.size() >= kGoddessMaxTracked) return refuse(GoddessResult::OnCooldown);
    }
    lastUse_[s.characterId] = nowMs;
    o.result = GoddessResult::Ok;
    o.hp = s.hpMax;
    o.mp = s.mpMax;
    o.cleared = cleared;
    o.ailments = s.ailments & ~kGoddessCleansableAilments;
    o.goldCost = kGoddessGoldCost;
    return o;
}

}  // namespace mmo::town
