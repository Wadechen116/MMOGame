#pragma once
// EXP64 preparation equivalence cases (owner: Claude). Included by gameserver_combat_tests.cpp, which supplies
// CHECK, GameData.h (via GameServer.h) and VitalsCore. Proves the uint64 server types behave exactly like the
// historical uint32 code wherever the historical code was defined, and documents the two places where it was not
// (double->uint32 UB above level 44 -> legacy reference cap). Reward overflow: GainExp now adds exactly like the
// world store's committed sum (min(cap, cur + reward), exp-store-memory-fix) instead of the old uint32 wrap.
#include "../../Server/Persistence/WorldStoreCommon.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

namespace exp64_prep_cases {

constexpr uint64_t kCap = 0xffffffffull;

// Historical GetRequiredExp, only evaluated where it is defined (result < 2^32: levels 1..44).
inline uint32_t OldRequired(uint16_t level) { return (uint32_t)(EXP_BASE * pow(EXP_MULTIPLIER, level - 1)); }

// Historical GainExp (uint32 exp), for inputs that keep the old code defined (no wrap, level stays <= 44).
struct OldPlayer { uint16_t level; uint32_t exp; };
inline void OldGainExp(OldPlayer& p, uint32_t amount)
{
    p.exp += amount;
    while (p.exp >= OldRequired(p.level) && p.level < MAX_LEVEL) { p.exp -= OldRequired(p.level); p.level++; }
}

template <typename Check> inline void RunCurveAndGain(Check&& CHECKF)
{
    namespace X = mmo::exp64;
    CHECKF(EXP_BASE == 100 && EXP_MULTIPLIER == 1.5f && MAX_LEVEL == 100);
    CHECKF(X::kV15ExpCap == kCap);
    // Curve: bit-identical for 1..44, the v15 cap from 45 (old: UB) through 100 and above (DB allows <= 65535).
    for (uint16_t L = 1; L <= 44; ++L) {
        PlayerEntity p; p.level = L;
        CHECKF(p.GetRequiredExp() == (uint64_t)OldRequired(L));
    }
    CHECKF(X::LegacyRequiredExp(44) == 3731849658ull);
    for (uint32_t L = 45; L <= 70000; L += (L < 110 ? 1 : 997)) CHECKF(X::LegacyRequiredExp(L) == kCap);
    CHECKF(X::LegacyRequiredExp(99) == kCap && X::LegacyRequiredExp(100) == kCap && X::LegacyRequiredExp(65535) == kCap);
    CHECKF(X::LegacyRequiredExp(0) == 66);  // old (uint32_t)(100*1.5^-1)

    // GainExp equivalence where the old code was defined (randomized + boundaries), levels 1..40.
    std::mt19937 rng(64);
    int compared = 0;
    for (int i = 0; i < 20000; ++i) {
        const uint16_t L = (uint16_t)(1 + rng() % 40);
        const uint32_t req = OldRequired(L);
        const uint32_t e = rng() % req;
        const uint32_t amounts[] = { 0u, 1u, req - e - 1, req - e, req - e + 1, (uint32_t)(rng() % (req * 3ull > kCap ? kCap : req * 3ull)) };
        for (uint32_t a : amounts) {
            if ((uint64_t)e + a > kCap) continue;
            OldPlayer o{ L, e };
            OldGainExp(o, a);
            if (o.level > 44) continue;
            PlayerEntity p; p.level = L; p.exp = e;
            p.GainExp(a);
            CHECKF(p.level == o.level && p.exp == (uint64_t)o.exp);
            ++compared;
        }
    }
    CHECKF(compared > 50000);

    // Boundaries UINT32_MAX-1 / UINT32_MAX at level 99 and 100 (threshold == cap there; old code was UB at 45+).
    { PlayerEntity p; p.level = 99; p.exp = kCap - 1; p.GainExp(0); CHECKF(p.level == 99 && p.exp == kCap - 1); }
    { PlayerEntity p; p.level = 99; p.exp = kCap - 1; p.GainExp(1); CHECKF(p.level == 100 && p.exp == 0); }
    { PlayerEntity p; p.level = 100; p.exp = kCap - 1; p.GainExp(1); CHECKF(p.level == 100 && p.exp == kCap); }  // MAX_LEVEL: no level-up
    // Reward overflow (exp-store-memory-fix): the sum is the store's capped sum, never the old uint32 wrap.
    { PlayerEntity p; p.level = 100; p.exp = kCap; p.GainExp(1); CHECKF(p.level == 100 && p.exp == kCap); }  // old: 0
    { PlayerEntity p; p.level = 99; p.exp = kCap - 1; p.GainExp(2); CHECKF(p.level == 100 && p.exp == 0); }   // old: L99/0
    for (uint32_t cur : { (uint32_t)kCap - 5, (uint32_t)kCap - 1, (uint32_t)kCap })
        for (uint32_t a : { 0u, 1u, 5u, 6u, 10u, 80u, (uint32_t)kCap }) {
            // Model: store sum, then the unchanged legacy loop (old loop on the capped value when it stays <= 44).
            const uint64_t sum = (std::min)(kCap, (uint64_t)cur + a);
            PlayerEntity p; p.level = 1; p.exp = cur; p.GainExp(a);
            PlayerEntity q; q.level = 1; q.exp = sum; q.GainExp(0);
            CHECKF(p.level == q.level && p.exp == q.exp);
            if ((uint64_t)cur + a <= kCap) {  // no overflow: identical to the historical code
                OldPlayer o{ 1, cur }; OldGainExp(o, a);
                if (o.level <= 44) CHECKF(p.level == o.level && p.exp == (uint64_t)o.exp);
            }
        }
    { OldPlayer o{ 1, (uint32_t)kCap - 5 }; OldGainExp(o, 10); CHECKF(o.level == 1 && o.exp == 4); }  // Codex example, old
    { PlayerEntity p; p.level = 1; p.exp = kCap - 5; p.GainExp(10); CHECKF(p.level == 42 && p.exp == 977767818ull); }  // new
    // Amounts outside the v15 uint32 domain are refused loudly by V15CappedRewardSum (abort), never capped: not executed here.

    // Checked narrowing is the identity on the whole v15 domain edge.
    for (uint64_t v : { (uint64_t)0, (uint64_t)1, kCap - 1, kCap }) {
        CHECKF((uint64_t)X::CheckedV15ExpU32(v, "test") == v);
        CHECKF((uint64_t)X::CheckedV15ExpToI64(v, "test") == v);
        CHECKF(X::CheckedV15ExpFromI64((int64_t)v, "test") == v);
    }
    CHECKF(X::V15CappedRewardSum(kCap - 1, 1) == kCap && X::V15CappedRewardSum(kCap, 0) == kCap && X::V15CappedRewardSum(0, kCap) == kCap);
    CHECKF(X::V15CappedRewardSum(kCap, 1) == kCap && X::V15CappedRewardSum(kCap, kCap) == kCap && X::V15CappedRewardSum(0, 0) == 0);
    // Same function as the store's CheckedCappedRewardSum on the whole v15 domain edge.
    for (uint64_t c : { (uint64_t)0, (uint64_t)1, kCap / 2, kCap - 10, kCap - 1, kCap })
        for (uint64_t a : { (uint64_t)0, (uint64_t)1, (uint64_t)10, kCap / 2, kCap - 1, kCap }) {
            int64_t out = -1;
            CHECKF(mmo::store::detail::CheckedCappedRewardSum((int64_t)c, (int64_t)a, out) && (uint64_t)out == X::V15CappedRewardSum(c, a));
        }
}

// Death penalty: old uint32 path vs new uint64 path through the real VitalsCore::TryRespawn.
template <typename Check> inline void RunDeathPenalty(Check&& CHECKF)
{
    namespace vit = mmo::core::vitals;
    const vit::MapRespawn map{};
    for (uint32_t permille : { 0u, 1u, 100u, 1000u, 5000u }) {
        for (uint16_t L : { (uint16_t)1, (uint16_t)44, (uint16_t)45, (uint16_t)99, (uint16_t)100 }) {
            for (uint64_t e : { (uint64_t)0, (uint64_t)1, (uint64_t)99, kCap - 1, kCap }) {
                const uint64_t req = mmo::exp64::LegacyRequiredExp(L);
                vit::RespawnConfig cfg; cfg.minDeadMs = 0; cfg.xpPenaltyPermille = permille;
                vit::Vitals v1 = vit::Init(0, 100, 0, 10, 5), v2 = v1;
                // Old: uint32 fields, loss clamped to exp.
                uint32_t oldExp = (uint32_t)e;
                const auto r1 = vit::TryRespawn(v1, cfg, map, 10, 1, oldExp, (uint32_t)req);
                oldExp -= (std::min)(oldExp, r1.xpLoss);
                // New: GameServer::RespawnPlayer arithmetic.
                PlayerEntity p; p.level = L; p.exp = e;
                const auto r2 = vit::TryRespawn(v2, cfg, map, 10, 1, mmo::exp64::CheckedV15ExpU32(p.exp, "t"),
                                                mmo::exp64::CheckedV15ExpU32(p.GetRequiredExp(), "t"));
                p.exp -= (std::min)(p.exp, (uint64_t)r2.xpLoss);
                CHECKF(r1.ok() && r2.ok() && r1.xpLoss == r2.xpLoss && p.exp == (uint64_t)oldExp);
                if (e == 0) CHECKF(p.exp == 0 && r2.xpLoss == 0);  // death at 0 exp never underflows
            }
        }
    }
}

// Ranking: the uint64 leaderboard order equals the uint32 order, and every wire value round-trips.
template <typename Check> inline void RunRanking(Check&& CHECKF)
{
    struct R32 { uint16_t level; uint32_t exp; int id; };
    struct R64 { uint16_t level; uint64_t exp; int id; };
    const uint32_t vals[] = { 0u, 1u, 2u, 1000u, (uint32_t)(kCap / 2), (uint32_t)(kCap - 1), (uint32_t)kCap };
    std::vector<R32> a; std::vector<R64> b;
    int id = 0;
    for (uint16_t L : { (uint16_t)1, (uint16_t)44, (uint16_t)99, (uint16_t)100 })
        for (uint32_t v : vals) { a.push_back({ L, v, id }); b.push_back({ L, v, id }); ++id; }
    std::mt19937 rng(7);
    std::shuffle(a.begin(), a.end(), rng);
    b.clear(); for (const auto& r : a) b.push_back({ r.level, r.exp, r.id });
    std::stable_sort(a.begin(), a.end(), [](const R32& x, const R32& y) { return x.level > y.level || (x.level == y.level && x.exp > y.exp); });
    std::stable_sort(b.begin(), b.end(), [](const R64& x, const R64& y) { return x.level > y.level || (x.level == y.level && x.exp > y.exp); });
    bool same = a.size() == b.size();
    for (size_t i = 0; same && i < a.size(); ++i)
        same = a[i].id == b[i].id && mmo::exp64::CheckedV15ExpU32(b[i].exp, "t") == a[i].exp;
    CHECKF(same);
    // Ranking/world-store sums: the store's capped reward sum equals the historical min(cap, cur + reward).
    using mmo::store::detail::CheckedCappedRewardSum;
    using mmo::store::detail::kMaxCharValue;
    const int64_t pts[] = { 0, 1, 2, 10, 80, kMaxCharValue / 2, kMaxCharValue - 80, kMaxCharValue - 2, kMaxCharValue - 1, kMaxCharValue };
    for (int64_t cur : pts)
        for (int64_t rew : pts) {
            int64_t out = -1;
            CHECKF(CheckedCappedRewardSum(cur, rew, out) && out == (std::min)(kMaxCharValue, cur + rew));
        }
    int64_t out = 7;
    CHECKF(!CheckedCappedRewardSum(-1, 0, out) && out == 7);                 // negative stored value: refused
    CHECKF(!CheckedCappedRewardSum(kMaxCharValue + 1, 0, out));              // out of the v15 profile: refused
    CHECKF(!CheckedCappedRewardSum(INT64_MAX, 1, out));                      // old: signed overflow (UB)
    CHECKF(!CheckedCappedRewardSum(0, -1, out) && !CheckedCappedRewardSum(0, kMaxCharValue + 1, out));
}

} // namespace exp64_prep_cases
