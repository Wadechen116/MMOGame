// Schema17 party award plan (pure): Persistence/PartyAwardPlan17.h + the shared request validation/fingerprint
// (WorldStoreCommon.h KillPartyFp) against an INDEPENDENT model written from DESIGN-v2 §1/§2 + the user decisions:
//   EXP  = floor(base * (10000 - 500*(N-1)) * pct(d) / 1,000,000), min 1 for base > 0, d = monster - own level,
//          d <= -15 -> exactly 1 (base > 0); pct: -14..-6 -> 150+10d, -5..0 -> 100, 1..9 -> 105, 10..19 -> 110,
//          20..29 -> 120, 30..39 -> 130, 40..49 -> 140, >= 50 -> 150. One floor only.
//   Gold = base/n each, the first base%n by CharId +1; nobody eligible -> killer gets all.
// No DB. Prints PASS/FAIL lines; exit 0 iff all pass.
#include "PartyAwardPlan17.h"
#include "WorldStoreCommon.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace mmo::store;
namespace P = mmo::store::party17;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    if (!ok || name.find("/summary") != std::string::npos || name.rfind("plan/n", 0) != 0)
        std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
}

// ---------------- independent model ----------------
static uint64_t ModelPct(int64_t d)
{
    if (d < -5) return uint64_t(150 + 10 * d);
    if (d <= 0) return 100;
    if (d < 10) return 105;
    if (d < 20) return 110;
    if (d < 30) return 120;
    if (d < 40) return 130;
    if (d < 50) return 140;
    return 150;
}
// base <= 1.2e13 keeps base * 1.5e6 inside uint64.
static int64_t ModelExp(int64_t base, int64_t n, int64_t monster, int64_t own)
{
    if (base == 0) return 0;
    const int64_t d = monster - own;
    if (d <= -15) return 1;
    const uint64_t bps = uint64_t(10000 - 500 * (n - 1));
    const uint64_t v = uint64_t(base) * bps * ModelPct(d) / 1000000ull;
    return v == 0 ? 1 : int64_t(v);
}
static std::vector<int64_t> ModelGold(int64_t base, int64_t n)
{
    std::vector<int64_t> g;
    for (int64_t i = 0; i < n; ++i) g.push_back(base / n + (i < base % n ? 1 : 0));
    return g;
}

static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint64_t Rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 7; g_rng ^= g_rng << 17; return g_rng; }

static void ExactValues()
{
    // DESIGN-v2 worked example: base 21, N 2 (95%), d +1 (105%) -> floor(20.94) = 20 (one floor; double floor = 19).
    auto p = P::BuildPlan(21, 0, 11, {{5, 10}, {9, 30}});
    Check(p && p.lines.size() == 2 && p.lines[0].expIntended == 20, "plan/example-21x95x105=20",
          p ? std::to_string(p.lines[0].expIntended) : "refused");
    // Second member d = 11 - 30 = -19 -> forced 1.
    Check(p && p.lines[1].expIntended == 1, "plan/forced-one-d<=-15");
    // Low positive reward stays 1; base 0 stays 0.
    auto lo = P::BuildPlan(1, 0, 10, {{1, 10}, {2, 10}, {3, 10}, {4, 10}, {5, 10}, {6, 10}, {7, 16}});
    bool allOne = lo && lo.lines.size() == 7;
    for (const auto& l : lo.lines) allOne = allOne && l.expIntended == 1;
    Check(allOne, "plan/low-reward-min1-every-recipient");
    auto zero = P::BuildPlan(0, 0, 10, {{1, 10}, {2, 70}});
    Check(zero && zero.lines[0].expIntended == 0 && zero.lines[1].expIntended == 0, "plan/base0-stays-0");
    // N rates 100..70% at d = 0.
    for (int64_t n = 1; n <= 7; ++n) {
        std::vector<P::Member> m;
        for (int64_t i = 0; i < n; ++i) m.push_back({100 + i, 50});
        auto q = P::BuildPlan(1000000, 0, 50, m);
        const int64_t want = 1000000 * (10000 - 500 * (n - 1)) / 10000;
        bool ok = q && int64_t(q.lines.size()) == n;
        for (const auto& l : q.lines) ok = ok && l.expIntended == want;
        Check(ok, "plan/rate-N" + std::to_string(n) + "=" + std::to_string(want));
    }
}

static void Randomized()
{
    int cases = 0, bad = 0;
    std::string first;
    for (int it = 0; it < 20000; ++it) {
        const int64_t n = int64_t(Rnd() % 8);  // 0..7
        const int64_t base = int64_t(Rnd() % 4 == 0 ? Rnd() % 50 : Rnd() % 12000000000000ull);
        const int64_t gold = int64_t(Rnd() % 4 == 0 ? Rnd() % 9 : Rnd() % 0x100000000ull);
        const int64_t monster = 1 + int64_t(Rnd() % 1100);
        std::vector<P::Member> m;
        int64_t id = 0;
        for (int64_t i = 0; i < n; ++i) {
            id += 1 + int64_t(Rnd() % 1000);
            m.push_back({id, 1 + int64_t(Rnd() % 1000)});
        }
        const auto p = P::BuildPlan(base, gold, monster, m);
        ++cases;
        bool ok = bool(p) && int64_t(p.lines.size()) == n;
        if (ok && n == 0) ok = p.killerFallbackGold == gold;
        if (ok && n > 0) {
            ok = p.killerFallbackGold == 0;
            const auto g = ModelGold(gold, n);
            int64_t sum = 0;
            for (int64_t i = 0; i < n && ok; ++i) {
                ok = p.lines[size_t(i)].characterId == m[size_t(i)].characterId &&
                     p.lines[size_t(i)].expIntended == ModelExp(base, n, monster, m[size_t(i)].level) &&
                     p.lines[size_t(i)].goldIntended == g[size_t(i)];
                sum += p.lines[size_t(i)].goldIntended;
            }
            ok = ok && sum == gold;  // nothing lost / created before the store cap
        }
        if (!ok && ++bad == 1)
            first = "n=" + std::to_string(n) + " base=" + std::to_string(base) + " gold=" + std::to_string(gold) +
                    " mon=" + std::to_string(monster);
    }
    Check(bad == 0, "plan/random-vs-independent-model-20000", std::to_string(cases) + " cases, " + std::to_string(bad) + " bad " + first);
}

static void GoldRules()
{
    // amount 0, < n, = n, % n != 0, the cap value UINT32_MAX.
    struct G { int64_t amount, n; std::vector<int64_t> want; };
    const std::vector<G> gs = {
        {0, 3, {0, 0, 0}}, {2, 3, {1, 1, 0}}, {3, 3, {1, 1, 1}}, {10, 3, {4, 3, 3}}, {11, 7, {2, 2, 2, 2, 1, 1, 1}},
        {4294967295LL, 7, {613566757, 613566757, 613566757, 613566756, 613566756, 613566756, 613566756}},
    };
    for (const auto& g : gs) {
        std::vector<P::Member> m;
        for (int64_t i = 0; i < g.n; ++i) m.push_back({10 + i * 3, 5});
        auto p = P::BuildPlan(1, g.amount, 5, m);
        bool ok = p && p.lines.size() == g.want.size();
        for (size_t i = 0; ok && i < g.want.size(); ++i) ok = p.lines[i].goldIntended == g.want[i];
        Check(ok, "plan/gold-" + std::to_string(g.amount) + "/" + std::to_string(g.n) + "-remainder-to-first-by-CharId");
    }
    auto empty = P::BuildPlan(500, 77, 5, {});
    Check(empty && empty.lines.empty() && empty.killerFallbackGold == 77, "plan/empty-eligible-killer-gets-gold");
    auto emptyNoGold = P::BuildPlan(500, 0, 5, {});
    Check(emptyNoGold && emptyNoGold.killerFallbackGold == 0, "plan/empty-eligible-no-gold");
}

static void Refusals()
{
    auto bad = [](const P::Plan& p) { return !p && p.lines.empty(); };
    Check(bad(P::BuildPlan(-1, 0, 5, {{1, 5}})), "plan/refuse-negative-exp");
    Check(bad(P::BuildPlan(1, -1, 5, {{1, 5}})), "plan/refuse-negative-gold");
    Check(bad(P::BuildPlan(1, 4294967296LL, 5, {{1, 5}})), "plan/refuse-gold-above-u32");
    Check(bad(P::BuildPlan(1, 0, 0, {{1, 5}})), "plan/refuse-monster-level-0");
    Check(bad(P::BuildPlan(1, 0, 65536, {{1, 5}})), "plan/refuse-monster-level-65536");
    Check(bad(P::BuildPlan(1, 0, 5, {{2, 5}, {1, 5}})), "plan/refuse-unsorted");
    Check(bad(P::BuildPlan(1, 0, 5, {{2, 5}, {2, 5}})), "plan/refuse-duplicate");
    Check(bad(P::BuildPlan(1, 0, 5, {{0, 5}})), "plan/refuse-zero-id");
    Check(bad(P::BuildPlan(1, 0, 5, {{1, 0}})), "plan/refuse-level-0");
    Check(bad(P::BuildPlan(1, 0, 5, {{1, 1001}})), "plan/refuse-level-above-curve16");
    std::vector<P::Member> eight;
    for (int i = 1; i <= 8; ++i) eight.push_back({i, 5});
    Check(bad(P::BuildPlan(1, 0, 5, eight)), "plan/refuse-8-recipients");
    // EXP cap: INT64_MAX base at 150% for one recipient overflows int64 -> refused (Overflow), never wrapped/saturated.
    auto ov = P::BuildPlan((std::numeric_limits<int64_t>::max)(), 0, 100, {{1, 1}});
    Check(!ov && ov.status == P::PlanStatus::Overflow, "plan/exp-overflow-refused");
    // Largest exactly-representable case: INT64_MAX base, N=1, d=0 (100%) -> INT64_MAX.
    auto mx = P::BuildPlan((std::numeric_limits<int64_t>::max)(), 0, 10, {{1, 10}});
    Check(mx && mx.lines[0].expIntended == (std::numeric_limits<int64_t>::max)(), "plan/exp-int64max-at-100pct");
}

// ---------------- request validation + fingerprint ----------------
static KillPartyRequest Req(const std::vector<P::Member>& m, int64_t killer, int64_t exp, int64_t gold, int64_t mon)
{
    KillPartyRequest r;
    r.base.request = {1, 2};
    r.base.entityId = 900; r.base.generation = 1; r.base.killerCharacterId = killer;
    r.base.expReward = exp; r.base.goldReward = gold; r.base.finalState = "hp=0"; r.base.eventPayload = "kill";
    r.base.actor = ActorFence{killer, 1, 1, 1, 0};
    r.monsterLevel = mon;
    const auto p = P::BuildPlan(exp, gold, mon, m);
    for (const auto& l : p.lines)
        r.awards.push_back({l.characterId, l.level, l.expIntended, l.goldIntended,
                            l.characterId == killer ? r.base.actor : ActorFence{l.characterId, 1, 1, 1, 0}});
    r.eligibleN = uint8_t(r.awards.size());
    return r;
}

static void RequestValidation()
{
    const Fence f{RegionKey{1, 1, 1}, NodeIdentity{1, 1}, 1};
    std::string fp, fp2;
    std::vector<detail::PartyParticipant> parts;
    auto ok = Req({{3, 10}, {5, 12}, {8, 9}}, 5, 1000, 100, 11);
    Check(detail::KillPartyFp(f, ok, false, fp, parts) == WErr::Ok && parts.size() == 3, "req/valid-3");
    bool sorted = true;
    for (size_t i = 1; i < parts.size(); ++i) sorted = sorted && parts[i - 1].characterId < parts[i].characterId;
    Check(sorted, "req/participants-sorted");
    // Killer not eligible: participant added with KillerOnly; empty set: KillerFallbackGold carrying the whole gold.
    auto notKiller = Req({{3, 10}, {8, 9}}, 5, 1000, 100, 11);
    Check(detail::KillPartyFp(f, notKiller, false, fp, parts) == WErr::Ok && parts.size() == 3 &&
              parts[1].characterId == 5 && parts[1].role == uint8_t(PartyAwardRole::KillerOnly) && parts[1].goldIntended == 0,
          "req/killer-only-participant");
    auto empty = Req({}, 5, 1000, 100, 11);
    Check(detail::KillPartyFp(f, empty, false, fp, parts) == WErr::Ok && parts.size() == 1 &&
              parts[0].role == uint8_t(PartyAwardRole::KillerFallbackGold) && parts[0].goldIntended == 100 && parts[0].expIntended == 0,
          "req/empty-killer-fallback-gold");
    // Refusals: a forged line (double floor value), N mismatch, Durable fields on LocalRoster, killer fence mismatch.
    auto forged = Req({{5, 10}, {9, 30}}, 5, 21, 0, 11);
    forged.awards[0].expIntended = 19;  // double-floor value
    Check(detail::KillPartyFp(f, forged, false, fp, parts) == WErr::InvalidInput, "req/refuse-double-floor-line");
    auto nm = ok;
    nm.eligibleN = 2;
    Check(detail::KillPartyFp(f, nm, false, fp, parts) == WErr::InvalidInput, "req/refuse-N-mismatch");
    auto pid = ok;
    pid.partyId = 4;
    Check(detail::KillPartyFp(f, pid, false, fp, parts) == WErr::InvalidInput, "req/refuse-partyId-on-LocalRoster");
    auto kf = ok;
    kf.awards[1].fence.epoch = 2;  // killer line fence differs from base.actor
    Check(detail::KillPartyFp(f, kf, false, fp, parts) == WErr::InvalidInput, "req/refuse-killer-fence-mismatch");
    auto unf = ok;
    unf.awards[0].fence = ActorFence{};
    Check(detail::KillPartyFp(f, unf, false, fp, parts) == WErr::InvalidInput, "req/refuse-unfenced-recipient");
    auto gold = ok;
    gold.awards[0].goldIntended += 1;
    Check(detail::KillPartyFp(f, gold, false, fp, parts) == WErr::InvalidInput, "req/refuse-forged-gold");
    // Fingerprint covers the party fields: a different eligible set / level / N changes it; fences do not.
    detail::KillPartyFp(f, ok, false, fp, parts);
    auto two = Req({{3, 10}, {5, 12}}, 5, 1000, 100, 11);
    detail::KillPartyFp(f, two, false, fp2, parts);
    Check(fp != fp2, "fp/eligible-set-in-fingerprint");
    auto lvl = Req({{3, 11}, {5, 12}, {8, 9}}, 5, 1000, 100, 11);
    detail::KillPartyFp(f, lvl, false, fp2, parts);
    Check(fp != fp2, "fp/own-level-in-fingerprint");
    auto mon = Req({{3, 10}, {5, 12}, {8, 9}}, 5, 1000, 100, 12);
    detail::KillPartyFp(f, mon, false, fp2, parts);
    Check(fp != fp2, "fp/monster-level-in-fingerprint");
    auto fence = ok;
    fence.awards[0].fence.expectedDataVersion = 9;
    detail::KillPartyFp(f, fence, false, fp2, parts);
    Check(fp == fp2, "fp/fences-not-in-fingerprint");
    // The plain kill fingerprint is a strict prefix: a party request never equals a plain kill's fingerprint.
    std::string plain;
    detail::KillFp(f, ok.base, plain, (std::numeric_limits<int64_t>::max)());
    Check(fp.size() > plain.size() && fp.compare(0, plain.size(), plain) == 0, "fp/extends-kill-fingerprint");
}

int main()
{
    ExactValues();
    Randomized();
    GoldRules();
    Refusals();
    RequestValidation();
    std::printf("party17_plan_tests/summary: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
