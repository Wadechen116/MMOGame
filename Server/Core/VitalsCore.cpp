#include "VitalsCore.h"

#include <cstdint>
#include <algorithm>
#include <cmath>
#include <limits>

namespace mmo::core::vitals {

namespace {
constexpr int64_t kI32Max = std::numeric_limits<int32_t>::max();

int32_t ClampI32(int64_t v, int64_t lo, int64_t hi) { return (int32_t)std::min(hi, std::max(lo, v)); }

// a + b without signed overflow for any int64 inputs where |a| <= INT32_MAX.
int64_t SatAdd(int64_t a, int64_t b)
{
    if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) return std::numeric_limits<int64_t>::max();
    if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) return std::numeric_limits<int64_t>::min();
    return a + b;
}

double Clamp01(double f, double lo)
{
    if (!(f == f)) return 1.0;  // NaN -> full
    return std::min(1.0, std::max(lo, f));
}
}  // namespace

const char* VitalsRefusalText(VitalsRefusal r)
{
    switch (r)
    {
    case VitalsRefusal::None: return "none";
    case VitalsRefusal::Dead: return "dead";
    case VitalsRefusal::NotDead: return "not_dead";
    case VitalsRefusal::TooEarly: return "too_early";
    case VitalsRefusal::StaleRequest: return "stale_request";
    case VitalsRefusal::PenaltyHook64Missing: return "penalty_hook64_missing";
    }
    return "?";
}

const char* GatedActionText(GatedAction a)
{
    static const char* names[] = { "move", "attack", "use_skill", "use_item", "equip_item", "unequip_item",
                                   "pickup_item", "drop_item", "enter_portal", "trade" };
    const auto i = (size_t)a;
    return i < (size_t)GatedAction::Count ? names[i] : "?";
}

Vitals Init(int64_t hp, int64_t maxHp, int64_t mp, int64_t maxMp, uint64_t nowMs, float x, float y)
{
    Vitals v;
    v.maxHp = ClampI32(maxHp, 1, kI32Max);
    v.maxMp = ClampI32(maxMp, 0, kI32Max);
    v.hp = ClampI32(hp, 0, v.maxHp);
    v.mp = ClampI32(mp, 0, v.maxMp);
    if (v.hp == 0)
    {
        v.dead = true;
        v.deathGen++;
        v.deathMs = nowMs;
        v.deathX = x;
        v.deathY = y;
    }
    return v;
}

Delta ApplyHp(Vitals& v, int64_t delta, uint64_t nowMs, float x, float y)
{
    Delta d;
    d.before = d.after = v.hp;
    if (v.dead) { d.refusal = VitalsRefusal::Dead; return d; }
    v.hp = ClampI32(SatAdd(v.hp, delta), 0, v.maxHp);
    d.after = v.hp;
    d.changed = d.after != d.before;
    if (v.hp == 0)
    {
        v.dead = true;
        v.deathMs = nowMs;
        v.deathX = x;
        v.deathY = y;
        v.deathGen++;
        d.died = true;
    }
    return d;
}

Delta ApplyDamage(Vitals& v, int64_t damage, uint64_t nowMs, float x, float y)
{
    // -INT64_MIN overflows: clamp first, negative damage never heals.
    const int64_t dmg = std::min<int64_t>(std::max<int64_t>(damage, 0), kI32Max);
    return ApplyHp(v, -dmg, nowMs, x, y);
}

Delta ApplyMp(Vitals& v, int64_t delta)
{
    Delta d;
    d.before = d.after = v.mp;
    if (v.dead) { d.refusal = VitalsRefusal::Dead; return d; }
    v.mp = ClampI32(SatAdd(v.mp, delta), 0, v.maxMp);
    d.after = v.mp;
    d.changed = d.after != d.before;
    return d;
}

void SetMax(Vitals& v, int64_t maxHp, int64_t maxMp)
{
    v.maxHp = ClampI32(maxHp, 1, kI32Max);
    v.maxMp = ClampI32(maxMp, 0, kI32Max);
    v.mp = std::min(v.mp, v.maxMp);
    if (!v.dead) v.hp = std::max(1, std::min(v.hp, v.maxHp));  // never kills (alive -> hp >= 1)
}

VitalsRefusal CheckAction(const Vitals& v, GatedAction a)
{
    if ((size_t)a >= (size_t)GatedAction::Count) return VitalsRefusal::Dead;  // unknown action: refuse when in doubt
    return v.dead ? VitalsRefusal::Dead : VitalsRefusal::None;
}

void ChooseRespawnPoint(const MapRespawn& m, float& x, float& y)
{
    if (m.hasRespawnPoint) { x = m.respawnX; y = m.respawnY; }
    else { x = m.spawnX; y = m.spawnY; }
}

namespace {
// Shared state machine of TryRespawn / TryRespawn64. On success (ok, not duplicate) the caller sets the loss.
bool RespawnStep(Vitals& v, const RespawnConfig& cfg, const MapRespawn& map, uint64_t nowMs, uint32_t seq, RespawnResult& r)
{
    if (v.hasRespawnSeq && seq == v.lastRespawnSeq)
    {
        r.duplicate = true;
        r.x = v.lastRespawnX;
        r.y = v.lastRespawnY;
        return false;
    }
    if (v.hasRespawnSeq && seq < v.lastRespawnSeq) { r.refusal = VitalsRefusal::StaleRequest; return false; }
    if (!v.dead) { r.refusal = VitalsRefusal::NotDead; return false; }
    if (nowMs < v.deathMs || nowMs - v.deathMs < cfg.minDeadMs) { r.refusal = VitalsRefusal::TooEarly; return false; }
    ChooseRespawnPoint(map, r.x, r.y);
    const double hpF = Clamp01(cfg.hpFraction, 0.0), mpF = Clamp01(cfg.mpFraction, 0.0);
    v.hp = ClampI32((int64_t)std::floor((double)v.maxHp * hpF), 1, v.maxHp);
    v.mp = ClampI32((int64_t)std::floor((double)v.maxMp * mpF), 0, v.maxMp);
    v.dead = false;
    r.needSave = true;
    v.hasRespawnSeq = true;
    v.lastRespawnSeq = seq;
    v.lastRespawnX = r.x;
    v.lastRespawnY = r.y;
    return true;
}
}  // namespace

uint64_t PenaltyMulDiv(uint64_t a, uint32_t permille)
{
    // floor(a*p/1000) = (a/1000)*p + floor((a%1000)*p/1000) exactly. The tail is < p (it can exceed 1000 when
    // p > 1000), so the bound check uses the exact tail: q*p + tail overflows iff q > (UINT64_MAX - tail) / p
    // (Codex review build-reports/step-e-vitals/REVIEW.md).
    const uint64_t q = a / 1000u;
    const uint64_t tail = (a % 1000u) * (uint64_t)permille / 1000u;  // (a%1000) < 1000, p < 2^32: no overflow
    if (permille != 0 && q > (UINT64_MAX - tail) / permille) return UINT64_MAX;
    return q * permille + tail;
}

RespawnResult TryRespawn64(Vitals& v, const RespawnConfig& cfg, const MapRespawn& map, uint64_t nowMs, uint32_t seq,
                           uint64_t exp, uint64_t requiredExp)
{
    RespawnResult r;
    // Schema16 E3 (review V4): a legacy-only penalty policy cannot see wide values; fail closed for every value
    // (no silent default-loss fallback) BEFORE RespawnStep changes anything.
    if (cfg.xpPenaltyHook && !cfg.xpPenaltyHook64) { r.refusal = VitalsRefusal::PenaltyHook64Missing; return r; }
    if (!RespawnStep(v, cfg, map, nowMs, seq, r)) return r;
    uint64_t loss = std::min(PenaltyMulDiv(requiredExp, cfg.xpPenaltyPermille), exp);
    if (cfg.xpPenaltyHook64) loss = std::min(cfg.xpPenaltyHook64(exp, requiredExp, loss), exp);
    r.xpLoss64 = loss;
    return r;
}

RespawnResult TryRespawn(Vitals& v, const RespawnConfig& cfg, const MapRespawn& map, uint64_t nowMs, uint32_t seq,
                         uint32_t exp, uint32_t requiredExp)
{
    RespawnResult r;
    if (v.hasRespawnSeq && seq == v.lastRespawnSeq)
    {
        r.duplicate = true;
        r.x = v.lastRespawnX;
        r.y = v.lastRespawnY;
        return r;
    }
    if (v.hasRespawnSeq && seq < v.lastRespawnSeq) { r.refusal = VitalsRefusal::StaleRequest; return r; }
    if (!v.dead) { r.refusal = VitalsRefusal::NotDead; return r; }
    if (nowMs < v.deathMs || nowMs - v.deathMs < cfg.minDeadMs) { r.refusal = VitalsRefusal::TooEarly; return r; }

    ChooseRespawnPoint(map, r.x, r.y);
    const double hpF = Clamp01(cfg.hpFraction, 0.0), mpF = Clamp01(cfg.mpFraction, 0.0);
    v.hp = ClampI32((int64_t)std::floor((double)v.maxHp * hpF), 1, v.maxHp);
    v.mp = ClampI32((int64_t)std::floor((double)v.maxMp * mpF), 0, v.maxMp);
    v.dead = false;
    uint32_t loss = (uint32_t)std::min<uint64_t>((uint64_t)requiredExp * cfg.xpPenaltyPermille / 1000u, exp);
    if (cfg.xpPenaltyHook) loss = std::min(cfg.xpPenaltyHook(exp, requiredExp, loss), exp);
    r.xpLoss = loss;
    r.xpLoss64 = loss;
    r.needSave = true;
    v.hasRespawnSeq = true;
    v.lastRespawnSeq = seq;
    v.lastRespawnX = r.x;
    v.lastRespawnY = r.y;
    return r;
}

bool AutoRespawnDue(const Vitals& v, const RespawnConfig& cfg, uint64_t nowMs)
{
    if (!v.dead || cfg.autoRespawnMs == 0 || nowMs < v.deathMs) return false;
    const uint64_t wait = std::max(cfg.autoRespawnMs, cfg.minDeadMs);
    return nowMs - v.deathMs >= wait;
}

uint32_t NextAutoSeq(const Vitals& v) { return v.hasRespawnSeq ? v.lastRespawnSeq + 1 : 1; }

void HpChangeTracker::Note(uint32_t playerId, const Vitals& v, HpSource src, bool died)
{
    auto it = pending.find(playerId);
    if (it == pending.end())
        it = pending.emplace(playerId, Pending{ { v.hp, v.maxHp, v.mp, v.maxMp }, 0, false, false }).first;
    Pending& p = it->second;
    p.v = { v.hp, v.maxHp, v.mp, v.maxMp };
    p.sources = (uint8_t)(p.sources | (uint8_t)src);
    p.died = p.died || died;
    p.respawned = p.respawned || src == HpSource::Respawn;
}

std::vector<HpChangeTracker::Notification> HpChangeTracker::Drain()
{
    std::vector<Notification> out;
    out.reserve(pending.size());
    for (const auto& [id, p] : pending)
    {
        auto ls = lastSent.find(id);
        const bool same = ls != lastSent.end() && ls->second.hp == p.v.hp && ls->second.maxHp == p.v.maxHp &&
                          ls->second.mp == p.v.mp && ls->second.maxMp == p.v.maxMp;
        if (same && !p.died && !p.respawned) continue;
        Notification n;
        n.playerId = id;
        n.hp = p.v.hp; n.maxHp = p.v.maxHp; n.mp = p.v.mp; n.maxMp = p.v.maxMp;
        n.sources = p.sources;
        n.died = p.died;
        n.respawned = p.respawned;
        out.push_back(n);
        lastSent[id] = p.v;
    }
    pending.clear();
    std::sort(out.begin(), out.end(), [](const Notification& a, const Notification& b) { return a.playerId < b.playerId; });
    return out;
}

void HpChangeTracker::MarkSent(uint32_t playerId, const Vitals& v)
{
    lastSent[playerId] = { v.hp, v.maxHp, v.mp, v.maxMp };
}

void HpChangeTracker::Forget(uint32_t playerId)
{
    pending.erase(playerId);
    lastSent.erase(playerId);
}

}  // namespace mmo::core::vitals
