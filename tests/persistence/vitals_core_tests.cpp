// VitalsCore: HP/MP coalescing, death transition, dead-state refusals, respawn rules, property test.
#include "VitalsCore.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>

using namespace mmo::core::vitals;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static bool Inv(const Vitals& v)
{
    return v.hp >= 0 && v.hp <= v.maxHp && v.mp >= 0 && v.mp <= v.maxMp && v.maxHp >= 1 && (v.dead == (v.hp == 0));
}

int main()
{
    const MapRespawn town{ true, 10.f, 20.f, 50.f, 50.f };
    const MapRespawn noPoint{ false, 10.f, 20.f, 50.f, 50.f };

    // Coalescing: many changes from several sources in one tick -> one notification with the final values.
    {
        HpChangeTracker t;
        Vitals v = Init(100, 100, 50, 50);
        t.MarkSent(1, v);
        ApplyDamage(v, 10, 0, 0, 0); t.Note(1, v, HpSource::MonsterDamage);
        ApplyDamage(v, 5, 0, 0, 0);  t.Note(1, v, HpSource::MonsterDamage);
        ApplyHp(v, 3, 0, 0, 0);      t.Note(1, v, HpSource::Regen);
        ApplyMp(v, -7);              t.Note(1, v, HpSource::Skill);
        Vitals w = Init(80, 100, 0, 0);
        t.Note(2, w, HpSource::Potion);  // never sent before -> emitted
        CHECK(t.PendingCount() == 2);
        auto n = t.Drain();
        CHECK(n.size() == 2);
        CHECK(n[0].playerId == 1 && n[0].hp == 88 && n[0].mp == 43 && n[0].maxHp == 100 && !n[0].died);
        CHECK(n[0].sources == ((uint8_t)HpSource::MonsterDamage | (uint8_t)HpSource::Regen | (uint8_t)HpSource::Skill));
        CHECK(n[1].playerId == 2 && n[1].hp == 80);
        CHECK(t.PendingCount() == 0);
        CHECK(t.Drain().empty());
    }
    // No emit without change: back to the last sent values within the tick, or no Note at all.
    {
        HpChangeTracker t;
        Vitals v = Init(100, 100, 50, 50);
        t.MarkSent(1, v);
        ApplyDamage(v, 10, 0, 0, 0); t.Note(1, v, HpSource::MonsterDamage);
        ApplyHp(v, 10, 0, 0, 0);     t.Note(1, v, HpSource::Potion);
        CHECK(t.Drain().empty());
        t.Note(1, v, HpSource::Regen);  // regen at full: no change
        CHECK(t.Drain().empty());
        ApplyDamage(v, 1, 0, 0, 0); t.Note(1, v, HpSource::MonsterDamage);
        CHECK(t.Drain().size() == 1);
        t.Note(1, v, HpSource::Other);  // same as what was just sent
        CHECK(t.Drain().empty());
        t.Forget(1);
        t.Note(1, v, HpSource::Other);  // forgotten -> first send again
        CHECK(t.Drain().size() == 1);
    }
    // Death transition exactly once; recorded tick and position; tracker flags it.
    {
        HpChangeTracker t;
        Vitals v = Init(20, 100, 10, 10);
        auto d1 = ApplyDamage(v, 15, 1000, 1.f, 2.f);
        CHECK(!d1.died && v.hp == 5 && !v.dead);
        auto d2 = ApplyDamage(v, 50, 2000, 3.f, 4.f);
        CHECK(d2.died && d2.changed && v.hp == 0 && v.dead);
        CHECK(v.deathMs == 2000 && v.deathX == 3.f && v.deathY == 4.f);
        t.Note(7, v, HpSource::MonsterDamage, d2.died);
        auto d3 = ApplyDamage(v, 50, 3000, 5.f, 6.f);
        CHECK(!d3.died && d3.refusal == VitalsRefusal::Dead && !d3.changed);
        CHECK(v.deathMs == 2000 && v.deathX == 3.f);
        auto n = t.Drain();
        CHECK(n.size() == 1 && n[0].died && n[0].hp == 0);
        // Exact lethal hit.
        Vitals e = Init(10, 10, 0, 0);
        CHECK(ApplyDamage(e, 10, 5, 0, 0).died && e.dead);
        // Init with 0 hp is dead.
        Vitals z = Init(0, 10, 0, 0, 77);
        CHECK(z.dead && z.deathMs == 77);
    }
    // Every gated action refused while dead, allowed while alive; hp/mp changes refused while dead.
    {
        Vitals alive = Init(10, 10, 5, 5);
        Vitals dead = Init(10, 10, 5, 5);
        ApplyDamage(dead, 10, 0, 0, 0);
        for (int a = 0; a < (int)GatedAction::Count; ++a)
        {
            CHECK(CheckAction(alive, (GatedAction)a) == VitalsRefusal::None);
            CHECK(CheckAction(dead, (GatedAction)a) == VitalsRefusal::Dead);
            CHECK(GatedActionText((GatedAction)a)[0] != '?');
        }
        CHECK(CheckAction(alive, GatedAction::Count) == VitalsRefusal::Dead);
        CHECK(ApplyHp(dead, 5, 0, 0, 0).refusal == VitalsRefusal::Dead && dead.hp == 0);   // potion/regen/skill heal
        CHECK(ApplyMp(dead, 5).refusal == VitalsRefusal::Dead && dead.mp == 5);
        SetMax(dead, 50, 5);
        CHECK(dead.dead && dead.hp == 0 && dead.maxHp == 50);
    }
    // Respawn: not dead, too early, ok, idempotent, stale, point choice, hp fraction, xp penalty.
    {
        RespawnConfig cfg;
        Vitals v = Init(100, 100, 40, 40);
        CHECK(TryRespawn(v, cfg, town, 0, 1, 0, 0).refusal == VitalsRefusal::NotDead);
        ApplyDamage(v, 1000, 10000, 70.f, 70.f);
        CHECK(TryRespawn(v, cfg, town, 10000, 1, 0, 0).refusal == VitalsRefusal::TooEarly);
        CHECK(TryRespawn(v, cfg, town, 12999, 1, 0, 0).refusal == VitalsRefusal::TooEarly);
        CHECK(TryRespawn(v, cfg, town, 5000, 1, 0, 0).refusal == VitalsRefusal::TooEarly);  // clock before death
        CHECK(v.dead);
        auto r = TryRespawn(v, cfg, town, 13000, 1, 500, 1000);
        CHECK(r.ok() && !r.duplicate && r.needSave && r.x == 10.f && r.y == 20.f && r.xpLoss == 0);
        CHECK(!v.dead && v.hp == 100 && v.mp == 40 && Inv(v));
        auto dup = TryRespawn(v, cfg, town, 20000, 1, 500, 1000);
        CHECK(dup.ok() && dup.duplicate && !dup.needSave && dup.x == 10.f && dup.y == 20.f);
        ApplyDamage(v, 30, 20000, 0, 0);
        CHECK(TryRespawn(v, cfg, town, 99999, 1, 0, 0).duplicate && v.hp == 70);  // dup never re-heals
        CHECK(TryRespawn(v, cfg, town, 99999, 2, 0, 0).refusal == VitalsRefusal::NotDead);
        ApplyDamage(v, 1000, 30000, 0, 0);
        CHECK(TryRespawn(v, cfg, town, 40000, 0, 0, 0).refusal == VitalsRefusal::StaleRequest);
        // Fallback to map spawn, partial hp/mp, xp penalty capped by exp, hook override.
        RespawnConfig c2;
        c2.hpFraction = 0.3; c2.mpFraction = 0.0; c2.xpPenaltyPermille = 50;
        auto r2 = TryRespawn(v, c2, noPoint, 40000, 2, 30, 1000);
        CHECK(r2.ok() && r2.x == 50.f && r2.y == 50.f && v.hp == 30 && v.mp == 0 && r2.xpLoss == 30);
        ApplyDamage(v, 1000, 50000, 0, 0);
        c2.hpFraction = 0.0;  // at least 1 hp
        c2.xpPenaltyHook = [](uint32_t, uint32_t, uint32_t def) { return def / 2; };
        auto r3 = TryRespawn(v, c2, town, 60000, 3, 1000, 1000);
        CHECK(r3.ok() && v.hp == 1 && r3.xpLoss == 25 && Inv(v));
        ApplyDamage(v, 1000, 70000, 0, 0);
        c2.hpFraction = 7.0;  // clamped to 1.0
        c2.xpPenaltyHook = [](uint32_t, uint32_t, uint32_t) { return 999999u; };  // capped by exp
        auto r4 = TryRespawn(v, c2, town, 80000, 4, 10, 1000);
        CHECK(r4.ok() && v.hp == 100 && r4.xpLoss == 10);
        CHECK(VitalsRefusalText(VitalsRefusal::TooEarly)[0] == 't');
    }
    // Auto-respawn: off by default, due after max(autoRespawnMs, minDeadMs), next seq.
    {
        RespawnConfig cfg;
        Vitals v = Init(10, 10, 0, 0);
        ApplyDamage(v, 10, 1000, 0, 0);
        CHECK(!AutoRespawnDue(v, cfg, 1000000));
        cfg.autoRespawnMs = 5000;
        CHECK(!AutoRespawnDue(v, cfg, 5999));
        CHECK(AutoRespawnDue(v, cfg, 6000));
        CHECK(NextAutoSeq(v) == 1);
        CHECK(TryRespawn(v, cfg, town, 6000, NextAutoSeq(v), 0, 0).ok() && !v.dead);
        CHECK(!AutoRespawnDue(v, cfg, 999999));
        CHECK(NextAutoSeq(v) == 2);
        cfg.autoRespawnMs = 1000;  // shorter than minDeadMs: minDeadMs wins
        ApplyDamage(v, 10, 10000, 0, 0);
        CHECK(!AutoRespawnDue(v, cfg, 12000));
        CHECK(AutoRespawnDue(v, cfg, 13000));
    }
    // Clamp to max: heals past max, SetMax shrinking, Init with hp > max, max <= 0.
    {
        Vitals v = Init(500, 100, 500, 50);
        CHECK(v.hp == 100 && v.mp == 50);
        ApplyDamage(v, 10, 0, 0, 0);
        ApplyHp(v, 1000, 0, 0, 0);
        CHECK(v.hp == 100);
        SetMax(v, 60, 20);
        CHECK(v.hp == 60 && v.mp == 20 && !v.dead);
        SetMax(v, 200, 80);
        CHECK(v.hp == 60 && v.maxHp == 200);
        SetMax(v, -5, -5);
        CHECK(v.maxHp == 1 && v.hp == 1 && v.maxMp == 0 && v.mp == 0 && Inv(v));
        Vitals w = Init(5, 0, 5, -1);
        CHECK(w.maxHp == 1 && w.hp == 1 && w.maxMp == 0 && Inv(w));
    }
    // Overflow / negative inputs.
    {
        const int64_t i64min = std::numeric_limits<int64_t>::min(), i64max = std::numeric_limits<int64_t>::max();
        Vitals v = Init(50, 100, 10, 10);
        CHECK(ApplyDamage(v, -1000, 0, 0, 0).changed == false && v.hp == 50);  // negative damage never heals
        CHECK(ApplyDamage(v, i64min, 0, 0, 0).changed == false && v.hp == 50);
        ApplyHp(v, i64max, 0, 0, 0);
        CHECK(v.hp == 100);
        ApplyMp(v, i64min);
        CHECK(v.mp == 0);
        ApplyMp(v, i64max);
        CHECK(v.mp == 10);
        Vitals big = Init(std::numeric_limits<int32_t>::max(), i64max, 0, 0);
        CHECK(big.maxHp == std::numeric_limits<int32_t>::max() && big.hp == big.maxHp);
        ApplyHp(big, std::numeric_limits<int32_t>::max(), 0, 0, 0);
        CHECK(big.hp == big.maxHp);
        CHECK(ApplyDamage(big, i64max, 1, 0, 0).died && big.hp == 0 && Inv(big));
        Vitals n = Init(50, 100, 0, 0);
        CHECK(ApplyHp(n, i64min, 9, 0, 0).died && n.hp == 0 && Inv(n));
    }
    // Property: any random sequence keeps 0 <= hp <= max and dead <=> hp == 0; death reported once per life.
    {
        std::mt19937_64 rng(12345);
        const int64_t extremes[] = { 0, 1, -1, 1000, -1000, std::numeric_limits<int32_t>::max(),
                                     std::numeric_limits<int32_t>::min(), std::numeric_limits<int64_t>::max(),
                                     std::numeric_limits<int64_t>::min() };
        RespawnConfig cfg;
        cfg.autoRespawnMs = 4000;
        bool allOk = true;
        int deaths = 0, respawns = 0;
        for (int run = 0; run < 200; ++run)
        {
            Vitals v = Init((int64_t)(rng() % 300), 1 + (int64_t)(rng() % 300), (int64_t)(rng() % 100), (int64_t)(rng() % 100));
            uint64_t now = 0;
            uint32_t seq = 0;
            HpChangeTracker t;
            int lifeDeaths = v.dead ? 1 : 0;
            bool pendDied = false;
            for (int step = 0; step < 500; ++step)
            {
                now += rng() % 1500;
                const int64_t val = (rng() % 4 == 0) ? extremes[rng() % 9] : (int64_t)(rng() % 400) - 200;
                bool died = false;
                switch (rng() % 7)
                {
                case 0: died = ApplyDamage(v, val, now, 1.f, 1.f).died; break;
                case 1: died = ApplyHp(v, val, now, 1.f, 1.f).died; break;
                case 2: ApplyMp(v, val); break;
                case 3: SetMax(v, val, val / 2); break;
                case 4: if (TryRespawn(v, cfg, town, now, ++seq, 100, 1000).needSave) { ++respawns; lifeDeaths = 0; } break;
                case 5: if (AutoRespawnDue(v, cfg, now) && TryRespawn(v, cfg, town, now, NextAutoSeq(v), 0, 0).needSave) { ++respawns; lifeDeaths = 0; seq = v.lastRespawnSeq; } break;
                case 6: if (TryRespawn(v, cfg, town, now, seq - (uint32_t)(rng() % 2), 0, 0).needSave) { ++respawns; lifeDeaths = 0; } break;  // duplicate/stale/late
                }
                if (died) { ++deaths; ++lifeDeaths; }
                t.Note(1, v, HpSource::Other, died);
                pendDied = pendDied || died;
                if (rng() % 3 == 0)
                {
                    for (const auto& n : t.Drain())
                        if (n.hp < 0 || n.hp > n.maxHp || n.died != pendDied) allOk = false;
                    pendDied = false;
                }
                if (!Inv(v) || lifeDeaths > 1) allOk = false;
            }
        }
        CHECK(allOk);
        CHECK(deaths > 100 && respawns > 100);
        std::printf("property: %d deaths, %d respawns\n", deaths, respawns);
    }

    std::printf("vitals_core_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
