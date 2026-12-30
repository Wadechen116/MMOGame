// Lane comp 2026-12-31. See CompanionEffectResolver.h.
// Test-only mutants (never set in production):
//   COMP_MUTANT_NO_CAP                 Cap() returns the raw value.
//   COMP_MUTANT_BONUS_AFTER_DISMOUNT   the attacker snapshot keeps the last mount species after a dismount.
#include "CompanionEffectResolver.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace mmo::combat::companion {

std::uint32_t Cap(std::uint64_t v, std::uint32_t cap)
{
#ifdef COMP_MUTANT_NO_CAP
    (void)cap;
    return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(v);
#else
    return v > cap ? cap : static_cast<std::uint32_t>(v);
#endif
}

namespace {
std::uint32_t U32(std::uint64_t v) { return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(v); }

void ApplyMount(const items::companions::CompanionDef& d, EffectSnapshot& s)
{
    s.mountSpecies = d.entry.id;
    for (const auto& e : d.entry.effects) {
        switch (e.kind) {
        case ce::EffectKind::RunSpeedBonus: s.runSpeedBp = U32(e.value); break;
        case ce::EffectKind::Defense: s.defense = U32(e.value); break;
        case ce::EffectKind::BlockChance: s.blockBp = e.chanceBasisPoints; break;
        case ce::EffectKind::DodgeChance: s.dodgeBp = e.chanceBasisPoints; break;
        case ce::EffectKind::CriticalChanceBonus: s.critBp = e.chanceBasisPoints; break;
        case ce::EffectKind::LootBonus: s.lootBp = U32(e.value); break;
        case ce::EffectKind::HpPerSecond: s.hpPerSecond = U32(e.value); break;
        case ce::EffectKind::ComboSkill: s.comboSkillId = e.skillId; break;
        default: break;  // pet kinds never apply to a mount (ValidEntry rejects them anyway)
        }
    }
}

void ApplyPet(const items::companions::CompanionDef& d, EffectSnapshot& s)
{
    s.petCatalogId = d.entry.id;
    for (const auto& e : d.entry.effects) {
        switch (e.kind) {
        case ce::EffectKind::AutoLoot: s.autoLootRadiusMilli = U32(e.value); break;
        case ce::EffectKind::ExperienceBonus: s.experienceBp = U32(e.value); break;
        case ce::EffectKind::AssistAttack: s.assistAttack = U32(e.value); break;
        case ce::EffectKind::AssistHeal: s.assistHeal = U32(e.value); break;
        case ce::EffectKind::ArmorPenetration: s.armorPenetration = U32(e.value); break;
        case ce::EffectKind::MagicProc: s.magicProcBp = e.chanceBasisPoints; s.magicProcSkillId = e.skillId; break;
        default: break;
        }
    }
}

EffectSnapshot Snapshot(const items::companions::CompanionCatalog& cat, Combatant& c, std::uint64_t nowMs)
{
    static const items::MountState kNoMount;
    const items::MountState& m = c.mount ? *c.mount : kNoMount;
    EffectSnapshot s = TakeSnapshot(cat, m, c.pets, nowMs);
    if (m.Mounted()) c.lastMountSku = m.ActiveMountId();
#ifdef COMP_MUTANT_BONUS_AFTER_DISMOUNT
    if (!s.mounted && c.lastMountSku)
        if (const auto* d = cat.MountSpeciesOfSku(c.lastMountSku)) { s.mounted = true; ApplyMount(*d, s); }
#endif
    return s;
}
}  // namespace

EffectSnapshot TakeSnapshot(const items::companions::CompanionCatalog& cat, const items::MountState& mount,
                            const items::companions::PetRoster* pets, std::uint64_t nowMs)
{
    EffectSnapshot s;
    if (mount.Mounted() && mount.Owns(mount.ActiveMountId(), nowMs)) {
        s.mounted = true;
        if (const auto* d = cat.MountSpeciesOfSku(mount.ActiveMountId()))
            if (d->entry.kind == ce::CompanionKind::Mount) ApplyMount(*d, s);
    }
    if (pets)
        if (const auto* o = pets->Summoned(nowMs))
            if (const auto* d = cat.Find(o->catalogId))
                if (ce::MatchesCatalog(*o, d->entry)) ApplyPet(*d, s);
    return s;
}

bool RollChance(ChanceRng& rng, std::uint32_t bp)
{
    if (bp == 0) return false;
    if (bp >= ce::kBasisPointsPerWhole) return true;
    return rng.NextBp() % ce::kBasisPointsPerWhole < bp;
}

FinalModifiers ComputeModifiers(const AttackerBase& ab, const EffectSnapshot& as, const DefenderBase& db,
                                const EffectSnapshot& ds)
{
    FinalModifiers m;
    m.critBp = Cap(std::uint64_t{ab.critBp} + as.critBp, kCapCritBp);
    m.blockBp = Cap(std::uint64_t{db.blockBp} + ds.blockBp, kCapBlockBp);
    m.dodgeBp = Cap(std::uint64_t{db.dodgeBp} + ds.dodgeBp, kCapDodgeBp);
    const std::uint64_t def = std::uint64_t{db.defense} + Cap(ds.defense, kCapDefenseBonus);
    const std::uint64_t pen = std::uint64_t{ab.armorPenetration} + Cap(as.armorPenetration, kCapArmorPenetration);
    m.defense = U32(def > pen ? def - pen : 0);
    m.magicProcBp = as.magicProcSkillId ? Cap(as.magicProcBp, kCapMagicProcBp) : 0;
    m.magicProcSkillId = m.magicProcBp ? as.magicProcSkillId : 0;
    return m;
}

HitOutcome ResolveHit(const FinalModifiers& m, ChanceRng& rng)
{
    HitOutcome o;
    o.mods = m;
    if (RollChance(rng, m.dodgeBp)) { o.dodged = true; return o; }
    o.blocked = RollChance(rng, m.blockBp);
    if (!o.blocked) o.crit = RollChance(rng, m.critBp);
    if (RollChance(rng, m.magicProcBp)) o.magicProcSkillId = m.magicProcSkillId;
    return o;
}

HitOutcome ResolveAttackAction(const items::companions::CompanionCatalog& cat, Combatant& attacker,
                               Combatant& defender, ChanceRng& rng, std::uint64_t nowMs)
{
    // 1. snapshots first (before any dismount caused by this action)
    const EffectSnapshot as = Snapshot(cat, attacker, nowMs);
    const EffectSnapshot ds = Snapshot(cat, defender, nowMs);
    // 2. resolve the hit with those snapshots
    const HitOutcome out = ResolveHit(ComputeModifiers(attacker.attack, as, defender.defend, ds), rng);
    // 3. only now apply the combat dismounts
    if (attacker.mount) attacker.mount->OnAttack(nowMs);
    if (defender.mount && !out.dodged) defender.mount->OnDamaged(nowMs);
    return out;
}

std::int32_t RegenTick(const EffectSnapshot& s, bool alive, std::int32_t hp, std::int32_t hpMax,
                       std::uint64_t elapsedMs, std::uint64_t& carryMs)
{
    if (!alive || hp <= 0 || hpMax <= 0 || !s.mounted || s.hpPerSecond == 0) { carryMs = 0; return hp; }
    if (hp >= hpMax) { carryMs = 0; return hpMax; }
    const std::uint64_t total = std::min<std::uint64_t>(carryMs, 999) + std::min(elapsedMs, kRegenMaxStepMs);
    const std::uint64_t secs = total / 1000;
    carryMs = total % 1000;
    const std::uint64_t gain = secs * Cap(s.hpPerSecond, kCapHpPerSecond);
    const std::uint64_t next = static_cast<std::uint64_t>(hp) + gain;
    return next >= static_cast<std::uint64_t>(hpMax) ? hpMax : static_cast<std::int32_t>(next);
}

std::uint64_t ApplyExperienceBonus(std::uint64_t baseXp, const EffectSnapshot& s)
{
    const std::uint64_t bp = Cap(s.experienceBp, kCapExperienceBp);
    const std::uint64_t whole = baseXp / ce::kBasisPointsPerWhole, part = baseXp % ce::kBasisPointsPerWhole;
    const std::uint64_t bonus = whole * bp + part * bp / ce::kBasisPointsPerWhole;  // no intermediate overflow
    return bonus > std::numeric_limits<std::uint64_t>::max() - baseXp ? std::numeric_limits<std::uint64_t>::max()
                                                                       : baseXp + bonus;
}

std::uint32_t ApplyLootBonus(std::uint32_t dropChanceBp, const EffectSnapshot& s)
{
    const std::uint64_t bonus = s.mounted ? Cap(s.lootBp, kCapLootBp) : 0;
    const std::uint64_t v = std::uint64_t{dropChanceBp} * (ce::kBasisPointsPerWhole + bonus) / ce::kBasisPointsPerWhole;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>(v, ce::kBasisPointsPerWhole));
}

float CompanionMoveSpeed(float base, float mountSpeedMul, const EffectSnapshot& s)
{
    if (!(base > 0.0f) || !std::isfinite(base)) return 0.0f;
    float mul = s.mounted ? mountSpeedMul : 1.0f;
    if (!(mul >= 1.0f) || !std::isfinite(mul)) mul = 1.0f;
    if (s.mounted) mul *= 1.0f + static_cast<float>(Cap(s.runSpeedBp, kCapRunSpeedBp)) / 10000.0f;
#ifndef COMP_MUTANT_NO_CAP
    mul = std::min(mul, kMaxTotalMoveMul);
#endif
    return base * mul;
}

std::vector<std::uint64_t> SelectAutoLoot(const EffectSnapshot& s, float px, float py,
                                          const std::vector<DropView>& drops)
{
    std::vector<std::uint64_t> out;
    if (!s.petCatalogId || !s.autoLootRadiusMilli || !std::isfinite(px) || !std::isfinite(py)) return out;
    const double r = Cap(s.autoLootRadiusMilli, kCapAutoLootRadiusMilli) / 1000.0;
    std::vector<std::pair<double, std::uint64_t>> c;
    for (const auto& d : drops) {
        if (!d.eligible || !std::isfinite(d.x) || !std::isfinite(d.y)) continue;
        const double dist = std::hypot(double(d.x) - px, double(d.y) - py);
        if (dist <= r) c.emplace_back(dist, d.dropId);
    }
    std::sort(c.begin(), c.end());
    for (std::size_t i = 0; i < c.size() && i < kAutoLootMaxPerTick; ++i) out.push_back(c[i].second);
    return out;
}

PetAssist PetAssistTick(const EffectSnapshot& s, std::uint64_t nowMs, std::uint64_t& nextAtMs, bool alive,
                        bool hasHostileTarget, std::int32_t hp, std::int32_t hpMax)
{
    PetAssist a;
    if (!alive || !s.petCatalogId || nowMs < nextAtMs) return a;
    if (hasHostileTarget) a.damage = Cap(s.assistAttack, kCapAssistAttack);
    if (hpMax > 0 && hp > 0 && static_cast<std::int64_t>(hp) * 2 < hpMax) a.heal = Cap(s.assistHeal, kCapAssistHeal);
    if (a.damage || a.heal) nextAtMs = nowMs + kPetAssistIntervalMs;
    return a;
}

}  // namespace mmo::combat::companion
