// Schema16 step E1 (networkless runtime): exp16::DecideKillApply / ToProgress / RequiredExp / NetworkStartRefusal /
// AdoptOpResultVersion and VitalsCore::TryRespawn64, driven by REAL KillOutcomes of a real SQLite WorldStore opened
// with ExperienceProfile::Exp16 (capped V16 handle). Usage: exp16_runtime_tests <work dir>.
// Mutation controls: every refusal case is the fresh-apply input with exactly ONE field changed, and the unchanged
// input is checked to Apply first, so a decision that ignores any single condition fails here.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16Migration.h"
#include "Persistence.h"
#include "WorldStore.h"
#include "sqlite3.h"
#include "../../Server/Core/Exp16Runtime.h"
#include "../../Server/Core/VitalsCore.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using namespace mmo::persist;
namespace fs = std::filesystem;
namespace e16 = mmo::core::exp16;
using deploy::FileDeployLock;
using offline::OfflineStatus;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
    std::fflush(stdout);
}
template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }

static std::string g_dir;
static int g_seq = 0;
static const std::string kId = "exp16_runtime_instance_01";
static constexpr int64_t kI64Max = (std::numeric_limits<int64_t>::max)();

static std::string Q1(sqlite3* h, const std::string& sql)
{
    sqlite3_stmt* s = nullptr;
    std::string out = "<none>";
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW) {
        auto* t = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        out = t ? t : "<null>";
    }
    sqlite3_finalize(s);
    return out;
}
static std::unique_ptr<FileDeployLock> Excl(const std::string& p)
{
    deploy::LockStatus st;
    std::string e;
    return FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, st, e);
}
static std::string MakeFresh16()
{
    const std::string p = g_dir + "/rt_" + std::to_string(++g_seq) + ".db";
    auto x = Excl(p);
    std::unique_ptr<Database> db;
    const OfflineStatus s = x ? offline::InitFresh(p, *x, 16, DbIdentity::Exact(kId), "exp16_runtime_tests", db) : OfflineStatus::Io;
    if (s != OfflineStatus::Ok) std::printf("  InitFresh failed: %s\n", offline::ToString(s));
    return p;
}
struct Capped { std::unique_ptr<FileDeployLock> lock; std::unique_ptr<Database> db; };
static Capped OpenV16(const std::string& p)
{
    Capped c;
    OpenRefusal why;
    std::string d;
    c.db = OpenCappedAcquire(p, CapPolicy{DbMode::V16, DbIdentity::Exact(kId), false}, c.lock, why, d);
    if (!c.db) std::printf("  capped open failed: %s %s\n", ToString(why), d.c_str());
    return c;
}
static int64_t NewChar(sqlite3* h, const std::string& name)
{
    if (sqlite3_exec(h, ("INSERT INTO accounts(username, password_hash) VALUES ('acc_" + name + "', 'x')").c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) return 0;
    const int64_t acc = sqlite3_last_insert_rowid(h);
    if (sqlite3_exec(h, ("INSERT INTO characters(account_id, name, class_id) VALUES (" + std::to_string(acc) + ", '" + name + "', 0)").c_str(),
                     nullptr, nullptr, nullptr) != SQLITE_OK)
        return 0;
    return sqlite3_last_insert_rowid(h);
}
struct Row { int64_t level = 0, exp = -1, gold = -1, dv = -1; };
static Row ReadRow(sqlite3* h, int64_t id)
{
    Row r;
    const std::string w = " FROM characters WHERE id = " + std::to_string(id);
    r.level = std::stoll(Q1(h, "SELECT level" + w));
    r.exp = std::stoll(Q1(h, "SELECT exp" + w));
    r.gold = std::stoll(Q1(h, "SELECT gold" + w));
    r.dv = std::stoll(Q1(h, "SELECT data_version" + w));
    return r;
}
struct Arena { Fence f; uint64_t seq = 0; uint64_t nextReq = 100; uint64_t nextEntity = 9000; };
static bool TakeLease(WorldStore& s, Arena& a)
{
    a.f = Fence{RegionKey{1, 1, 1}, NodeIdentity{100, 1}, 0};
    auto l = s.Acquire(a.f.region, a.f.owner, 600000);
    if (!Ok(l)) return false;
    a.f.epoch = V(l).epoch;
    a.seq = V(l).committedSeq;
    return true;
}
static uint64_t Spawn(WorldStore& s, Arena& a)
{
    const uint64_t entity = ++a.nextEntity;
    EntityState mob{entity, 2, 1, 1, true, "hp=1"};
    auto r = s.Append(a.f, {9, a.nextReq++}, a.seq, {{0, 0, 10, "spawn"}}, {mob});
    if (!Ok(r)) return 0;
    a.seq = V(r);
    return entity;
}
static KillRequest Kill(uint64_t reqLo, uint64_t entity, int64_t killer, int64_t exp, int64_t gold)
{
    KillRequest k;
    k.request = {7, reqLo}; k.entityId = entity; k.generation = 1; k.killerCharacterId = killer;
    k.expReward = exp; k.goldReward = gold; k.eventPayload = "kill"; k.finalState = "hp=0";
    return k;
}

// The input GameServer builds for a fresh reply that satisfies every condition (posted fence == current fence,
// same session/character, memVersion == expectedBefore, no unserialized change).
static e16::KillApplyInput FreshInput(int64_t cid, int64_t before, const KillOutcome& o)
{
    e16::KillApplyInput in;
    in.requestMatched = true;
    in.pendingCharacterId = cid;
    in.online = true;
    in.onlineCharacterId = cid;
    in.postedSession = in.currentSession = 7;
    in.fenceUsable = true;
    in.posted = in.current = e16::FenceId{1, 0x5678, 3};
    in.replayed = o.replayed;
    in.mustReload = o.mustReload;
    in.after = o.after;
    in.outcomeDataVersion = o.characterDataVersion;
    in.memVersion = before;
    in.expectedBefore = before;
    in.unserializedExpChange = false;
    return in;
}

// One real fresh kill: row (L0, E0, G0) -> CommitKill(award, gold) -> outcome. Checks the Exp16 decision applies
// exactly the committed row. Returns the outcome (for the refusal matrix).
static bool FreshCase(WorldStore& s, sqlite3* h, Arena& a, const std::string& name, int64_t L0, int64_t E0, int64_t G0,
                      int64_t award, int64_t gold, KillOutcome* outOutcome = nullptr, int64_t* outCid = nullptr, int64_t* outBefore = nullptr)
{
    const int64_t cid = NewChar(h, name);
    const std::string set = "UPDATE characters SET level = " + std::to_string(L0) + ", exp = " + std::to_string(E0) +
                            ", gold = " + std::to_string(G0) + " WHERE id = " + std::to_string(cid);
    char* err = nullptr;
    const bool setOk = cid > 0 && sqlite3_exec(h, set.c_str(), nullptr, nullptr, &err) == SQLITE_OK;
    if (err) { std::printf("  setup %s: %s\n", name.c_str(), err); sqlite3_free(err); }
    const Row before = setOk ? ReadRow(h, cid) : Row{};
    const uint64_t ent = Spawn(s, a);
    auto ko = s.CommitKill(a.f, a.seq, Kill(a.nextReq++, ent, cid, award, gold));
    if (!setOk || !ent || !Ok(ko)) { Check(false, name + "-commit"); return false; }
    const KillOutcome o = V(ko);
    a.seq = o.seq;
    const Row row = ReadRow(h, cid);
    const auto in = FreshInput(cid, before.dv, o);
    const auto d = e16::DecideKillApply(in);
    e16::Progress g;
    const bool conv = o.after && e16::ToProgress(*o.after, g);
    Check(!o.replayed && !o.mustReload && o.after.has_value() && d.action == e16::KillApply::Apply && conv &&
              g.level == row.level && (int64_t)g.exp == row.exp && (int64_t)g.gold == row.gold && g.dataVersion == row.dv &&
              row.dv == before.dv + 1,
          name, "L" + std::to_string(row.level) + " exp " + std::to_string(row.exp) + " gold " + std::to_string(row.gold) +
                    " dv " + std::to_string(row.dv) + " decision " + e16::ToString(d.why));
    if (outOutcome) *outOutcome = o;
    if (outCid) *outCid = cid;
    if (outBefore) *outBefore = before.dv;
    return true;
}

static void TestPure()
{
    // Candidate network gate (E3): Legacy unchanged; Exp16 needs build 2 AND a valid db_instance_id, then a protected factory open.
    Check(e16::NetworkWireReady(ExperienceProfile::Legacy) && !e16::NetworkStartRefusal(ExperienceProfile::Legacy, 1, false, false),
          "pure/legacy-network-start-allowed");
    Check(e16::NetworkWireReady(ExperienceProfile::Exp16) && !e16::NetworkStartRefusal(ExperienceProfile::Exp16, 2, true, true),
          "pure/exp16-network-start-allowed-all-conditions");
    Check(e16::NetworkStartRefusal(ExperienceProfile::Exp16, 1, true, true) != nullptr &&
          e16::NetworkStartRefusal(ExperienceProfile::Exp16, 3, true, true) != nullptr,
          "pure/exp16-network-start-refused-wrong-build");
    Check(e16::NetworkStartRefusal(ExperienceProfile::Exp16, 2, false, true) != nullptr, "pure/exp16-network-start-refused-no-id");
    Check(!e16::NetworkStartRefusal(ExperienceProfile::Exp16, 2, true, false), "pure/exp16-network-start-pg-protected-factory-required");
    Check(e16::NetworkStartRefusal(ExperienceProfile::Exp16, 2, false, false) != nullptr, "pure/exp16-network-pg-no-id-refused");
    const auto curve = Exp16Migration::BuildNewCurve();
    bool same = (bool)curve;
    for (int64_t L = 1; L < 1000 && same; ++L) same = curve.ThresholdFor((std::size_t)L) == std::optional<uint64_t>(e16::RequiredExp(L));
    Check(same && e16::RequiredExp(1000) == 10000000000ull && e16::RequiredExp(0) == 0 && e16::RequiredExp(1001) == 0,
          "pure/required-exp-equals-curve16");
    uint64_t u = 0; int64_t i = 0;
    Check(e16::ExpFromDb(kI64Max, u) && u == (uint64_t)kI64Max && !e16::ExpFromDb(-1, u) && e16::ExpFromDb(0, u) && u == 0,
          "pure/db-to-memory-signed-check");
    Check(e16::ExpToDb((uint64_t)kI64Max, i) && i == kI64Max && !e16::ExpToDb((uint64_t)kI64Max + 1, i) &&
              e16::ExpToDb(0x100000000ull, i) && i == 0x100000000LL,
          "pure/memory-to-db-signed-check");
    // ToProgress domain
    KillAfter good{1000, kI64Max, 5, 1, 0xffffffffLL, 9};
    e16::Progress g;
    Check(e16::ToProgress(good, g) && g.level == 1000 && g.exp == (uint64_t)kI64Max && g.gold == 0xffffffffu && g.dataVersion == 9,
          "pure/to-progress-max-values");
    const std::pair<const char*, std::function<void(KillAfter&)>> bad[] = {
        {"level0", [](KillAfter& a) { a.levelAfter = 0; }}, {"level1001", [](KillAfter& a) { a.levelAfter = 1001; }},
        {"exp-neg", [](KillAfter& a) { a.expAfter = -1; }}, {"gold-neg", [](KillAfter& a) { a.goldAfter = -1; }},
        {"gold-over-u32", [](KillAfter& a) { a.goldAfter = 0x100000000LL; }}, {"dv0", [](KillAfter& a) { a.dataVersionAfter = 0; }},
        {"applied-neg", [](KillAfter& a) { a.expApplied = -1; }}, {"capped-2", [](KillAfter& a) { a.expCapped = 2; }},
    };
    for (const auto& b : bad) {
        KillAfter a = good;
        b.second(a);
        e16::Progress keep{7, 7, 7, 7};
        Check(!e16::ToProgress(a, keep) && keep.level == 7 && keep.exp == 7, std::string("pure/to-progress-refuses-") + b.first);
    }
    // LastOpApplied adoption
    Check(e16::AdoptOpResultVersion(ExperienceProfile::Legacy, false) && e16::AdoptOpResultVersion(ExperienceProfile::Legacy, true) &&
              e16::AdoptOpResultVersion(ExperienceProfile::Exp16, false) && !e16::AdoptOpResultVersion(ExperienceProfile::Exp16, true),
          "pure/last-op-applied-replay-never-adopted-under-exp16");
    // Default input fails closed (unserializedExpChange defaults to true; nothing proven).
    e16::KillApplyInput def;
    Check(e16::DecideKillApply(def).action != e16::KillApply::Apply, "pure/default-input-never-applies");
}

static void TestVitals()
{
    namespace vit = mmo::core::vitals;
    const vit::MapRespawn map{};
    // Legacy equivalence on the uint32 domain (both profiles' arithmetic agree there).
    bool eq = true;
    for (uint32_t permille : {0u, 1u, 100u, 999u, 1000u, 5000u})
        for (uint64_t req : {(uint64_t)1, (uint64_t)100, (uint64_t)3731849658ull, (uint64_t)0xffffffffull})
            for (uint64_t e : {(uint64_t)0, (uint64_t)1, (uint64_t)99, (uint64_t)0xfffffffeull, (uint64_t)0xffffffffull}) {
                vit::RespawnConfig cfg; cfg.minDeadMs = 0; cfg.xpPenaltyPermille = permille;
                vit::Vitals v1 = vit::Init(0, 100, 0, 10, 5), v2 = v1;
                const auto r1 = vit::TryRespawn(v1, cfg, map, 10, 1, (uint32_t)e, (uint32_t)req);
                const auto r2 = vit::TryRespawn64(v2, cfg, map, 10, 1, e, req);
                eq = eq && r1.ok() && r2.ok() && r1.xpLoss == r2.xpLoss64 && r1.xpLoss64 == r1.xpLoss && r2.xpLoss == 0;
            }
    Check(eq, "vitals/wide-equals-legacy-on-u32-domain");
    // Wide values: exact floor, never above exp, no overflow at INT64_MAX / UINT64_MAX.
    auto loss = [&](uint64_t e, uint64_t req, uint32_t pm) {
        vit::RespawnConfig cfg; cfg.minDeadMs = 0; cfg.xpPenaltyPermille = pm;
        vit::Vitals v = vit::Init(0, 100, 0, 10, 5);
        return vit::TryRespawn64(v, cfg, map, 10, 1, e, req).xpLoss64;
    };
    Check(loss(0x200000000ull, 10000000000ull, 100) == 1000000000ull, "vitals/wide-loss-above-u32");
    Check(loss((uint64_t)kI64Max, 10000000000ull, 1000) == 10000000000ull, "vitals/wide-loss-level1000-base");
    Check(loss(5, 10000000000ull, 1000) == 5, "vitals/wide-loss-capped-by-exp");
    Check(vit::PenaltyMulDiv(UINT64_MAX, 1000) == UINT64_MAX && vit::PenaltyMulDiv(UINT64_MAX, 999) == UINT64_MAX / 1000 * 999 + (UINT64_MAX % 1000) * 999 / 1000 &&
              vit::PenaltyMulDiv(UINT64_MAX, 4000000000u) == UINT64_MAX && vit::PenaltyMulDiv(1999, 1) == 1,
          "vitals/muldiv-no-overflow");
    // Hooks: the 64-bit hook wins; the legacy hook is used only inside uint32.
    {
        vit::RespawnConfig cfg; cfg.minDeadMs = 0; cfg.xpPenaltyPermille = 100;
        cfg.xpPenaltyHook = [](uint32_t, uint32_t, uint32_t) { return 3u; };
        vit::Vitals v = vit::Init(0, 100, 0, 10, 5), v2 = v;
        // Schema16 E3 (review V4): legacy hook without hook64 -> refused for every value, vitals untouched.
        const auto r1 = vit::TryRespawn64(v, cfg, map, 10, 1, 1000, 1000);
        const auto r2 = vit::TryRespawn64(v2, cfg, map, 10, 1, 0x300000000ull, 0x100000000ull);
        Check(!r1.ok() && r1.refusal == vit::VitalsRefusal::PenaltyHook64Missing && v.dead && v.hp == 0 && !v.hasRespawnSeq,
              "vitals/legacy-hook-only-refused-in-u32");
        Check(!r2.ok() && r2.refusal == vit::VitalsRefusal::PenaltyHook64Missing && v2.dead && v2.hp == 0 && !v2.hasRespawnSeq,
              "vitals/legacy-hook-only-refused-above-u32");
        // Legacy TryRespawn (uint32 API) is unchanged: the legacy hook still decides.
        vit::Vitals v4 = vit::Init(0, 100, 0, 10, 5);
        Check(vit::TryRespawn(v4, cfg, map, 10, 1, 1000, 1000).xpLoss == 3, "vitals/legacy-api-hook-unchanged");
        cfg.xpPenaltyHook64 = [](uint64_t, uint64_t, uint64_t) { return (uint64_t)0x123456789ull; };
        vit::Vitals v3 = vit::Init(0, 100, 0, 10, 5);
        Check(vit::TryRespawn64(v3, cfg, map, 10, 1, 0x300000000ull, 0x100000000ull).xpLoss64 == 0x123456789ull, "vitals/hook64-used");
    }
}


// Exact oracle: floor(a * p / 1000) in 128-bit arithmetic on four 32-bit limbs (portable; MSVC has no __int128).
// Returns false when the exact value does not fit uint64 (the helper must then saturate to UINT64_MAX).
static bool ExactMulDiv(uint64_t a, uint32_t p, uint64_t& out)
{
    uint32_t limb[4] = {};  // little endian
    const uint64_t lo = (a & 0xffffffffull) * p, hi = (a >> 32) * p;
    uint64_t c = lo & 0xffffffffull; limb[0] = (uint32_t)c;
    c = (lo >> 32) + (hi & 0xffffffffull); limb[1] = (uint32_t)c;
    c = (c >> 32) + (hi >> 32); limb[2] = (uint32_t)c;
    limb[3] = (uint32_t)(c >> 32);
    uint64_t rem = 0;
    for (int i = 3; i >= 0; --i) {
        const uint64_t cur = (rem << 32) | limb[i];
        limb[i] = (uint32_t)(cur / 1000u);
        rem = cur % 1000u;
    }
    if (limb[3] || limb[2]) return false;
    out = ((uint64_t)limb[1] << 32) | limb[0];
    return true;
}
static void TestMulDivOracle()
{
    namespace vit = mmo::core::vitals;
    const uint64_t as[] = {0, 1, 999, 1000, 1001, 0xffffffffull, 0x100000000ull, 10000000000ull, (uint64_t)kI64Max - 1, (uint64_t)kI64Max,
                           (uint64_t)kI64Max + 1, 18446744073709551599ull, 1844674407370955999ull, UINT64_MAX - 1000, UINT64_MAX - 999,
                           UINT64_MAX - 2, UINT64_MAX - 1, UINT64_MAX};
    const uint32_t ps[] = {0, 1, 2, 7, 100, 999, 1000, 1001, 1999, 2000, 9999, 10000, 65535, 1000000, 0x7fffffffu, 0xfffffffeu, 0xffffffffu};
    int bad = 0, n = 0;
    for (uint64_t a : as)
        for (uint32_t p : ps) {
            uint64_t want = 0;
            const bool fits = ExactMulDiv(a, p, want);
            const uint64_t got = vit::PenaltyMulDiv(a, p);
            ++n;
            if (got != (fits ? want : UINT64_MAX)) {
                if (++bad <= 5) std::printf("  muldiv a=%llu p=%u got=%llu want=%s%llu\n", (unsigned long long)a, p, (unsigned long long)got,
                                            fits ? "" : "SAT/", (unsigned long long)(fits ? want : UINT64_MAX));
            }
        }
    // Pseudo-random sweep (fixed seed, splitmix64) over the full domain.
    uint64_t x = 0x9e3779b97f4a7c15ull;
    auto next = [&] { uint64_t z = (x += 0x9e3779b97f4a7c15ull); z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull; z = (z ^ (z >> 27)) * 0x94d049bb133111ebull; return z ^ (z >> 31); };
    for (int i = 0; i < 200000; ++i) {
        const uint64_t a = next() >> (next() % 64);
        const uint32_t p = (uint32_t)(next() >> (32 + next() % 32));
        uint64_t want = 0;
        const bool fits = ExactMulDiv(a, p, want);
        ++n;
        if (vit::PenaltyMulDiv(a, p) != (fits ? want : UINT64_MAX)) ++bad;
    }
    Check(bad == 0, "vitals/muldiv-exact-128bit-oracle", std::to_string(n) + " cases, " + std::to_string(bad) + " mismatches");
    // Codex review counterexamples (REVIEW.md): saturation, not 8374; exact UINT64_MAX-1 at p=1000.
    Check(vit::PenaltyMulDiv(18446744073709551599ull, 10000) == UINT64_MAX, "vitals/muldiv-review-cex-saturates");
    // 1844674407370955999 * 10 = 18446744073709559990 > UINT64_MAX: saturates (was 8374 before the fix).
    Check(vit::PenaltyMulDiv(1844674407370955999ull, 10000) == UINT64_MAX, "vitals/muldiv-review-cex2-saturates");
    Check(vit::PenaltyMulDiv(UINT64_MAX - 1, 1000) == UINT64_MAX - 1, "vitals/muldiv-review-exact-u64max-minus-1");
    {
        vit::RespawnConfig cfg; cfg.minDeadMs = 3; cfg.xpPenaltyPermille = 10000;
        vit::Vitals v = vit::Init(0, 100, 0, 50, 10);
        const auto r = vit::TryRespawn64(v, cfg, vit::MapRespawn{}, 13, 1, (uint64_t)kI64Max, 1844674407370955999ull);
        Check(r.ok() && r.needSave && r.xpLoss64 == (uint64_t)kI64Max, "vitals/tryrespawn64-review-cex-loss-is-exp",
              std::to_string(r.xpLoss64));
    }
}

static void TestRealStore()
{
    const std::string p = MakeFresh16();
    auto c = OpenV16(p);
    std::string e;
    auto s = c.db ? WorldStore::Open(*c.db, ExperienceProfile::Exp16, e) : nullptr;
    if (!s) { Check(false, "store/exp16-open", e); return; }
    s->AllowUnfencedActorsForTests(true);
    sqlite3* h = c.db->Handle();
    Arena a;
    if (!TakeLease(*s, a)) { Check(false, "store/lease"); return; }

    KillOutcome base;
    int64_t cid = 0, before = 0;
    FreshCase(*s, h, a, "store/fresh-small-no-levelup", 1, 0, 0, 5, 3, &base, &cid, &before);
    FreshCase(*s, h, a, "store/fresh-levelup-chain", 1, 0, 10, 10 + 80 + 270 + 7, 4);  // 10*L^3 thresholds L1..3
    FreshCase(*s, h, a, "store/fresh-wide-award-above-u32", 1, 0, 0, 0x100000005LL, 0);
    FreshCase(*s, h, a, "store/fresh-wide-at-level-1000", 1000, 0x200000000LL, 0, 0x300000000LL, 0);
    FreshCase(*s, h, a, "store/fresh-gold-cap", 5, 0, 0xfffffff0LL, 1, 0x100);
    {
        KillOutcome capO;
        FreshCase(*s, h, a, "store/fresh-int64-cap", 1000, kI64Max - 5, 0, 10, 0, &capO);
        Check(capO.after && capO.after->expAfter == kI64Max && capO.after->expCapped == 1 && capO.after->expApplied == 5,
              "store/cap-receipt-int64max-capped");
    }

    // Refusal matrix: each mutation of the fresh input must reload (Nothing for offline / lease lost).
    const auto fresh = FreshInput(cid, before, base);
    Check(e16::DecideKillApply(fresh).action == e16::KillApply::Apply, "matrix/control-unmutated-applies");
    struct M { const char* name; std::function<void(e16::KillApplyInput&)> f; e16::KillApply want; e16::KillRefusal why; };
    using KA = e16::KillApply; using KR = e16::KillRefusal;
    const M muts[] = {
        {"offline", [](e16::KillApplyInput& i) { i.online = false; }, KA::Nothing, KR::Offline},
        {"lease-lost", [](e16::KillApplyInput& i) { i.leaseLost = true; }, KA::Nothing, KR::LeaseLost},
        {"must-reload", [](e16::KillApplyInput& i) { i.mustReload = true; }, KA::Reload, KR::MustReload},
        {"replayed", [](e16::KillApplyInput& i) { i.replayed = true; }, KA::Reload, KR::Replayed},
        {"no-after", [](e16::KillApplyInput& i) { i.after.reset(); }, KA::Reload, KR::NoAfter},
        {"request-mismatch", [](e16::KillApplyInput& i) { i.requestMatched = false; }, KA::Reload, KR::RequestMismatch},
        {"other-character", [](e16::KillApplyInput& i) { i.onlineCharacterId += 1; }, KA::Reload, KR::OtherCharacter},
        {"other-session", [](e16::KillApplyInput& i) { i.currentSession += 1; }, KA::Reload, KR::OtherSession},
        {"fence-unusable", [](e16::KillApplyInput& i) { i.fenceUsable = false; }, KA::Reload, KR::FenceUnusable},
        {"fence-node", [](e16::KillApplyInput& i) { i.current.node += 1; }, KA::Reload, KR::FenceMismatch},
        {"fence-boot", [](e16::KillApplyInput& i) { i.current.boot += 1; }, KA::Reload, KR::FenceMismatch},
        {"fence-epoch", [](e16::KillApplyInput& i) { i.current.epoch += 1; }, KA::Reload, KR::FenceMismatch},
        {"posted-fence-empty", [](e16::KillApplyInput& i) { i.posted = e16::FenceId{}; }, KA::Reload, KR::FenceMismatch},
        {"held", [](e16::KillApplyInput& i) { i.held = true; }, KA::Reload, KR::HeldOrReloading},
        {"reload-in-flight", [](e16::KillApplyInput& i) { i.reloadInFlight = true; }, KA::Reload, KR::HeldOrReloading},
        {"mem-version-ahead", [](e16::KillApplyInput& i) { i.memVersion += 1; }, KA::Reload, KR::MemVersion},
        {"mem-version-behind", [](e16::KillApplyInput& i) { i.memVersion -= 1; }, KA::Reload, KR::MemVersion},
        {"after-version-plus2", [](e16::KillApplyInput& i) { i.after->dataVersionAfter += 1; i.outcomeDataVersion += 1; }, KA::Reload, KR::AfterVersion},
        {"outcome-version", [](e16::KillApplyInput& i) { i.outcomeDataVersion += 1; }, KA::Reload, KR::OutcomeVersion},
        {"unserialized-exp", [](e16::KillApplyInput& i) { i.unserializedExpChange = true; }, KA::Reload, KR::UnserializedExp},
        {"after-level-out-of-range", [](e16::KillApplyInput& i) { i.after->levelAfter = 1001; }, KA::Reload, KR::AfterRange},
        {"after-gold-out-of-range", [](e16::KillApplyInput& i) { i.after->goldAfter = 0x100000000LL; }, KA::Reload, KR::AfterRange},
    };
    for (const auto& m : muts) {
        auto in = fresh;
        m.f(in);
        const auto d = e16::DecideKillApply(in);
        Check(d.action == m.want && d.why == m.why, std::string("matrix/") + m.name, e16::ToString(d.why));
    }

    // Real replay: the same RequestId again -> replayed + mustReload from the store -> Reload, no after applied.
    {
        const int64_t rc = NewChar(h, "replayer");
        const Row r0 = ReadRow(h, rc);
        const uint64_t ent = Spawn(*s, a);
        const KillRequest k = Kill(a.nextReq++, ent, rc, 50, 5);
        auto first = s->CommitKill(a.f, a.seq, k);
        if (Ok(first)) a.seq = V(first).seq;
        const Row r1 = ReadRow(h, rc);
        auto again = s->CommitKill(a.f, a.seq, k);
        const Row r2 = ReadRow(h, rc);
        const bool ok = Ok(first) && Ok(again);
        const auto d = ok ? e16::DecideKillApply(FreshInput(rc, r0.dv, V(again))) : e16::KillApplyDecision{};
        Check(ok && V(again).replayed && V(again).mustReload && d.action == e16::KillApply::Reload && d.why == e16::KillRefusal::MustReload &&
                  r1.dv == r0.dv + 1 && r2.dv == r1.dv && r2.exp == r1.exp,
              "store/replay-must-reload-not-applied", ok ? e16::ToString(d.why) : "commit failed");
    }
    // A Legacy-profile outcome (no after) under the Exp16 decision: never applied.
    {
        KillOutcome legacyLike(false, 1, before + 1);
        Check(e16::DecideKillApply(FreshInput(cid, before, legacyLike)).why == e16::KillRefusal::NoAfter, "store/legacy-outcome-without-after-reloads");
    }
    s->Release(a.f);
}

int main(int argc, char** argv)
{
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/exp16_runtime_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    TestPure();
    TestVitals();
    TestMulDivOracle();
    TestRealStore();
    std::printf("exp16_runtime_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    return g_fail == 0 ? 0 : 1;
}
