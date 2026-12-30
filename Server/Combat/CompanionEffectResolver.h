#pragma once
// Lane comp 2026-12-31: server-authoritative companion effect resolution (mount species + summoned pet). Pure logic:
// time and RNG are injected, no I/O, NO wire, NOT wired into GameServer yet (hook functions below are for the
// GameServer lane to call). Design + ordering rules: docs/design/companion-effects-server.md.
//
// ORDERING (the key rule):
//   1. At the START of every combat action, take an EffectSnapshot of attacker and defender.
//   2. Attacker crit chance comes from the attacker snapshot, i.e. from BEFORE any dismount this same action causes.
//   3. Defender defense / block / dodge come from the defender snapshot at hit resolution; the dismount caused by
//      being hit is applied AFTER the hit has been resolved.
//   4. Once dismounted, the next action's snapshot has no mount bonus at all. Pet effects never depend on mounting.
// All caps are PROPOSALS (tunable), not approved balance.
#include "../Items/Companions.h"
#include "../Items/Mounts.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace mmo::combat::companion {

namespace ce = ::CompanionEffects;

// ---- caps (PROPOSALS). Chance caps apply to the TOTAL (base + companion), bonus caps to the companion part.
constexpr std::uint32_t kCapBlockBp = 4000;          // total block chance <= 40 %
constexpr std::uint32_t kCapDodgeBp = 4000;          // total dodge chance <= 40 %
constexpr std::uint32_t kCapCritBp = 5000;           // total critical chance <= 50 %
constexpr std::uint32_t kCapMagicProcBp = 2000;      // pet magic proc <= 20 % per landed hit
constexpr std::uint32_t kCapDefenseBonus = 5000;     // mount defense bonus (integer units)
constexpr std::uint32_t kCapArmorPenetration = 5000; // pet armor penetration (integer units)
constexpr std::uint32_t kCapRunSpeedBp = 10000;      // mount run speed bonus <= +100 %
constexpr float kMaxTotalMoveMul = 2.0f;             // = MountDef speedMul upper bound
constexpr std::uint32_t kCapLootBp = 10000;          // mount loot bonus <= +100 %
constexpr std::uint32_t kCapExperienceBp = 10000;    // pet XP bonus <= +100 %
constexpr std::uint32_t kCapHpPerSecond = 500;
constexpr std::uint32_t kCapAutoLootRadiusMilli = 8000;  // 8 tiles
constexpr std::uint32_t kCapAssistAttack = 5000;
constexpr std::uint32_t kCapAssistHeal = 5000;
constexpr std::uint64_t kRegenMaxStepMs = 5000;      // a stalled tick never grants more than 5 s of regen
constexpr std::uint64_t kPetAssistIntervalMs = 2000; // PROPOSAL
constexpr std::size_t kAutoLootMaxPerTick = 4;       // PROPOSAL

// Applies a cap (COMP_MUTANT_NO_CAP test build: returns v unchanged -> tests must FAIL).
std::uint32_t Cap(std::uint64_t v, std::uint32_t cap);

struct EffectSnapshot {
    bool mounted = false;
    std::uint32_t mountSpecies = 0;  // companion catalog id (0: none / plain mount with speed only)
    // Mount species effects (all zero unless mounted at snapshot time).
    std::uint32_t runSpeedBp = 0, defense = 0, blockBp = 0, dodgeBp = 0, critBp = 0, lootBp = 0, hpPerSecond = 0,
                  comboSkillId = 0;
    // Summoned pet effects (independent of mounting).
    std::uint32_t petCatalogId = 0;
    std::uint32_t autoLootRadiusMilli = 0, experienceBp = 0, assistAttack = 0, assistHeal = 0, armorPenetration = 0,
                  magicProcBp = 0, magicProcSkillId = 0;
};

// Raw catalog values (uncapped). summonedPet may be null.
EffectSnapshot TakeSnapshot(const items::companions::CompanionCatalog& cat, const items::MountState& mount,
                            const items::companions::PetRoster* pets, std::uint64_t nowMs);

// Injectable RNG: uniform integer in [0, 10000). Chance 0 never draws and never hits; >= 10000 never draws, always hits.
class ChanceRng {
public:
    virtual ~ChanceRng() = default;
    virtual std::uint32_t NextBp() = 0;
};
bool RollChance(ChanceRng& rng, std::uint32_t bp);

struct AttackerBase { std::uint32_t critBp = 0; std::uint32_t armorPenetration = 0; };
struct DefenderBase { std::uint32_t defense = 0; std::uint32_t blockBp = 0; std::uint32_t dodgeBp = 0; };

struct FinalModifiers {
    std::uint32_t critBp = 0, blockBp = 0, dodgeBp = 0;
    std::uint32_t defense = 0;            // defender total defense after attacker armor penetration (>= 0)
    std::uint32_t magicProcBp = 0, magicProcSkillId = 0;
};
FinalModifiers ComputeModifiers(const AttackerBase& ab, const EffectSnapshot& as, const DefenderBase& db,
                                const EffectSnapshot& ds);

struct HitOutcome {
    FinalModifiers mods;
    bool dodged = false, blocked = false, crit = false;
    std::uint32_t magicProcSkillId = 0;   // 0: no proc
};
// Roll order (fixed): dodge -> block -> crit -> magic proc. A dodged hit stops there; a blocked hit never crits
// (PROPOSAL); magic proc only on a hit that was not dodged.
HitOutcome ResolveHit(const FinalModifiers& m, ChanceRng& rng);

// One combatant as seen by a combat action. lastMountSku is bookkeeping only (the mutant build abuses it).
struct Combatant {
    items::MountState* mount = nullptr;
    const items::companions::PetRoster* pets = nullptr;
    AttackerBase attack;
    DefenderBase defend;
    std::uint32_t lastMountSku = 0;
};
// A full attack action with the ordering rules above: snapshot both -> resolve -> THEN attacker.OnAttack (dismount)
// -> THEN defender.OnDamaged if the hit was not dodged (a blocked hit still counts as being hit).
HitOutcome ResolveAttackAction(const items::companions::CompanionCatalog& cat, Combatant& attacker,
                               Combatant& defender, ChanceRng& rng, std::uint64_t nowMs);

// ---- tick hooks / pure helpers for GameServer (another lane wires them).
// Mount HP regen: whole HP per full second while mounted at tick time; carryMs keeps the sub-second remainder.
// Dead characters never regenerate. Returns the new HP (<= hpMax).
std::int32_t RegenTick(const EffectSnapshot& s, bool alive, std::int32_t hp, std::int32_t hpMax,
                       std::uint64_t elapsedMs, std::uint64_t& carryMs);
std::uint64_t ApplyExperienceBonus(std::uint64_t baseXp, const EffectSnapshot& s);   // saturating
std::uint32_t ApplyLootBonus(std::uint32_t dropChanceBp, const EffectSnapshot& s);  // result <= 10000
float CompanionMoveSpeed(float base, float mountSpeedMul, const EffectSnapshot& s); // total mul <= kMaxTotalMoveMul

struct DropView {
    std::uint64_t dropId = 0;
    float x = 0, y = 0;
    bool eligible = false;  // caller: loot-rule eligibility (party exclusive window), owner checks, inventory room
};
// Ids to auto-pick this tick: summoned pet with AutoLoot, eligible, within the capped radius; nearest first (tie: id),
// at most kAutoLootMaxPerTick. Never picks an ineligible drop.
std::vector<std::uint64_t> SelectAutoLoot(const EffectSnapshot& s, float px, float py,
                                          const std::vector<DropView>& drops);

struct PetAssist { std::uint32_t damage = 0; std::uint32_t heal = 0; };
// Every kPetAssistIntervalMs: assist attack when the owner has a hostile target; assist heal when HP < 50 %.
// nextAtMs is the per-character schedule (0 = fire on the first eligible tick).
PetAssist PetAssistTick(const EffectSnapshot& s, std::uint64_t nowMs, std::uint64_t& nextAtMs, bool alive,
                        bool hasHostileTarget, std::int32_t hp, std::int32_t hpMax);

}  // namespace mmo::combat::companion
