// Schema16 step D (pure): Exp16KillReceipt oracle tests. No DB. An independent oracle (thresholds 10*L^3 recomputed
// here, its own level loop, its own cap / gold / data_version arithmetic) is compared with Compute() over every level
// 1..1000 and the edge values of exp, award, gold and data_version; the CHECK predicate is exercised with a negative
// table, and mutation controls prove the comparison and the predicate detect a one-unit change of every after-value.
#include "Exp16KillReceipt.h"
#include "Exp16Migration.h"
// WorldStoreCommon.h: the gold-cap static_assert and the KillFp award-domain checks; its existing headers are not -Wsign-conversion clean.
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wconversion"
#endif
#include "WorldStoreCommon.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#include <cstdio>
#include <string>
#include <vector>

namespace KR = Exp16KillReceipt;
static_assert(KR::kGoldCap == mmo::store::detail::kMaxCharValue, "gold cap must equal the store's legacy cap");

static long long g_pass = 0, g_fail = 0;
static void Check(bool ok, const char* name)
{
    if (ok) { ++g_pass; return; }
    ++g_fail;
    if (g_fail <= 40) std::printf("FAIL: %s\n", name);
}

static constexpr int64_t kMax = INT64_MAX;

struct Oracle {
    bool ok = false;
    KR::After a;
};
static uint64_t T(int64_t L) { return uint64_t(10) * uint64_t(L) * uint64_t(L) * uint64_t(L); }
static Oracle Expect(int64_t level, int64_t exp, int64_t gold, int64_t dv, int64_t award, int64_t goldReward)
{
    Oracle o;
    if (level < 1 || level > 1000 || exp < 0 || award < 0 || gold < 0 || gold > 0xffffffffLL || goldReward < 0 || dv < 0 ||
        dv == kMax)
        return o;
    uint64_t rem = uint64_t(exp) + uint64_t(award);  // both <= INT64_MAX: fits
    int64_t L = level;
    while (L < 1000 && rem >= T(L)) { rem -= T(L); ++L; }
    const uint64_t fin = rem > uint64_t(kMax) ? uint64_t(kMax) : rem;
    const uint64_t lost = rem - fin;
    o.ok = true;
    o.a.levelAfter = L;
    o.a.expAfter = int64_t(fin);
    o.a.expApplied = int64_t(uint64_t(award) - lost);
    o.a.expCapped = lost ? 1 : 0;
    const uint64_t g = uint64_t(gold) + uint64_t(goldReward);  // < 2^64
    o.a.goldAfter = g > 0xffffffffULL ? 0xffffffffLL : int64_t(g);
    o.a.dataVersionAfter = dv + 1;
    return o;
}
static bool Same(const KR::After& x, const KR::After& y)
{
    return x.levelAfter == y.levelAfter && x.expAfter == y.expAfter && x.expApplied == y.expApplied && x.expCapped == y.expCapped &&
           x.goldAfter == y.goldAfter && x.dataVersionAfter == y.dataVersionAfter;
}

int main()
{
    const auto curve = Exp16Migration::BuildNewCurve();
    long long cases = 0, capped = 0, levelled = 0, at1000 = 0;
    auto run = [&](int64_t L, int64_t e, int64_t g, int64_t dv, int64_t aw, int64_t gr) {
        ++cases;
        const KR::Result r = KR::Compute(curve, {L, e, g, dv}, aw, gr);
        const Oracle o = Expect(L, e, g, dv, aw, gr);
        if (bool(r) != o.ok) { Check(false, "ok-mismatch"); return; }
        if (!o.ok) { ++g_pass; return; }
        Check(Same(r.after, o.a), "after-values-equal-oracle");
        Check(KR::SatisfiesCheck(KR::ToStoredRow(r.after)), "computed-row-satisfies-check");
        // Exact accounting: applied = award - discarded, and capped iff discarded > 0.
        Check(r.after.expCapped == (r.after.expApplied != aw ? 1 : 0), "capped-iff-discarded");
        Check(r.after.levelAfter >= L, "level-never-decreases");
        if (r.after.levelAfter < 1000) Check(uint64_t(r.after.expAfter) < T(r.after.levelAfter), "below-1000-normalized");
        capped += r.after.expCapped;
        levelled += r.after.levelAfter > L;
        at1000 += r.after.levelAfter == 1000;
        // Mutation controls: every one-unit change of an after-value is caught by the oracle comparison.
        KR::After m = r.after;
        for (int f = 0; f < 6; ++f) {
            KR::After x = m;
            int64_t* p[] = {&x.levelAfter, &x.expAfter, &x.expApplied, &x.expCapped, &x.goldAfter, &x.dataVersionAfter};
            *p[f] = *p[f] == kMax ? *p[f] - 1 : *p[f] + 1;
            Check(!Same(x, o.a), "mutation-detected");
        }
    };
    const std::vector<int64_t> golds = {0, 1, 0xfffffffeLL, 0xffffffffLL};
    const std::vector<int64_t> goldRewards = {0, 1, 0xffffffffLL, kMax};
    const std::vector<int64_t> dvs = {0, 1, kMax - 2, kMax - 1};
    for (int64_t L = 1; L <= 1000; ++L) {
        const int64_t t = int64_t(T(L));
        const std::vector<int64_t> exps = {0, 1, t - 1, t, t + 1, kMax - 1, kMax};
        for (int64_t e : exps) {
            std::vector<int64_t> awards = {0, 1, kMax - 1, kMax};
            if (e < t) { awards.push_back(t - e - 1); awards.push_back(t - e); awards.push_back(t - e + 1); }
            awards.push_back(kMax - e);
            if (e > 0) awards.push_back(kMax - e + 1);
            for (int64_t aw : awards) {
                if (aw < 0) continue;
                const std::size_t i = std::size_t(L + e % 7 + aw % 5);
                run(L, e, golds[i % 4], dvs[(i / 4) % 4], aw, goldRewards[(i / 16) % 4]);
            }
        }
    }
    // Full gold / goldReward / dv cross product on a few levels.
    for (int64_t L : {int64_t(1), int64_t(44), int64_t(999), int64_t(1000)})
        for (int64_t g : golds)
            for (int64_t gr : goldRewards)
                for (int64_t dv : dvs) run(L, 5, g, dv, 7, gr);
    // Refusals (oracle agrees: no receipt).
    const struct { int64_t L, e, g, dv, aw, gr; const char* n; } bad[] = {
        {0, 0, 0, 0, 0, 0, "level-0"}, {1001, 0, 0, 0, 0, 0, "level-1001"}, {-1, 0, 0, 0, 0, 0, "level-neg"},
        {1, -1, 0, 0, 0, 0, "exp-neg"}, {1, 0, 0, 0, -1, 0, "award-neg"}, {1, 0, -1, 0, 0, 0, "gold-neg"},
        {1, 0, 0x100000000LL, 0, 0, 0, "gold-above-u32"}, {1, 0, 0, 0, 0, -1, "gold-reward-neg"},
        {1, 0, 0, -1, 0, 0, "dv-neg"}, {1, 0, 0, kMax, 0, 0, "dv-int64-max-refused"},
    };
    for (const auto& b : bad) {
        const KR::Result r = KR::Compute(curve, {b.L, b.e, b.g, b.dv}, b.aw, b.gr);
        Check(!r && !Expect(b.L, b.e, b.g, b.dv, b.aw, b.gr).ok, b.n);
    }
    Check(KR::Compute(curve, {1, 0, 0, kMax - 1}, 0, 0).after.dataVersionAfter == kMax, "dv-int64-max-minus-1-bumps-to-max");
    Check(!KR::Compute(Exp16Migration::BuildOldCurve(), {1, 0, 0, 0}, 0, 0), "old-curve-refused");
    Check(!KR::Compute(ExperienceProgressionRules::BuildCubicThresholdCurve(999), {1, 0, 0, 0}, 0, 0), "curve-999-refused");
    // Specific anchors.
    {
        const auto r = KR::Compute(curve, {1000, kMax, 0xffffffffLL, 0}, kMax, kMax);
        Check(r && r.after.levelAfter == 1000 && r.after.expAfter == kMax && r.after.expApplied == 0 && r.after.expCapped == 1 &&
                  r.after.goldAfter == 0xffffffffLL,
              "anchor-full-cap");
        const auto z = KR::Compute(curve, {1, 0, 0, 0}, 10, 0);
        Check(z && z.after.levelAfter == 2 && z.after.expAfter == 0 && z.after.expApplied == 10 && z.after.expCapped == 0,
              "anchor-exact-threshold-levels-up");
        const auto w = KR::Compute(curve, {999, 0, 0, 0}, int64_t(T(999)) + 5, 0);
        Check(w && w.after.levelAfter == 1000 && w.after.expAfter == 5, "anchor-999-to-1000");
    }
    // CHECK predicate: negative table (mirrors the PG/SQLite DDL) + positive controls.
    using SR = KR::StoredRow;
    const std::optional<int64_t> N;
    const struct { SR r; bool ok; const char* n; } rows[] = {
        {SR{1, N, N, N, N, N, N}, true, "ctl-legacy"},
        {SR{0, 1000, kMax, 0, 1, 0xffffffffLL, 0}, true, "ctl-v16"},
        {SR{N, N, N, N, N, N, N}, false, "marker-null"},
        {SR{2, N, N, N, N, N, N}, false, "marker-2"},
        {SR{-1, N, N, N, N, N, N}, false, "marker-neg"},
        {SR{1, 1, N, N, N, N, N}, false, "legacy-level-set"},
        {SR{1, N, N, N, N, N, 0}, false, "legacy-dv-set"},
        {SR{0, N, 1, 1, 0, 1, 1}, false, "level-null"},
        {SR{0, 1, N, 1, 0, 1, 1}, false, "exp-null"},
        {SR{0, 1, 1, N, 0, 1, 1}, false, "applied-null"},
        {SR{0, 1, 1, 1, N, 1, 1}, false, "capped-null"},
        {SR{0, 1, 1, 1, 0, N, 1}, false, "gold-null"},
        {SR{0, 1, 1, 1, 0, 1, N}, false, "dv-null"},
        {SR{0, 0, 1, 1, 0, 1, 1}, false, "level-0"},
        {SR{0, 1001, 1, 1, 0, 1, 1}, false, "level-1001"},
        {SR{0, 1, -1, 1, 0, 1, 1}, false, "exp-neg"},
        {SR{0, 1, 1, -1, 0, 1, 1}, false, "applied-neg"},
        {SR{0, 1, 1, 1, 2, 1, 1}, false, "capped-2"},
        {SR{0, 1, 1, 1, -1, 1, 1}, false, "capped-neg"},
        {SR{0, 1, 1, 1, 0, -1, 1}, false, "gold-neg"},
        {SR{0, 1, 1, 1, 0, 0x100000000LL, 1}, false, "gold-over-u32"},
        {SR{0, 1, 1, 1, 0, 1, -1}, false, "dv-neg"},
    };
    for (const auto& c : rows) Check(KR::SatisfiesCheck(c.r) == c.ok, c.n);
    // KillFp award domain (Codex 046): Legacy keeps 0..UINT32_MAX (default argument), V16 passes 0..INT64_MAX; gold
    // stays 0..UINT32_MAX in both; the fingerprint carries the full I64 award so wide rewards never alias.
    {
        namespace D = mmo::store::detail;
        mmo::store::Fence f{};
        f.region = mmo::store::RegionKey{1, 1, 1};
        auto kill = [](int64_t exp, int64_t gold) {
            mmo::store::KillRequest k;
            k.request = {7, 1}; k.entityId = 5; k.generation = 1; k.killerCharacterId = 3;
            k.expReward = exp; k.goldReward = gold; k.eventPayload = "kill"; k.finalState = "hp=0";
            return k;
        };
        const int64_t u32 = D::kMaxCharValue, wide = u32 + 1;
        std::string a1, a2, b1, b2, c1, w1, w2, w3, g1;
        Check(D::KillFp(f, kill(u32, u32), a1) == mmo::store::WErr::Ok, "killfp/legacy-u32-max-accepted");
        Check(D::KillFp(f, kill(wide, 0), b1) == mmo::store::WErr::InvalidInput, "killfp/legacy-wide-exp-refused");
        Check(D::KillFp(f, kill(0, wide), b2) == mmo::store::WErr::InvalidInput, "killfp/legacy-wide-gold-refused");
        Check(D::KillFp(f, kill(-1, 0), c1) == mmo::store::WErr::InvalidInput, "killfp/legacy-negative-exp-refused");
        Check(D::KillFp(f, kill(u32, u32), a2, KR::kI64Max) == mmo::store::WErr::Ok && a1 == a2,
              "killfp/v16-domain-same-fingerprint-for-legacy-range");
        Check(D::KillFp(f, kill(wide, 0), w1, KR::kI64Max) == mmo::store::WErr::Ok, "killfp/v16-u32max-plus-1-accepted");
        Check(D::KillFp(f, kill(KR::kI64Max, 0), w2, KR::kI64Max) == mmo::store::WErr::Ok, "killfp/v16-int64-max-accepted");
        Check(D::KillFp(f, kill(wide + u32 + 1, 0), w3, KR::kI64Max) == mmo::store::WErr::Ok, "killfp/v16-2pow33-accepted");
        Check(D::KillFp(f, kill(-1, 0), c1, KR::kI64Max) == mmo::store::WErr::InvalidInput, "killfp/v16-negative-exp-refused");
        Check(D::KillFp(f, kill(0, wide), g1, KR::kI64Max) == mmo::store::WErr::InvalidInput, "killfp/v16-wide-gold-refused");
        std::string z;
        Check(D::KillFp(f, kill(0, 0), z, KR::kI64Max) == mmo::store::WErr::Ok, "killfp/v16-zero-accepted");
        // 2^32 vs 0 and 2^33 vs 2^32 would alias under a u32 truncation; INT64_MAX is distinct from all.
        Check(!w1.empty() && w1 != z && w1 != w3 && w2 != w1 && w2 != w3 && w2 != z, "killfp/v16-wide-fingerprints-distinct");
        // The fingerprint embeds the exact 8-byte little-endian award (Fp::I64): full value, no truncation.
        std::string le;
        for (int i = 0; i < 8; i++) le.push_back(char((uint64_t(KR::kI64Max) >> (8 * i)) & 0xff));
        Check(w2.find(le) != std::string::npos, "killfp/v16-fingerprint-holds-full-i64");
    }
    std::printf("exp16_kill_receipt_tests: %lld cases (%lld capped, %lld levelled, %lld at L1000); %lld checks passed, %lld failed\n",
                cases, capped, levelled, at1000, g_pass, g_fail);
    return g_fail == 0 && capped > 0 && levelled > 0 && at1000 > 0 ? 0 : 1;
}
