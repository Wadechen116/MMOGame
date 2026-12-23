// Schema17 party award: CRASH-WINDOW tests of CommitKillParty16 (existing store API only; no product code changed).
//
// The writer "dies" at each point of the kill, the store/connection is abandoned WITHOUT a commit, the database is
// reopened by a fresh store, and the retry protocol is replayed:
//   C1 dies inside the transaction after every write, before COMMIT (SQLite: commit hook aborts the COMMIT;
//      PG: a test-only deferred constraint trigger stalls at COMMIT and the backend is terminated);
//   C1b (PG only) dies while still taking the row locks (backend terminated while blocked on a member row);
//   C2 COMMIT succeeds, the reply is lost, the process dies, reopen, retry with the same RequestId;
//   C3 same RequestId retried after reopen with REFRESHED fences + current sequence;
//   C4 retry after another kill on the same members advanced every data_version and the region sequence;
//   C5 a member's lease expires between plan and commit (and the process dies afterwards).
//   C6 Conflict is final: same RequestId with another plan stays Conflict before and after reopen.
// Invariant for every case: every member of the plan is credited EXACTLY once or not at all, all together.
// Replays return Replayed + mustReload (no lines); Conflict writes nothing and is final.
//
// Mutant: ReplayBlind wraps the real store and re-keys a RequestId it has already sent (= replay lookup disabled).
// The suite runs once more against it and must FAIL checks (mutant caught); a classifier self-test corrupts one
// member to prove the exactly-once checker detects partial credit.
//
// Build: party17_crash_tests (SQLite, arg = work dir; 77 if deploy locks unsupported, e.g. WSL 9p).
//        party17_pg_crash_tests (MMO_P17C_PG; needs MMO_PG_CONNINFO without password; unset -> NOT TESTED, 77).
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "PartyAwardPlan17.h"
#include "Persistence.h"
#include "IWorldStore.h"
#ifdef MMO_P17C_PG
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16Migration.h"
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgExp16Upgrade.h"
#include "PgParty17Upgrade.h"
#include "PgWorldStore.h"
#else
#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16Migration.h"
#include "Party17Upgrade.h"
#include "WorldStore.h"
#include "WorldStoreCommon.h"
#include "sqlite3.h"
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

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

static int g_pass = 0, g_fail = 0;
static bool g_mutantRun = false;
static int g_mutCaught = 0, g_mutPassed = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (g_mutantRun) {
        if (ok) ++g_mutPassed; else ++g_mutCaught;
        std::printf("%s: [mutant replay-blind] %s%s%s\n", ok ? "survived" : "CAUGHT", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
        return;
    }
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
    std::fflush(stdout);
}
template <typename T> static bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> static WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> static const T& V(const WResult<T>& r) { return std::get<T>(r); }
static std::string S(int64_t v) { return std::to_string(v); }
static const char* St(PartyKillStatus s)
{
    switch (s) {
    case PartyKillStatus::Committed: return "Committed";
    case PartyKillStatus::Replayed: return "Replayed";
    case PartyKillStatus::Conflict: return "Conflict";
    case PartyKillStatus::FenceFailed: return "FenceFailed";
    case PartyKillStatus::Unsupported: return "Unsupported";
    }
    return "?";
}
static std::string Desc(const WResult<KillPartyOutcome>& r)
{
    return Ok(r) ? std::string(St(V(r).status)) + " seq=" + std::to_string(V(r).seq) + " lines=" + std::to_string(V(r).lines.size()) +
                       " mustReload=" + (V(r).mustReload ? "1" : "0")
                 : std::string("err ") + ToString(Err(r));
}

// ---------------- mutant: replay lookup disabled (re-keys an already-sent RequestId) ----------------
class ReplayBlind final : public IWorldStore {
public:
    explicit ReplayBlind(IWorldStore& in) : in_(in) {}
    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override { return in_.LoadRegion(r); }
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t a, uint32_t m) override { return in_.ReadEvents(r, a, m); }
    WResult<RegionHead> ReadRegionHead(const RegionKey& r) override { return in_.ReadRegionHead(r); }
    WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& w, uint32_t t) override { return in_.Acquire(r, w, t); }
    WResult<Lease> Renew(const Fence& f, uint32_t t) override { return in_.Renew(f, t); }
    WResult<persist::Unit> Release(const Fence& f) override { return in_.Release(f); }
    WResult<uint64_t> Append(const Fence& f, const RequestId& q, uint64_t s, std::vector<Event> e, const std::vector<EntityState>& u) override
    {
        return in_.Append(f, q, s, std::move(e), u);
    }
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t s, const KillRequest& k) override { return in_.CommitKill(f, s, k); }
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t s, const PickupRequest& p) override { return in_.CommitPickup(f, s, p); }
    WResult<uint64_t> ExpireGroundItems(const Fence& f, const RequestId& q, uint64_t s, const std::vector<ItemKey>& i) override
    {
        return in_.ExpireGroundItems(f, q, s, i);
    }
    WResult<uint32_t> CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& b) override { return in_.CheckpointMonsterHp(f, b); }
    WResult<KillPartyOutcome> CommitKillParty16(const Fence& f, uint64_t s, const KillPartyRequest& k) override
    {
        KillPartyRequest c = k;
        int n = 0;
        for (const auto& q : seen_) if (q == k.base.request) ++n;
        seen_.push_back(k.base.request);
        if (n > 0) c.base.request.lo += 1000000ull * uint64_t(n);  // the "lookup" never finds the earlier commit
        return in_.CommitKillParty16(f, s, c);
    }
private:
    IWorldStore& in_;
    static std::vector<RequestId> seen_;  // survives a reopen (models a store whose lookup ignores durable history)
};
std::vector<RequestId> ReplayBlind::seen_;

// ---------------- backend abstraction ----------------
class Backend {
public:
    virtual ~Backend() = default;
    virtual bool Setup(const std::string& tag, const std::vector<int64_t>& levels) = 0;
    virtual IWorldStore* Real() = 0;
    virtual bool ReopenImpl() = 0;  // abandon the store + connection (no commit), open a new store on the same DB
    virtual int64_t I(const std::string& sql) = 0;  // -999 on error
    virtual bool X(const std::string& sql) = 0;
    virtual std::string NowMs() = 0;
    // Dies INSIDE the transaction after all writes, before COMMIT. Returns the (abandoned) store's answer.
    virtual WResult<KillPartyOutcome> CommitDying(const KillPartyRequest& r, std::string& how) = 0;
    virtual bool HasLockKill() { return false; }
    virtual WResult<KillPartyOutcome> CommitDyingAtLock(const KillPartyRequest&, std::string&) { return WErr::Io; }

    IWorldStore& Store()
    {
        if (g_mutantRun) {
            if (!mut_ || mutFor_ != Real()) { mut_ = std::make_unique<ReplayBlind>(*Real()); mutFor_ = Real(); }
            return *mut_;
        }
        return *Real();
    }
    bool Reopen()
    {
        mut_.reset();
        mutFor_ = nullptr;
        if (!ReopenImpl()) return false;
        auto l = Store().Acquire(f.region, f.owner, 60000);  // same node+boot: valid lease returned unchanged
        if (!Ok(l)) { std::printf("  re-acquire: %s\n", ToString(Err(l))); return false; }
        f.epoch = V(l).epoch;
        seq = V(l).committedSeq;
        return true;
    }
    bool Begin(const std::string& tag, const std::vector<int64_t>& levels)
    {
        mut_.reset();
        mutFor_ = nullptr;
        ids.clear();
        if (!Setup(tag, levels)) return false;
        f = Fence{RegionKey{1, 1, 1}, NodeIdentity{100, 1}, 0};
        auto l = Store().Acquire(f.region, f.owner, 60000);
        if (!Ok(l)) return false;
        f.epoch = V(l).epoch;
        seq = V(l).committedSeq;
        return true;
    }
    bool Spawn(uint64_t entity)
    {
        EntityState mob{entity, 2, 1, 1, true, "hp=1"};
        auto r = Store().Append(f, {9, nextReq++}, seq, {{0, 0, 10, "spawn"}}, {mob});
        if (!Ok(r)) return false;
        seq = V(r);
        return true;
    }
    ActorFence FenceOf(int64_t id) { return ActorFence{id, 100, 1, 1, I("SELECT data_version FROM characters WHERE id = " + S(id))}; }
    KillPartyRequest Req(uint64_t reqLo, uint64_t entity, int64_t killer, const std::vector<int64_t>& eligible, int64_t exp, int64_t gold,
                         int64_t mon)
    {
        KillPartyRequest r;
        r.base.request = {0x17C, reqLo};
        r.base.entityId = entity; r.base.generation = 1; r.base.killerCharacterId = killer;
        r.base.expReward = exp; r.base.goldReward = gold; r.base.eventPayload = "kill"; r.base.finalState = "hp=0";
        r.base.actor = FenceOf(killer);
        r.monsterLevel = mon;
        std::vector<party17::Member> m;
        for (int64_t id : eligible) m.push_back({id, I("SELECT level FROM characters WHERE id = " + S(id))});
        const auto plan = party17::BuildPlan(exp, gold, mon, m);
        for (const auto& l : plan.lines) r.awards.push_back({l.characterId, l.level, l.expIntended, l.goldIntended, FenceOf(l.characterId)});
        r.eligibleN = uint8_t(r.awards.size());
        return r;
    }
    // Same request content, fences re-read from the current rows (what a restarted owner would send).
    KillPartyRequest Refresh(KillPartyRequest r)
    {
        r.base.actor = FenceOf(r.base.killerCharacterId);
        for (auto& l : r.awards) l.fence = FenceOf(l.characterId);
        return r;
    }
    bool ExpireLease(int64_t id) { return X("UPDATE character_leases SET expires_db_ms = 1 WHERE character_id = " + S(id)); }
    bool RenewLease(int64_t id) { return X("UPDATE character_leases SET expires_db_ms = " + NowMs() + " + 600000 WHERE character_id = " + S(id)); }

    struct Row { int64_t level = 0, exp = 0, gold = 0, dv = 0; };
    using Snap = std::map<int64_t, Row>;
    Snap Take()
    {
        Snap s;
        for (int64_t id : ids)
            s[id] = Row{I("SELECT level FROM characters WHERE id = " + S(id)), I("SELECT exp FROM characters WHERE id = " + S(id)),
                        I("SELECT gold FROM characters WHERE id = " + S(id)), I("SELECT data_version FROM characters WHERE id = " + S(id))};
        return s;
    }
    // Exactly-once classifier: 0 = nobody credited, 1 = every plan member credited exactly once (EXP/gold deltas ==
    // intended, data_version + 1, receipts == plan size, entity dead), -1 = anything else (partial / double / torn).
    // Rows outside the plan must be unchanged in both outcomes.
    int Classify(const KillPartyRequest& r, const Snap& pre, std::string& why)
    {
        const Snap now = Take();
        int none = 0, once = 0, other = 0;
        for (const auto& l : r.awards) {
            const Row& a = pre.at(l.characterId);
            const Row& b = now.at(l.characterId);
            if (b.level == a.level && b.exp == a.exp && b.gold == a.gold && b.dv == a.dv) ++none;
            else if (b.level == a.level && b.exp == a.exp + l.expIntended && b.gold == a.gold + l.goldIntended && b.dv == a.dv + 1) ++once;
            else { ++other; why += " char" + S(l.characterId) + " d_exp=" + S(b.exp - a.exp) + " d_gold=" + S(b.gold - a.gold) + " d_dv=" + S(b.dv - a.dv); }
        }
        for (const auto& kv : pre) {
            bool inPlan = false;
            for (const auto& l : r.awards) inPlan = inPlan || l.characterId == kv.first;
            const Row& b = now.at(kv.first);
            if (!inPlan && (b.exp != kv.second.exp || b.gold != kv.second.gold || b.dv != kv.second.dv)) { ++other; why += " outsider" + S(kv.first) + " moved"; }
        }
        const int64_t receipts = I("SELECT count(*) FROM world_kill_awards WHERE entity_id = " + S(int64_t(r.base.entityId)));
        const int64_t alive = I("SELECT CAST(alive AS INTEGER) FROM world_entities WHERE entity_id = " + S(int64_t(r.base.entityId)));
        const int n = int(r.awards.size());
        why += " none=" + S(none) + " once=" + S(once) + " other=" + S(other) + " receipts=" + S(receipts) + " alive=" + S(alive);
        if (other == 0 && none == n && receipts == 0 && alive == 1) return 0;
        if (other == 0 && once == n && receipts == n && alive == 0) return 1;
        return -1;
    }

    Fence f;
    uint64_t seq = 0, nextReq = 100;
    std::vector<int64_t> ids;
private:
    std::unique_ptr<ReplayBlind> mut_;
    IWorldStore* mutFor_ = nullptr;
};

// ---------------- cases (backend-neutral) ----------------
static const std::vector<int64_t> kLevels = {10, 11, 12, 13, 14};
static constexpr int64_t kExp = 20, kGold = 103, kMon = 12;

// Verifies the replay contract of an already-committed RequestId.
static void ExpectReplay(Backend& b, const std::string& t, const WResult<KillPartyOutcome>& rp, size_t n)
{
    Check(Ok(rp) && V(rp).status == PartyKillStatus::Replayed && V(rp).mustReload && V(rp).lines.empty() && V(rp).historical.size() == n,
          t + "/replay-Replayed+mustReload+no-lines", Desc(rp));
    (void)b;
}

static void CaseDieBeforeCommit(Backend& b, const std::string& P)
{
    const std::string t = P + "/C1-die-before-commit";
    if (!b.Begin("c1", kLevels) || !b.Spawn(5001)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto rq = b.Req(1, 5001, b.ids[0], b.ids, kExp, kGold, kMon);
    std::string how, why;
    const auto dead = b.CommitDying(rq, how);
    Check(!Ok(dead) || V(dead).status != PartyKillStatus::Committed, t + "/dying-writer-got-no-Committed", how + " " + Desc(dead));
    if (!b.Reopen()) { Check(false, t + "/reopen"); return; }
    Check(b.Classify(rq, pre, why) == 0, t + "/after-reopen-nobody-credited", why);
    // Retry with the SAME RequestId (original fences are still current: nothing moved).
    auto r1 = b.Store().CommitKillParty16(b.f, b.seq, rq);
    Check(Ok(r1) && V(r1).status == PartyKillStatus::Committed && V(r1).lines.size() == rq.awards.size(), t + "/retry-Committed-once", Desc(r1));
    if (Ok(r1)) b.seq = V(r1).seq;
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, t + "/every-member-credited-exactly-once", why);
    // And a second crash after that commit: reopen, retry again -> Replayed, still exactly once.
    if (!b.Reopen()) { Check(false, t + "/reopen2"); return; }
    ExpectReplay(b, t + "/second-retry", b.Store().CommitKillParty16(b.f, b.seq, rq), rq.awards.size());
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, t + "/still-exactly-once-after-replay", why);
}

static void CaseDieAtLock(Backend& b, const std::string& P)
{
    if (!b.HasLockKill()) return;
    const std::string t = P + "/C1b-die-while-locking";
    if (!b.Begin("c1b", kLevels) || !b.Spawn(5101)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto rq = b.Req(11, 5101, b.ids[1], b.ids, kExp, kGold, kMon);
    std::string how, why;
    const auto dead = b.CommitDyingAtLock(rq, how);
    Check(!Ok(dead) || V(dead).status != PartyKillStatus::Committed, t + "/dying-writer-got-no-Committed", how + " " + Desc(dead));
    if (!b.Reopen()) { Check(false, t + "/reopen"); return; }
    const int c = b.Classify(rq, pre, why);
    Check(c == 0, t + "/after-reopen-nobody-credited", why);
    auto r1 = b.Store().CommitKillParty16(b.f, b.seq, rq);
    Check(Ok(r1) && V(r1).status == PartyKillStatus::Committed, t + "/retry-Committed", Desc(r1));
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, t + "/every-member-credited-exactly-once", why);
}

static void CaseReplyLost(Backend& b, const std::string& P)
{
    const std::string t = P + "/C2-commit-then-die-before-reply";
    if (!b.Begin("c2", kLevels) || !b.Spawn(5002)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto rq = b.Req(2, 5002, b.ids[2], b.ids, kExp, kGold, kMon);
    const uint64_t staleSeq = b.seq;
    {
        auto lost = b.Store().CommitKillParty16(b.f, b.seq, rq);  // reply discarded: the process "dies" here
        Check(Ok(lost) && V(lost).status == PartyKillStatus::Committed, t + "/commit-reached-db", Desc(lost));
    }
    if (!b.Reopen()) { Check(false, t + "/reopen"); return; }
    std::string why;
    Check(b.Classify(rq, pre, why) == 1, t + "/durable-after-reopen-exactly-once", why);
    // Retry the byte-identical request (stale fences + stale expected sequence): Replayed, nothing granted twice.
    ExpectReplay(b, t + "/retry-same-request", b.Store().CommitKillParty16(b.f, staleSeq, rq), rq.awards.size());
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, t + "/still-exactly-once", why);
    // C3: retry after reopen with REFRESHED fences and the current sequence (what a restarted owner sends).
    const auto fresh = b.Refresh(rq);
    ExpectReplay(b, P + "/C3-retry-refreshed-fences-after-reopen", b.Store().CommitKillParty16(b.f, b.seq, fresh), rq.awards.size());
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, P + "/C3-still-exactly-once", why);
    // Repeated retries never change anything (10x).
    bool allReplayed = true;
    for (int i = 0; i < 10; ++i) {
        auto r = b.Store().CommitKillParty16(b.f, b.seq, i % 2 ? rq : fresh);
        allReplayed = allReplayed && Ok(r) && V(r).status == PartyKillStatus::Replayed && V(r).mustReload;
    }
    why.clear();
    Check(allReplayed && b.Classify(rq, pre, why) == 1, P + "/C3-10-retries-all-Replayed-exactly-once", why);
}

static void CaseAdvanced(Backend& b, const std::string& P)
{
    const std::string t = P + "/C4-retry-after-another-kill-advanced";
    if (!b.Begin("c4", kLevels) || !b.Spawn(5003) || !b.Spawn(5004)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto a = b.Req(3, 5003, b.ids[0], b.ids, kExp, kGold, kMon);
    const uint64_t seqA = b.seq;
    auto ra = b.Store().CommitKillParty16(b.f, b.seq, a);  // reply lost
    Check(Ok(ra) && V(ra).status == PartyKillStatus::Committed, t + "/A-committed", Desc(ra));
    if (!b.Reopen()) { Check(false, t + "/reopen1"); return; }
    // Kill B on the same members (fresh fences): every data_version and the region sequence move on.
    const auto mid = b.Take();
    const auto bq = b.Req(4, 5004, b.ids[4], b.ids, kExp, kGold, kMon);
    auto rb = b.Store().CommitKillParty16(b.f, b.seq, bq);
    Check(Ok(rb) && V(rb).status == PartyKillStatus::Committed, t + "/B-committed", Desc(rb));
    if (Ok(rb)) b.seq = V(rb).seq;
    std::string why;
    Check(b.Classify(bq, mid, why) == 1, t + "/B-exactly-once", why);
    const auto afterB = b.Take();
    if (!b.Reopen()) { Check(false, t + "/reopen2"); return; }
    // Retry A as originally sent (stale fences, stale expected sequence): Replayed, nothing moves.
    ExpectReplay(b, t + "/A-retry-stale", b.Store().CommitKillParty16(b.f, seqA, a), a.awards.size());
    ExpectReplay(b, t + "/A-retry-refreshed", b.Store().CommitKillParty16(b.f, b.seq, b.Refresh(a)), a.awards.size());
    const auto now = b.Take();
    bool same = true;
    for (const auto& kv : afterB) same = same && now.at(kv.first).exp == kv.second.exp && now.at(kv.first).gold == kv.second.gold &&
                                         now.at(kv.first).dv == kv.second.dv;
    Check(same, t + "/A-retries-move-nothing");
    // Each member: total credit == A + B exactly (never A twice).
    bool totals = true;
    for (size_t i = 0; i < a.awards.size(); ++i) {
        const int64_t id = a.awards[i].characterId;
        totals = totals && now.at(id).exp == pre.at(id).exp + a.awards[i].expIntended + bq.awards[i].expIntended &&
                 now.at(id).gold == pre.at(id).gold + a.awards[i].goldIntended + bq.awards[i].goldIntended && now.at(id).dv == pre.at(id).dv + 2;
    }
    Check(totals, t + "/totals-equal-A-plus-B-exactly");
}

static void CaseLeaseExpires(Backend& b, const std::string& P)
{
    const std::string t = P + "/C5-lease-expires-between-plan-and-commit";
    if (!b.Begin("c5", kLevels) || !b.Spawn(5005)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto rq = b.Req(5, 5005, b.ids[0], b.ids, kExp, kGold, kMon);  // planned while every lease is valid
    const int64_t victim = b.ids[3];
    b.ExpireLease(victim);
    auto r = b.Store().CommitKillParty16(b.f, b.seq, rq);
    Check(Ok(r) && V(r).status == PartyKillStatus::FenceFailed && V(r).failedCharacterId == victim && V(r).failure == WErr::ActorLeaseExpired,
          t + "/FenceFailed-ActorLeaseExpired", Desc(r) + " failed=" + (Ok(r) ? S(V(r).failedCharacterId) : ""));
    if (!b.Reopen()) { Check(false, t + "/reopen"); return; }  // the writer dies after the refusal
    std::string why;
    Check(b.Classify(rq, pre, why) == 0, t + "/nobody-credited-all-together", why);
    // Still expired after reopen: same RequestId refused again, nothing recorded.
    auto r2 = b.Store().CommitKillParty16(b.f, b.seq, rq);
    Check(Ok(r2) && V(r2).status == PartyKillStatus::FenceFailed, t + "/retry-while-expired-still-FenceFailed", Desc(r2));
    why.clear();
    Check(b.Classify(rq, pre, why) == 0, t + "/still-nobody", why);
    // The member's lease is renewed: the same RequestId (FenceFailed recorded nothing) commits exactly once.
    b.RenewLease(victim);
    auto r3 = b.Store().CommitKillParty16(b.f, b.seq, rq);
    Check(Ok(r3) && V(r3).status == PartyKillStatus::Committed, t + "/after-renew-same-id-Committed", Desc(r3));
    if (Ok(r3)) b.seq = V(r3).seq;
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, t + "/exactly-once-after-renew", why);
    if (!b.Reopen()) { Check(false, t + "/reopen2"); return; }
    ExpectReplay(b, t + "/replay-after-reopen", b.Store().CommitKillParty16(b.f, b.seq, rq), rq.awards.size());
    why.clear();
    Check(b.Classify(rq, pre, why) == 1, t + "/exactly-once-after-replay", why);
}

static void CaseConflictFinal(Backend& b, const std::string& P)
{
    const std::string t = P + "/C6-conflict-is-final";
    if (!b.Begin("c6", kLevels) || !b.Spawn(5006) || !b.Spawn(5007)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto rq = b.Req(6, 5006, b.ids[0], b.ids, kExp, kGold, kMon);
    auto r = b.Store().CommitKillParty16(b.f, b.seq, rq);  // reply lost
    Check(Ok(r) && V(r).status == PartyKillStatus::Committed, t + "/committed", Desc(r));
    if (!b.Reopen()) { Check(false, t + "/reopen"); return; }
    // Same RequestId, other content (one member fewer, other entity): Conflict, every time, before and after reopen.
    auto other = b.Req(6, 5007, b.ids[0], {b.ids[0], b.ids[1], b.ids[2], b.ids[3]}, kExp, kGold, kMon);
    const auto mid = b.Take();
    bool allConflict = true;
    std::string d;
    for (int i = 0; i < 3; ++i) {
        auto c = b.Store().CommitKillParty16(b.f, b.seq, i == 1 ? b.Refresh(other) : other);
        d += Desc(c) + "; ";
        allConflict = allConflict && Ok(c) && V(c).status == PartyKillStatus::Conflict && V(c).lines.empty();
        if (i == 1 && !b.Reopen()) allConflict = false;
    }
    Check(allConflict, t + "/same-id-other-content-Conflict-every-time", d);
    std::string why;
    Check(b.Classify(rq, pre, why) == 1, t + "/original-still-exactly-once", why);
    const auto now = b.Take();
    bool same = true;
    for (const auto& kv : mid) same = same && now.at(kv.first).dv == kv.second.dv && now.at(kv.first).gold == kv.second.gold;
    Check(same && b.I("SELECT CAST(alive AS INTEGER) FROM world_entities WHERE entity_id = 5007") == 1, t + "/conflict-wrote-nothing");
    // The original request is still a replay (Conflict did not consume or re-key it).
    ExpectReplay(b, t + "/original-replay", b.Store().CommitKillParty16(b.f, b.seq, rq), rq.awards.size());
}

// Self-test of the classifier: one member's gold moved by 1 after a commit -> -1 (partial/torn detected).
static void CaseClassifierSelfTest(Backend& b, const std::string& P)
{
    const std::string t = P + "/checker-self-test";
    if (!b.Begin("ck", kLevels) || !b.Spawn(5008)) { Check(false, t + "/fixture"); return; }
    const auto pre = b.Take();
    const auto rq = b.Req(8, 5008, b.ids[0], b.ids, kExp, kGold, kMon);
    auto r = b.Store().CommitKillParty16(b.f, b.seq, rq);
    std::string why;
    const int ok = b.Classify(rq, pre, why);
    b.X("UPDATE characters SET gold = gold + 1 WHERE id = " + S(b.ids[2]));
    std::string why2;
    const int bad = b.Classify(rq, pre, why2);
    Check(Ok(r) && ok == 1 && bad == -1, t + "/torn-credit-detected", why2);
}

static void RunAll(Backend& b, const std::string& P)
{
    CaseDieBeforeCommit(b, P);
    CaseDieAtLock(b, P);
    CaseReplyLost(b, P);
    CaseAdvanced(b, P);
    CaseLeaseExpires(b, P);
    CaseConflictFinal(b, P);
    if (!g_mutantRun) CaseClassifierSelfTest(b, P);
}

#ifndef MMO_P17C_PG
// ================================ SQLite ================================
namespace {
std::string g_dir;
int g_n = 0;
const std::string kId = "party17_crash_inst_01";

std::unique_ptr<deploy::FileDeployLock> Lock(const std::string& p, deploy::LockMode m, deploy::LockStatus* out = nullptr)
{
    deploy::LockStatus st;
    std::string e;
    auto l = deploy::FileDeployLock::Acquire(p, m, st, e);
    if (out) *out = st;
    return l;
}

class SqliteBackend final : public Backend {
public:
    bool Setup(const std::string& tag, const std::vector<int64_t>& levels) override
    {
        Close();
        path_ = g_dir + "/" + tag + "_" + std::to_string(++g_n) + ".db";
        {
            auto x = Lock(path_, deploy::LockMode::Exclusive);
            std::unique_ptr<Database> db;
            if (!x || offline::InitFresh(path_, *x, 16, DbIdentity::Exact(kId), "party17_crash_tests", db) != offline::OfflineStatus::Ok) return false;
        }
        const auto r = persist::party17upgrade::RunSqliteParty17Upgrade(path_, path_ + ".v16.bak", "party17_crash_tests");
        if (r.code != persist::party17upgrade::kOk) { std::printf("  upgrade: %s\n", r.detail.c_str()); return false; }
        if (!ReopenImpl()) return false;
        for (size_t i = 0; i < levels.size(); ++i) {
            const std::string nm = tag + "_c" + std::to_string(i);
            if (!X("INSERT INTO accounts(username, password_hash) VALUES ('acc_" + nm + "', 'x')")) return false;
            const int64_t acc = sqlite3_last_insert_rowid(h());
            if (!X("INSERT INTO characters(account_id, name, class_id, level) VALUES (" + S(acc) + ", '" + nm + "', 0, " + S(levels[i]) + ")")) return false;
            const int64_t id = sqlite3_last_insert_rowid(h());
            if (!X("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (" + S(id) + ", 100, 1, 1, " +
                   NowMs() + " + 600000)"))
                return false;
            ids.push_back(id);
        }
        return true;
    }
    IWorldStore* Real() override { return s_.get(); }
    bool ReopenImpl() override
    {
        Close();
        db_ = OpenCappedAcquire(path_, CapPolicy{DbMode::V17, DbIdentity::Exact(kId), false}, lock_, why_, detail_);
        if (!db_) { std::printf("  V17 open: %s %s\n", ToString(why_), detail_.c_str()); return false; }
        std::string e;
        s_ = WorldStore::OpenParty17(*db_, e);
        if (!s_) std::printf("  OpenParty17: %s\n", e.c_str());
        return s_ != nullptr;
    }
    int64_t I(const std::string& sql) override
    {
        sqlite3_stmt* st = nullptr;
        int64_t v = -999;
        if (sqlite3_prepare_v2(h(), sql.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
            v = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
        return v;
    }
    bool X(const std::string& sql) override { return sqlite3_exec(h(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
    std::string NowMs() override { return "CAST(unixepoch('subsec') * 1000 AS INTEGER)"; }
    WResult<KillPartyOutcome> CommitDying(const KillPartyRequest& r, std::string& how) override
    {
        // The commit hook runs at COMMIT after every statement of the transaction succeeded; returning non-zero turns
        // the COMMIT into a rollback -- the same durable state as a process killed before the WAL commit record.
        struct Hook { int calls = 0; std::string awardsSeen; } hk;
        sqlite3_commit_hook(h(), [](void* p) -> int { ++static_cast<Hook*>(p)->calls; return 1; }, &hk);
        // Prove the writes were inside the doomed transaction: count receipts through an update hook.
        int receiptsWritten = 0;
        sqlite3_update_hook(h(), [](void* p, int op, const char*, const char* tbl, sqlite3_int64) {
            if (op == SQLITE_INSERT && std::string(tbl) == "world_kill_awards") ++*static_cast<int*>(p);
        }, &receiptsWritten);
        auto out = s_->CommitKillParty16(f, seq, r);
        sqlite3_commit_hook(h(), nullptr, nullptr);
        sqlite3_update_hook(h(), nullptr, nullptr);
        how = "commit-hook calls=" + std::to_string(hk.calls) + " receipts-written-then-lost=" + std::to_string(receiptsWritten);
        Check(hk.calls >= 1 && receiptsWritten == int(r.awards.size()), "sqlite/C1-death-point-is-after-all-writes", how);
        return out;
    }
    ~SqliteBackend() override { Close(); }
private:
    sqlite3* h() { return db_->Handle(); }
    void Close() { s_.reset(); db_.reset(); lock_.reset(); }
    std::string path_;
    std::unique_ptr<deploy::FileDeployLock> lock_;
    std::unique_ptr<Database> db_;
    std::unique_ptr<WorldStore> s_;
    OpenRefusal why_ = OpenRefusal::None;
    std::string detail_;
};
}  // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/party17_crash_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    {
        deploy::LockStatus st = deploy::LockStatus::Error;
        auto probe = Lock(g_dir + "/probe.db", deploy::LockMode::Exclusive, &st);
        if (!probe && st == deploy::LockStatus::Unsupported) {
            std::printf("NOT TESTED: deployment lock unsupported on this file system (%s)\n", g_dir.c_str());
            probe.reset();
            fs::remove_all(fs::u8path(g_dir), ec);
            return 77;
        }
    }
    {
        SqliteBackend b;
        RunAll(b, "sqlite");
    }
    {
        g_mutantRun = true;
        SqliteBackend b;
        RunAll(b, "sqlite");
        g_mutantRun = false;
        Check(g_mutCaught > 0, "sqlite/mutant-replay-blind-caught", std::to_string(g_mutCaught) + " checks failed, " + std::to_string(g_mutPassed) + " survived");
    }
    std::printf("party17_crash_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("kept fixtures in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}

#else
// ================================ PostgreSQL ================================
using pg::Param;
namespace {
std::string g_base;
std::unique_ptr<pg::Conn> g_admin;
std::vector<std::string> g_schemas;
int g_n = 0;

std::string Kv(const std::string& ci, const std::string& key)
{
    std::size_t p = 0;
    while (p < ci.size()) {
        while (p < ci.size() && ci[p] == ' ') ++p;
        std::size_t e = ci.find(' ', p);
        if (e == std::string::npos) e = ci.size();
        const std::string tok = ci.substr(p, e - p);
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
        p = e;
    }
    return "";
}

class PgBackend final : public Backend {
public:
    bool Setup(const std::string& tag, const std::vector<int64_t>& levels) override
    {
        s_.reset();
        c_.reset();
        ++g_n;
        schema_ = "mmo_test_p17c_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_n) + "_" + tag;
        id_ = "p17c_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_n);
        info_ = g_base + " options='-csearch_path=" + schema_ + "'";
        g_schemas.push_back(schema_);
        std::string e;
        if (!g_admin->Run("CREATE SCHEMA " + schema_)) return false;
        {
            auto c = pg::Conn::Open(info_, e);
            if (!c || !ApplyPgSchemaUpTo(*c, 15, e)) { std::printf("  v15: %s\n", e.c_str()); return false; }
        }
        g_admin->Run("CREATE TABLE " + schema_ + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
        g_admin->Exec("INSERT INTO " + schema_ + ".mmo_db_identity VALUES (1, $1, 'party17_crash_tests')", {Param::T(id_)});
        {
            auto s = Session();
            PgExp16Report rep;
            if (!s || !UpgradePgSchemaExplicit(*s, 16, true, rep, e)) { std::printf("  up16: %s\n", e.c_str()); return false; }
        }
        {
            auto s = Session();
            PgParty17Report rep;
            if (!s || !UpgradePgParty17Explicit(*s, true, rep, e)) { std::printf("  up17: %s\n", e.c_str()); return false; }
        }
        if (!ReopenImpl()) return false;
        for (size_t i = 0; i < levels.size(); ++i) {
            const std::string nm = id_ + "_" + tag + "_c" + std::to_string(i);
            auto a = c_->Exec("INSERT INTO accounts(username, password_hash) VALUES($1, 'x') RETURNING id", {Param::T("acc_" + nm)});
            if (!a.Ok() || a.Rows() != 1) return false;
            auto r = c_->Exec("INSERT INTO characters(account_id, name, class_id, level) VALUES($1, $2, 0, $3) RETURNING id",
                              {Param::I(a.I(0, 0)), Param::T(nm), Param::I(levels[i])});
            if (!r.Ok() || r.Rows() != 1) return false;
            const int64_t id = r.I(0, 0);
            if (!X("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (" + S(id) + ", 100, 1, 1, " +
                   NowMs() + " + 600000)"))
                return false;
            ids.push_back(id);
        }
        return true;
    }
    IWorldStore* Real() override { return s_.get(); }
    bool ReopenImpl() override
    {
        s_.reset();  // abandons the store's connection; an open transaction dies with it (server-side rollback)
        c_.reset();
        std::string e;
        // R-25: the store's backend carries its own application_name (id_ is unique per process and fixture), so
        // RunAndKill can terminate ONLY that backend, never another parallel test's backend in the same database.
        s_ = PgWorldStore::OpenParty17(info_ + " application_name=" + id_, e);
        if (!s_) { std::printf("  OpenParty17: %s\n", e.c_str()); return false; }
        c_ = pg::Conn::Open(info_, e);
        return c_ != nullptr;
    }
    int64_t I(const std::string& q) override
    {
        auto r = c_->Exec(q);
        if (!r.Ok() || r.Rows() != 1 || r.IsNull(0, 0)) return -999;
        try { return std::stoll(r.Text(0, 0)); } catch (...) { return -998; }
    }
    bool X(const std::string& q) override { return c_->Run(q); }
    std::string NowMs() override { return "(extract(epoch from clock_timestamp()) * 1000)::bigint"; }
    bool HasLockKill() override { return true; }

    // Death after every write, at COMMIT: a test-only DEFERRED constraint trigger (private schema; created here and
    // dropped before the reopen) sleeps at COMMIT time exactly once (sequence-gated, non-transactional); the test
    // terminates that backend while it sleeps. The trigger fires only if world_kill_party received its row, so the
    // backend is provably past every statement of the kill.
    WResult<KillPartyOutcome> CommitDying(const KillPartyRequest& r, std::string& how) override
    {
        const std::string sc = schema_;
        bool ok = c_->Run("CREATE SEQUENCE " + sc + ".p17c_once") &&
                  c_->Run("CREATE FUNCTION " + sc + ".p17c_stall() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                          "IF nextval('" + sc + ".p17c_once') = 1 THEN PERFORM pg_sleep(60); END IF; RETURN NULL; END $$") &&
                  c_->Run("CREATE CONSTRAINT TRIGGER p17c_stall AFTER INSERT ON " + sc + ".world_kill_party DEFERRABLE INITIALLY DEFERRED "
                          "FOR EACH ROW EXECUTE FUNCTION " + sc + ".p17c_stall()");
        if (!ok) { how = "trigger setup failed: " + c_->LastError(); return WErr::Io; }
        auto out = RunAndKill(r, "wait_event = 'PgSleep'", how);
        c_->Run("DROP TRIGGER p17c_stall ON " + sc + ".world_kill_party");
        c_->Run("DROP FUNCTION " + sc + ".p17c_stall()");
        c_->Run("DROP SEQUENCE " + sc + ".p17c_once");
        return out;
    }
    // Death while taking the row locks: another session holds FOR UPDATE on the LAST member's characters row; the
    // store's backend blocks on it and is terminated.
    WResult<KillPartyOutcome> CommitDyingAtLock(const KillPartyRequest& r, std::string& how) override
    {
        std::string e;
        auto locker = pg::Conn::Open(info_, e);
        if (!locker || !locker->Run("BEGIN") || !locker->Exec("SELECT 1 FROM characters WHERE id = $1 FOR UPDATE", {Param::I(r.awards.back().characterId)}).Ok()) {
            how = "locker failed";
            return WErr::Io;
        }
        const int lockerPid = locker->BackendPid();
        auto out = RunAndKill(r, "wait_event_type = 'Lock' AND pid <> " + std::to_string(lockerPid), how);
        locker->Run("ROLLBACK");
        return out;
    }
    ~PgBackend() override { s_.reset(); c_.reset(); }
private:
    WResult<KillPartyOutcome> RunAndKill(const KillPartyRequest& r, const std::string& where, std::string& how)
    {
        std::atomic<bool> done{false};
        WResult<KillPartyOutcome> out = WErr::Io;
        PgWorldStore* st = s_.get();
        const Fence fe = f;
        const uint64_t sq = seq;
        std::thread th([&] { out = st->CommitKillParty16(fe, sq, r); done = true; });
        int killed = 0;
        const int64_t adminPid = g_admin->BackendPid(), myPid = c_->BackendPid();
        const std::string q = "SELECT pg_terminate_backend(pid) FROM pg_stat_activity WHERE datname = current_database() AND pid NOT IN (" +
                              std::to_string(adminPid) + "," + std::to_string(myPid) + ") AND application_name = '" + id_ + "' AND " + where;
        const auto t0 = std::chrono::steady_clock::now();
        while (!done && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(90)) {
            auto k = g_admin->Exec(q);
            if (k.Ok()) killed += k.Rows();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        th.join();
        how = "backends terminated=" + std::to_string(killed);
        Check(killed >= 1, "pg/death-injected (" + where.substr(0, 26) + ")", how);
        return out;
    }
    std::unique_ptr<DeploymentSession> Session()
    {
        PgTarget t;
        std::string e;
        const std::string spec = "host=" + Kv(g_base, "host") + " port=" + Kv(g_base, "port") + " dbname=" + Kv(g_base, "dbname") + " schema=" + schema_ +
                                 " identity=" + id_ + (Kv(g_base, "user").empty() ? "" : " user=" + Kv(g_base, "user"));
        if (!ParsePgTarget(spec, t, e)) { std::printf("  target: %s\n", e.c_str()); return nullptr; }
        deploy::LockStatus ls;
        return DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
    }
    std::string schema_, id_, info_;
    std::unique_ptr<PgWorldStore> s_;
    std::unique_ptr<pg::Conn> c_;
};
}  // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Party17 fixture opens
#ifdef _WIN32
    char* env = nullptr;
    size_t envLen = 0;
    if (_dupenv_s(&env, &envLen, "MMO_PG_CONNINFO") == 0 && env) g_base = env;
    std::free(env);
#else
    const char* env = std::getenv("MMO_PG_CONNINFO");
    g_base = env ? env : "";
#endif
    if (g_base.empty()) {
        std::printf("NOT TESTED: pg/C1..C6 crash windows + mutant (MMO_PG_CONNINFO not set)\n");
        return 77;
    }
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { std::printf("FAIL: cannot connect\n"); return 1; }
    {
        PgBackend b;
        RunAll(b, "pg");
    }
    {
        g_mutantRun = true;
        PgBackend b;
        RunAll(b, "pg");
        g_mutantRun = false;
        Check(g_mutCaught > 0, "pg/mutant-replay-blind-caught", std::to_string(g_mutCaught) + " checks failed, " + std::to_string(g_mutPassed) + " survived");
    }
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(g_schemas.size()), "pg/cleanup-own-schemas-dropped");
    std::printf("party17_pg_crash_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
#endif
