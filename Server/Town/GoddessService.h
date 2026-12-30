#pragma once
// Lane comp 2026-12-31: Blessing Goddess (祝福女神) service. Pure server-side policy, NO wire (service bit / opcode
// still to be reserved by Codex). The server alone decides and applies the restore; a client never supplies HP/MP.
//
// User-approved scope: restores HP, MP and cleansable status ailments. Does NOT resurrect, does NOT remove buffs
// (positive effects are not even an input), does NOT clear cooldowns, combat locks or mount state.
// Every number below is a PROPOSAL (tunable), not approved balance.
#include <cstdint>
#include <unordered_map>

namespace mmo::world { class NpcRegistry; }

namespace mmo::town {

// Ailment bits the server may hand in. Only bits inside kGoddessCleansableAilments are ever cleared.
enum GoddessAilment : std::uint32_t {
    kAilmentPoison = 1u << 0, kAilmentBleed = 1u << 1, kAilmentBurn = 1u << 2, kAilmentSlow = 1u << 3,
    kAilmentStun = 1u << 4, kAilmentSilence = 1u << 5, kAilmentWeaken = 1u << 6,
    kAilmentCurse = 1u << 7,  // PROPOSAL: NOT cleansable (reserved for quest / boss mechanics)
};
constexpr std::uint32_t kGoddessCleansableAilments = kAilmentPoison | kAilmentBleed | kAilmentBurn | kAilmentSlow |
                                                     kAilmentStun | kAilmentSilence | kAilmentWeaken;  // PROPOSAL

constexpr std::uint64_t kGoddessCooldownMs = 30000;   // PROPOSAL: one blessing per character per 30 s
constexpr std::uint64_t kGoddessCombatLockMs = 5000;  // PROPOSAL: = MOUNT_COMBAT_LOCK_MS (no blessing within 5 s of combat)
constexpr std::int64_t kGoddessGoldCost = 0;          // PROPOSAL: free (safe town comfort service); cooldown is the limit
constexpr std::size_t kGoddessMaxTracked = 65536;     // bounded cooldown table

enum class GoddessResult : std::uint8_t {
    Ok, UnknownNpc, NotGoddess, WrongMap, OutOfRange, BadPosition, Dead, InCombat, OnCooldown, NothingToRestore,
    NotEnoughGold, BadState
};
const char* GoddessResultText(GoddessResult r);

// Authoritative character state, read by the caller from its own server-side records.
struct GoddessSubject {
    std::uint64_t characterId = 0;
    std::uint32_t map = 0;
    float x = 0, y = 0;
    bool alive = true;
    bool aggroed = false;               // any monster currently targets this character
    bool hadCombat = false;
    std::uint64_t lastCombatMs = 0;     // last attack dealt / damage taken / skill used
    std::int32_t hp = 0, hpMax = 0, mp = 0, mpMax = 0;
    std::uint32_t ailments = 0;
    std::int64_t gold = 0;
};

struct GoddessOutcome {
    GoddessResult result = GoddessResult::BadState;
    std::int32_t hp = 0, mp = 0;        // new values (== input on refusal)
    std::uint32_t ailments = 0;         // new mask (non-cleansable bits always kept)
    std::uint32_t cleared = 0;
    std::int64_t goldCost = 0;          // caller charges it in the same transaction that applies the restore
    std::uint64_t retryAtMs = 0;        // OnCooldown / InCombat: earliest retry time
};

// Refusal order (first match wins): NPC/range -> Dead -> InCombat -> OnCooldown -> NothingToRestore -> NotEnoughGold.
// Dead is refused (no resurrection). InCombat = aggroed, or hadCombat && now < lastCombatMs + kGoddessCombatLockMs.
// A refusal never starts the cooldown; only Ok does.
class GoddessService {
public:
    GoddessOutcome Bless(const world::NpcRegistry& npcs, std::uint32_t npcId, const GoddessSubject& s,
                         std::uint64_t nowMs);
    void Forget(std::uint64_t characterId) { lastUse_.erase(characterId); }  // logout
    std::size_t Tracked() const { return lastUse_.size(); }

private:
    std::unordered_map<std::uint64_t, std::uint64_t> lastUse_;
};

}  // namespace mmo::town
