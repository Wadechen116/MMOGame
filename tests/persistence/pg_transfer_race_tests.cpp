// v12 transfer-ticket DAL race tests on real PostgreSQL (owner: Claude).
// Every racing thread owns its OWN PgGameStore (own connection) and acts as a different node (node / boot ids).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (PGPASSWORD / PGPASSFILE). Unset -> exit 77 (SKIP).
// Each run uses its own schema mmo_tr_<pid>_<ms> and drops only that schema. Output: counts and timings only
// (no secrets, hashes or credentials are ever printed).
#include "game_store_contract.h"  // GS_CHECK, g_pass / g_fail

#include "PgGameStore.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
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
using namespace mmo::persist;
using mmo::store::NodeIdentity;
using mmo::store::PgGameStore;
using pg::Param;

namespace {

std::string g_conninfo;
pg::Conn* g_raw = nullptr;  // invariant checks (own connection, main thread only)
std::atomic<uint64_t> g_seq{1};

int64_t Scalar(const std::string& sql, const std::vector<Param>& p = {})
{
    auto r = g_raw->Exec(sql, p);
    if (!r.Ok() || r.Rows() != 1 || r.IsNull(0, 0)) {
        std::printf("FAIL: invariant query failed\n");
        gs_contract::g_fail++;
        return -999999;
    }
    return r.I(0, 0);
}
int64_t DbNow() { return Scalar("SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint"); }
template <size_t N>
Param Bytes(const std::array<uint8_t, N>& a) { return Param::B(std::string(reinterpret_cast<const char*>(a.data()), N)); }

std::unique_ptr<PgGameStore> OpenStore()
{
    std::string err;
    auto s = PgGameStore::Open(g_conninfo, 1000, err);
    if (!s) { std::printf("FAIL: open store\n"); gs_contract::g_fail++; }
    return s;
}

// Starts all functions on their own threads as simultaneously as possible.
void RunParallel(const std::vector<std::function<void()>>& fs)
{
    std::atomic<int> ready{0};
    const int n = int(fs.size());
    std::vector<std::thread> ts;
    for (const auto& f : fs)
        ts.emplace_back([&ready, n, &f] {
            ready.fetch_add(1);
            while (ready.load() < n) std::this_thread::yield();
            f();
        });
    for (auto& t : ts) t.join();
}

CharacterId NewCharacter(IGameStore& s, const std::string& tag)
{
    auto a = s.CreateAccount("tr_" + tag, "secret77");
    GS_CHECK(a.ok());
    if (!a) return 0;
    auto c = s.CreateCharacter(a.value(), "C" + tag, 1);
    GS_CHECK(c.ok());
    return c ? c.value() : 0;
}

CharacterFence FenceOf(const CharacterLease& l)
{
    CharacterFence f;
    f.characterId = l.characterId;
    f.owner = l.owner;
    f.epoch = l.epoch;
    return f;
}

TransferAttempt AttemptOf(uint64_t k)
{
    TransferAttempt a{};
    for (size_t i = 0; i < 8; i++) a[i] = uint8_t(k >> (8 * i));
    a[15] = 0xA7;
    return a;
}

struct Ticket {
    TransferTicketIssue t;
    CharacterOp op;
    uint64_t releasedEpoch = 0;  // lease epoch after the issuing release (source epoch + 1)
};

// Builds a fresh ticket (unique id / hash / op) for the character's current map (destination = the other map).
Ticket MakeTicket(IGameStore& s, const CharacterFence& f, CharacterRecord& rec)
{
    Ticket k;
    const uint64_t n = g_seq.fetch_add(1);
    auto cur = s.LoadCharacter(f.characterId);
    GS_CHECK(cur.ok());
    if (cur) rec = cur.value();
    for (size_t i = 0; i < 8; i++) {
        k.t.transferId[i] = uint8_t(n >> (8 * i));
        k.t.ticketHash[i] = uint8_t((n * 0x9E3779B97F4A7C15ull) >> (8 * i));
        k.t.ticketHash[8 + i] = uint8_t(n >> (8 * i));
    }
    k.t.transferId[15] = 0x7d;
    k.t.ticketHash[31] = 0xc3;
    k.t.destination = {9, rec.mapId == 2 ? 3u : 2u, 90};
    k.t.x = 5.0f;
    k.t.y = 6.0f;
    k.op.opId = 0x7000000ull + n;
    k.op.fingerprint = n * 31 + 7;
    k.releasedEpoch = f.epoch + 1;
    return k;
}

Error Issue(IGameStore& s, const CharacterFence& f, const Ticket& k, const CharacterRecord& rec)
{
    s.ArmNextOp(k.op);
    return s.IssueTransferTicket(rec, f, k.t).error();
}

// Source login by `src` (normal login) + issue; returns false on failure.
bool LoginAndIssue(IGameStore& s, CharacterId c, const NodeIdentity& src, Ticket& out)
{
    auto l = s.AcquireCharacterLease(c, src, 30000);
    GS_CHECK(l.ok());
    if (!l) return false;
    CharacterRecord rec;
    out = MakeTicket(s, FenceOf(l.value()), rec);
    const Error e = Issue(s, FenceOf(l.value()), out, rec);
    GS_CHECK(e == Error::Ok);
    return e == Error::Ok;
}

TransferClaim ClaimOf(const Ticket& k, uint64_t attempt)
{
    TransferClaim c;
    c.ticketHash = k.t.ticketHash;
    c.clientAttempt = AttemptOf(attempt);
    c.destination = k.t.destination;
    return c;
}

struct LeaseRow { uint64_t node = 0, boot = 0, epoch = 0; int64_t expires = 0; bool exists = false; };
LeaseRow LeaseOf(CharacterId c)
{
    LeaseRow r;
    auto q = g_raw->Exec("SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id=$1",
                         {Param::I(c)});
    GS_CHECK(q.Ok() && q.Rows() <= 1);
    if (q.Ok() && q.Rows() == 1) {
        r.exists = true;
        r.node = uint64_t(q.I(0, 0)); r.boot = uint64_t(q.I(0, 1)); r.epoch = uint64_t(q.I(0, 2)); r.expires = q.I(0, 3);
    }
    return r;
}
int64_t TicketState(const Ticket& k)
{
    return Scalar("SELECT state FROM transfer_tickets WHERE transfer_id=$1", {Bytes(k.t.transferId)});
}
bool Live(const LeaseRow& r) { return r.exists && r.expires > DbNow(); }

// Global invariants over the whole schema (after each scenario).
void CheckGlobal(const char* name)
{
    // No character has more than one open (issued / claimed) ticket.
    const int64_t multiOpen = Scalar("SELECT count(*) FROM (SELECT character_id FROM transfer_tickets WHERE state IN (0,1)"
                                     " GROUP BY character_id HAVING count(*) > 1) x");
    // A claimed ticket whose character has a LIVE lease of another fence while the claim is newer than that lease
    // would be a double owner: every live lease with a claimed ticket must be exactly that claim's fence, unless the
    // lease epoch is higher (a later takeover) -- then the ticket must not be claimed any more (login invalidates).
    const int64_t claimMismatch = Scalar(
        "SELECT count(*) FROM transfer_tickets t JOIN character_leases l ON l.character_id=t.character_id"
        " WHERE t.state=1 AND (l.owner_node<>t.claim_node OR l.owner_boot<>t.claim_boot OR l.epoch<>t.claim_epoch)"
        " AND l.expires_db_ms > (extract(epoch from clock_timestamp()) * 1000)::bigint");
    const int64_t dupIds = Scalar("SELECT count(*) - count(DISTINCT transfer_id) FROM transfer_tickets");
    const int64_t dupHash = Scalar("SELECT count(*) - count(DISTINCT ticket_hash) FROM transfer_tickets");
    const int64_t dupClaimFence = Scalar(
        "SELECT count(*) FROM (SELECT character_id, claim_epoch FROM transfer_tickets WHERE state IN (1,2)"
        " GROUP BY character_id, claim_epoch HAVING count(*) > 1) x");
    const int64_t ringMax = Scalar("SELECT COALESCE(max(n), 0) FROM (SELECT count(*) n FROM character_applied_ops"
                                   " GROUP BY character_id) x");
    GS_CHECK(multiOpen == 0 && claimMismatch == 0 && dupIds == 0 && dupHash == 0 && dupClaimFence == 0);
    GS_CHECK(ringMax <= kAppliedOpsPerCharacter);
    std::printf("  [%s] invariants: multiOpen=%lld claimFenceMismatch=%lld dupTransferId=%lld dupHash=%lld"
                " dupClaimFence=%lld opRingMax=%lld (limit %d)\n",
                name, (long long)multiOpen, (long long)claimMismatch, (long long)dupIds, (long long)dupHash,
                (long long)dupClaimFence, (long long)ringMax, kAppliedOpsPerCharacter);
}

constexpr int kThreads = 8;
NodeIdentity Src() { return NodeIdentity{11, 0x1111}; }

// ---- 1. claim race: 8 nodes claim one ticket ----
void ScenarioClaimRace(IGameStore& s0, std::vector<std::unique_ptr<PgGameStore>>& pool)
{
    const int kRounds = 20;
    const CharacterId c = NewCharacter(s0, "claim");
    if (!c) return;
    int ok = 0, consumed = 0, held = 0, other = 0, roundsGood = 0;
    for (int round = 0; round < kRounds; round++) {
        Ticket k;
        if (!LoginAndIssue(s0, c, Src(), k)) return;
        const LeaseRow rel = LeaseOf(c);
        GS_CHECK(rel.epoch == k.releasedEpoch && rel.expires == 0 && rel.node == 0);
        std::vector<Result<TransferClaimResult>> res(kThreads, Result<TransferClaimResult>{Error::Io});
        std::vector<std::function<void()>> fs;
        for (int i = 0; i < kThreads; i++)
            fs.push_back([&, i] {
                const NodeIdentity me{uint64_t(200 + i), uint64_t(0x2000 + round * 16 + i)};
                res[size_t(i)] = pool[size_t(i)]->ClaimTransferTicket(ClaimOf(k, uint64_t(1000 * round + i + 1)), me, 30000);
            });
        RunParallel(fs);
        int win = -1, nOk = 0;
        for (int i = 0; i < kThreads; i++) {
            const Error e = res[size_t(i)].error();
            if (e == Error::Ok) { nOk++; win = i; ok++; }
            else if (e == Error::TicketConsumed) consumed++;
            else if (e == Error::LeaseHeld) held++;
            else other++;
        }
        GS_CHECK(nOk == 1);
        if (nOk != 1) continue;
        const auto& w = res[size_t(win)].value();
        GS_CHECK(w.lease.epoch == k.releasedEpoch + 1 && !w.alreadyClaimed);
        // DB: one claim owner, one live lease, epoch exactly +1 from the release.
        const int64_t claimed = Scalar("SELECT count(*) FROM transfer_tickets WHERE character_id=$1 AND state=1", {Param::I(c)});
        const int64_t owner = Scalar("SELECT claim_node FROM transfer_tickets WHERE transfer_id=$1", {Bytes(k.t.transferId)});
        const int64_t cepoch = Scalar("SELECT claim_epoch FROM transfer_tickets WHERE transfer_id=$1", {Bytes(k.t.transferId)});
        const LeaseRow l = LeaseOf(c);
        const bool good = claimed == 1 && owner == 200 + win && uint64_t(cepoch) == k.releasedEpoch + 1 &&
                          l.node == uint64_t(200 + win) && l.epoch == k.releasedEpoch + 1 && Live(l);
        GS_CHECK(good);
        if (good) roundsGood++;
        // Release the winner so the next round's source login is a plain takeover.
        GS_CHECK(pool[size_t(win)]->ReleaseCharacterLease(FenceOf(w.lease)).ok());
    }
    GS_CHECK(other == 0);
    std::printf("1 claim race: rounds=%d x %d claimers: Ok=%d TicketConsumed=%d LeaseHeld=%d other=%d; DB-consistent rounds=%d/%d\n",
                kRounds, kThreads, ok, consumed, held, other, roundsGood, kRounds);
    CheckGlobal("1");
}

// ---- 2. claim vs normal login ----
void ScenarioClaimVsLogin(IGameStore& s0, std::vector<std::unique_ptr<PgGameStore>>& pool)
{
    const int kIter = 200;
    const CharacterId c = NewCharacter(s0, "login");
    if (!c) return;
    const NodeIdentity T{301, 0x3010}, L{302, 0x3020};
    int claimWins = 0, loginWins = 0, both = 0, none = 0, badLoser = 0, badDb = 0;
    int loserInvalid = 0, loserHeld = 0;
    for (int i = 0; i < kIter; i++) {
        Ticket k;
        if (!LoginAndIssue(s0, c, Src(), k)) return;
        Result<TransferClaimResult> cr(Error::Io);
        Result<CharacterLease> lr(Error::Io);
        RunParallel({[&] { cr = pool[0]->ClaimTransferTicket(ClaimOf(k, uint64_t(i + 1)), T, 30000); },
                     [&] {
                         // Jitter 0..3.5 ms (the claim makes one extra round trip before its first lock, so without
                         // jitter the login nearly always wins): both orders are exercised.
                         if (i % 8) std::this_thread::sleep_for(std::chrono::microseconds(500 * (i % 8)));
                         lr = pool[1]->AcquireCharacterLease(c, L, 30000);
                     }});
        const LeaseRow l = LeaseOf(c);
        const int64_t st = TicketState(k);
        if (cr.ok() && lr.ok()) { both++; continue; }
        if (!cr.ok() && !lr.ok()) { none++; continue; }
        if (lr.ok()) {
            loginWins++;
            if (cr.error() == Error::TicketInvalid) loserInvalid++;
            else if (cr.error() == Error::LeaseHeld) loserHeld++;
            else badLoser++;
            if (!(st == int64_t(TransferState::Invalidated) && l.node == L.node && l.boot == L.boot &&
                  l.epoch == k.releasedEpoch + 1 && lr.value().epoch == l.epoch && Live(l)))
                badDb++;
            GS_CHECK(pool[1]->ReleaseCharacterLease(FenceOf(lr.value())).ok());
        } else {
            claimWins++;
            if (lr.error() != Error::LeaseHeld) badLoser++;
            const auto& w = cr.value();
            if (!(st == int64_t(TransferState::Claimed) && l.node == T.node && l.boot == T.boot &&
                  l.epoch == k.releasedEpoch + 1 && w.lease.epoch == l.epoch && Live(l)))
                badDb++;
            GS_CHECK(pool[0]->ReleaseCharacterLease(FenceOf(w.lease)).ok());
        }
    }
    GS_CHECK(both == 0 && none == 0 && badLoser == 0 && badDb == 0 && claimWins + loginWins == kIter);
    GS_CHECK(claimWins > 0 && loginWins > 0);  // both orders actually raced
    std::printf("2 claim vs login: iterations=%d claimWins=%d loginWins=%d (claim loser: TicketInvalid=%d LeaseHeld=%d)"
                " doubleLease=%d noWinner=%d badLoserError=%d badDbState=%d\n",
                kIter, claimWins, loginWins, loserInvalid, loserHeld, both, none, badLoser, badDb);
    CheckGlobal("2");
}

// ---- 3. issue retry (lost Io reply) vs claim; and two concurrent issues of the same op vs claim ----
void ScenarioIssueRetry(IGameStore& s0, std::vector<std::unique_ptr<PgGameStore>>& pool)
{
    const int kIter = 50;
    const CharacterId c = NewCharacter(s0, "retry");
    if (!c) return;
    const NodeIdentity T{311, 0x3110};
    int lostIo = 0, retryNotOwner = 0, retryOther = 0, claimOk = 0, claimOther = 0, rowsOk = 0;
    for (int i = 0; i < kIter; i++) {
        auto l = pool[2]->AcquireCharacterLease(c, Src(), 30000);
        GS_CHECK(l.ok());
        if (!l) return;
        const CharacterFence f = FenceOf(l.value());
        CharacterRecord rec;
        const Ticket k = MakeTicket(*pool[2], f, rec);
        pool[2]->DropCommitRepliesForTest(1);
        if (Issue(*pool[2], f, k, rec) == Error::Io) lostIo++;  // committed, reply lost
        Error re = Error::Io;
        Result<TransferClaimResult> cr(Error::Io);
        RunParallel({[&] { re = Issue(*pool[2], f, k, rec); },  // same op, transfer id and hash
                     [&] { cr = pool[3]->ClaimTransferTicket(ClaimOf(k, uint64_t(5000 + i)), T, 30000); }});
        if (re == Error::NotOwner) retryNotOwner++; else retryOther++;
        if (cr.ok()) claimOk++; else claimOther++;
        const int64_t rows = Scalar("SELECT count(*) FROM transfer_tickets WHERE transfer_id=$1", {Bytes(k.t.transferId)});
        const int64_t open = Scalar("SELECT count(*) FROM transfer_tickets WHERE character_id=$1 AND state IN (0,1)", {Param::I(c)});
        const int64_t ops = Scalar("SELECT count(*) FROM character_applied_ops WHERE character_id=$1 AND op_id=$2",
                                   {Param::I(c), Param::I(int64_t(k.op.opId))});
        auto rc = s0.LookupTransferReceipt(k.t.transferId);
        const bool ok = rows == 1 && open == 1 && ops == 1 && rc.ok() && rc.value().found && rc.value().opId == k.op.opId &&
                        rc.value().state == TransferState::Claimed && cr.ok() && cr.value().transferId == k.t.transferId;
        if (ok) rowsOk++;
        if (cr.ok()) GS_CHECK(pool[3]->ReleaseCharacterLease(FenceOf(cr.value().lease)).ok());
    }
    GS_CHECK(lostIo == kIter && retryNotOwner == kIter && claimOk == kIter && rowsOk == kIter);
    std::printf("3a lost-reply retry vs claim: iterations=%d lostIo=%d retryNotOwner=%d retryOther=%d claimOk=%d claimOther=%d"
                " oneRowOneIdOneOp=%d/%d\n",
                kIter, lostIo, retryNotOwner, retryOther, claimOk, claimOther, rowsOk, kIter);

    // 3b: two connections send the SAME issue op concurrently (retry on another connection) while a claimer polls.
    int issueOk = 0, issueNotOwner = 0, issueOther = 0, claimOk2 = 0, claimPolls = 0, rowsOk2 = 0;
    for (int i = 0; i < kIter; i++) {
        auto l = pool[2]->AcquireCharacterLease(c, Src(), 30000);
        GS_CHECK(l.ok());
        if (!l) return;
        const CharacterFence f = FenceOf(l.value());
        CharacterRecord rec;
        const Ticket k = MakeTicket(*pool[2], f, rec);
        Error e1 = Error::Io, e2 = Error::Io;
        Result<TransferClaimResult> cr(Error::Io);
        RunParallel({[&] { e1 = Issue(*pool[2], f, k, rec); },
                     [&] { e2 = Issue(*pool[4], f, k, rec); },
                     [&] {
                         for (int p = 0; p < 5000; p++) {
                             claimPolls++;
                             cr = pool[3]->ClaimTransferTicket(ClaimOf(k, uint64_t(9000 + i)), T, 30000);
                             if (cr.error() != Error::TicketInvalid) break;  // not issued yet -> poll again
                         }
                     }});
        for (Error e : {e1, e2}) {
            if (e == Error::Ok) issueOk++;
            else if (e == Error::NotOwner) issueNotOwner++;
            else issueOther++;
        }
        if (cr.ok()) claimOk2++;
        const int64_t rows = Scalar("SELECT count(*) FROM transfer_tickets WHERE transfer_id=$1", {Bytes(k.t.transferId)});
        const int64_t ops = Scalar("SELECT count(*) FROM character_applied_ops WHERE character_id=$1 AND op_id=$2",
                                   {Param::I(c), Param::I(int64_t(k.op.opId))});
        if (rows == 1 && ops == 1 && TicketState(k) == int64_t(TransferState::Claimed)) rowsOk2++;
        if (cr.ok()) GS_CHECK(pool[3]->ReleaseCharacterLease(FenceOf(cr.value().lease)).ok());
    }
    GS_CHECK(issueOk == kIter && issueNotOwner == kIter && issueOther == 0 && claimOk2 == kIter && rowsOk2 == kIter);
    std::printf("3b concurrent same-op issue x2 vs claim: iterations=%d issueOk=%d issueNotOwner=%d issueOther=%d claimOk=%d"
                " (claim calls incl. polls=%d) oneRowOneOp=%d/%d\n",
                kIter, issueOk, issueNotOwner, issueOther, claimOk2, claimPolls, rowsOk2, kIter);
    CheckGlobal("3");
}

// ---- 4. finalize vs stale takeover (claim backdated past the finalize window) ----
void ScenarioFinalizeVsTakeover(IGameStore& s0, std::vector<std::unique_ptr<PgGameStore>>& pool)
{
    const int kIter = 100;
    const CharacterId c = NewCharacter(s0, "final");
    if (!c) return;
    const NodeIdentity T{321, 0x3210}, L{322, 0x3220};
    int finWins = 0, loginWins = 0, both = 0, none = 0, badLoser = 0, badDb = 0;
    for (int i = 0; i < kIter; i++) {
        Ticket k;
        if (!LoginAndIssue(s0, c, Src(), k)) return;
        const TransferAttempt att = AttemptOf(uint64_t(7000 + i));
        auto cr = pool[0]->ClaimTransferTicket(ClaimOf(k, uint64_t(7000 + i)), T, 30000);
        GS_CHECK(cr.ok());
        if (!cr) return;
        const CharacterFence ft = FenceOf(cr.value().lease);
        GS_CHECK(g_raw->Exec("UPDATE transfer_tickets SET claimed_db_ms = claimed_db_ms - $2 WHERE transfer_id=$1",
                             {Bytes(k.t.transferId), Param::I(kTransferFinalizeWindowMs + 1000)}).Ok());
        Error fe = Error::Io;
        Result<CharacterLease> lr(Error::Io);
        RunParallel({[&] { fe = pool[0]->FinalizeTransferClaim(k.t.transferId, att, ft).error(); },
                     [&] { lr = pool[1]->AcquireCharacterLease(c, L, 30000); }});
        const LeaseRow l = LeaseOf(c);
        const int64_t st = TicketState(k);
        if (fe == Error::Ok && lr.ok()) { both++; continue; }
        if (fe != Error::Ok && !lr.ok()) { none++; continue; }
        if (fe == Error::Ok) {
            finWins++;
            if (lr.error() != Error::LeaseHeld) badLoser++;
            if (!(st == int64_t(TransferState::Finalized) && l.node == T.node && l.epoch == ft.epoch && Live(l))) badDb++;
            GS_CHECK(pool[0]->ReleaseCharacterLease(ft).ok());
        } else {
            loginWins++;
            if (fe != Error::NotOwner && fe != Error::LeaseExpired) badLoser++;
            if (!(st == int64_t(TransferState::Invalidated) && l.node == L.node && l.epoch == ft.epoch + 1 &&
                  lr.value().epoch == l.epoch && Live(l)))
                badDb++;
            GS_CHECK(pool[1]->ReleaseCharacterLease(FenceOf(lr.value())).ok());
        }
    }
    GS_CHECK(both == 0 && none == 0 && badLoser == 0 && badDb == 0);
    std::printf("4 finalize vs stale takeover: iterations=%d finalizeWins(login LeaseHeld)=%d loginWins(finalize fence error)=%d"
                " both=%d none=%d badLoserError=%d badDbState=%d\n",
                kIter, finWins, loginWins, both, none, badLoser, badDb);
    CheckGlobal("4");
}

// ---- 5. purge (with limit) vs claims of live tickets ----
void ScenarioPurgeVsClaim(IGameStore& s0, std::vector<std::unique_ptr<PgGameStore>>& pool)
{
    const int kChars = 40, kClaimers = 4, kPurgers = 2;
    std::vector<CharacterId> chars;
    std::vector<Ticket> live;
    for (int i = 0; i < kChars; i++) {
        const CharacterId c = NewCharacter(s0, "pu" + std::to_string(i));
        if (!c) return;
        Ticket dead, lv;
        if (!LoginAndIssue(s0, c, Src(), dead)) return;
        if (!LoginAndIssue(s0, c, Src(), lv)) return;  // the login invalidates `dead`
        // Make `dead` older than the retention horizon (expiry far in the past).
        GS_CHECK(g_raw->Exec("UPDATE transfer_tickets SET expires_db_ms = expires_db_ms - $2 WHERE transfer_id=$1",
                             {Bytes(dead.t.transferId), Param::I(kTransferTicketRetentionMs + 60000)}).Ok());
        chars.push_back(c);
        live.push_back(lv);
    }
    const int64_t purgeable = Scalar("SELECT count(*) FROM transfer_tickets WHERE expires_db_ms + $1 <="
                                     " (extract(epoch from clock_timestamp()) * 1000)::bigint",
                                     {Param::I(kTransferTicketRetentionMs)});
    std::atomic<int> claimsDone{0}, claimOk{0}, claimOther{0};
    std::atomic<int64_t> purged{0};
    std::atomic<int> purgeCalls{0}, purgeErr{0};
    std::vector<Result<TransferClaimResult>> res(size_t(kChars), Result<TransferClaimResult>{Error::Io});
    std::vector<std::function<void()>> fs;
    for (int t = 0; t < kClaimers; t++)
        fs.push_back([&, t] {
            for (int i = t; i < kChars; i += kClaimers) {
                const NodeIdentity me{uint64_t(400 + t), uint64_t(0x4000 + t)};
                res[size_t(i)] = pool[size_t(t)]->ClaimTransferTicket(ClaimOf(live[size_t(i)], uint64_t(11000 + i)), me, 30000);
                (res[size_t(i)].ok() ? claimOk : claimOther)++;
            }
            claimsDone++;
        });
    for (int p = 0; p < kPurgers; p++)
        fs.push_back([&, p] {
            for (;;) {
                const bool last = claimsDone.load() == kClaimers;
                purgeCalls++;
                auto r = pool[size_t(6 + p)]->PurgeTransferTickets(3);
                if (!r) { purgeErr++; continue; }
                purged += int64_t(r.value());
                if (last && r.value() == 0) break;
            }
        });
    RunParallel(fs);
    int liveLeft = 0, liveClaimed = 0;
    for (const auto& k : live) {
        const int64_t n = Scalar("SELECT count(*) FROM transfer_tickets WHERE transfer_id=$1", {Bytes(k.t.transferId)});
        if (n == 1) liveLeft++;
        if (n == 1 && TicketState(k) == int64_t(TransferState::Claimed)) liveClaimed++;
    }
    const int64_t purgeableLeft = Scalar("SELECT count(*) FROM transfer_tickets WHERE expires_db_ms + $1 <="
                                         " (extract(epoch from clock_timestamp()) * 1000)::bigint",
                                         {Param::I(kTransferTicketRetentionMs)});
    GS_CHECK(purgeable == kChars && purged.load() == purgeable && purgeableLeft == 0 && purgeErr.load() == 0);
    GS_CHECK(claimOk.load() == kChars && liveLeft == kChars && liveClaimed == kChars);
    std::printf("5 purge vs claim: liveTickets=%d purgeableTickets=%lld purged=%lld purgeableLeft=%lld purgeCalls=%d"
                " (limit 3, %d purgers) purgeErr=%d claimOk=%d claimOther=%d liveRowsLeft=%d liveClaimed=%d\n",
                kChars, (long long)purgeable, (long long)purged.load(), (long long)purgeableLeft, purgeCalls.load(), kPurgers,
                purgeErr.load(), claimOk.load(), claimOther.load(), liveLeft, liveClaimed);
    for (int i = 0; i < kChars; i++)
        if (res[size_t(i)].ok()) GS_CHECK(s0.ReleaseCharacterLease(FenceOf(res[size_t(i)].value().lease)).ok());
    CheckGlobal("5");
}

double Pct(std::vector<double>& v, double p)
{
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    size_t i = size_t(p * double(v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}

// ---- 6. many characters: issue -> claim -> finalize, 8 threads, 5 rounds ----
void ScenarioMany(IGameStore& s0, std::vector<std::unique_ptr<PgGameStore>>& pool)
{
    const int kChars = 50, kRounds = 5;
    std::vector<CharacterId> chars;
    std::vector<CharacterFence> fence;
    std::vector<uint64_t> startEpoch;
    for (int i = 0; i < kChars; i++) {
        const CharacterId c = NewCharacter(s0, "m" + std::to_string(i));
        if (!c) return;
        auto l = s0.AcquireCharacterLease(c, Src(), 60000);
        GS_CHECK(l.ok());
        if (!l) return;
        chars.push_back(c);
        fence.push_back(FenceOf(l.value()));
        startEpoch.push_back(l.value().epoch);
    }
    std::vector<std::vector<double>> tIssue(kThreads), tClaim(kThreads), tFinal(kThreads);
    std::atomic<int> errIssue{0}, errClaim{0}, errFinal{0};
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    const auto t0 = Clock::now();
    for (int r = 0; r < kRounds; r++) {
        std::vector<std::function<void()>> fs;
        for (int t = 0; t < kThreads; t++)
            fs.push_back([&, t, r] {
                IGameStore& s = *pool[size_t(t)];
                const NodeIdentity me{uint64_t(500 + t), uint64_t(0x5000 + r * kThreads + t)};
                for (int i = 0; i < kChars; i++) {
                    if ((i + r) % kThreads != t) continue;  // a different thread / node per round
                    CharacterRecord rec;
                    const Ticket k = MakeTicket(s, fence[size_t(i)], rec);
                    auto a = Clock::now();
                    const Error ie = Issue(s, fence[size_t(i)], k, rec);
                    auto b = Clock::now();
                    tIssue[size_t(t)].push_back(ms(a, b));
                    if (ie != Error::Ok) { errIssue++; continue; }
                    const uint64_t att = uint64_t(20000 + r * 1000 + i);
                    auto cr = s.ClaimTransferTicket(ClaimOf(k, att), me, 60000);
                    auto c2 = Clock::now();
                    tClaim[size_t(t)].push_back(ms(b, c2));
                    if (!cr) { errClaim++; continue; }
                    const CharacterFence nf = FenceOf(cr.value().lease);
                    const Error fe = s.FinalizeTransferClaim(k.t.transferId, AttemptOf(att), nf).error();
                    tFinal[size_t(t)].push_back(ms(c2, Clock::now()));
                    if (fe != Error::Ok) { errFinal++; continue; }
                    fence[size_t(i)] = nf;
                }
            });
        RunParallel(fs);
    }
    const double totalMs = ms(t0, Clock::now());
    // DB invariants.
    int leaseOk = 0;
    for (int i = 0; i < kChars; i++) {
        const LeaseRow l = LeaseOf(chars[size_t(i)]);
        const CharacterFence& f = fence[size_t(i)];
        if (l.node == f.owner.node && l.boot == f.owner.boot && l.epoch == f.epoch &&
            l.epoch == startEpoch[size_t(i)] + 2 * kRounds && Live(l))
            leaseOk++;
    }
    std::string ids;
    for (CharacterId c : chars) ids += (ids.empty() ? "" : ",") + std::to_string(c);
    const std::string in = " character_id IN (" + ids + ")";
    const int64_t rows = Scalar("SELECT count(*) FROM transfer_tickets WHERE" + in);
    const int64_t finalized = Scalar("SELECT count(*) FROM transfer_tickets WHERE state=2 AND" + in);
    const int64_t distinctClaims = Scalar("SELECT count(DISTINCT (character_id, claim_epoch)) FROM transfer_tickets WHERE" + in);
    const int64_t distinctAttempts = Scalar("SELECT count(DISTINCT claim_attempt) FROM transfer_tickets WHERE" + in);
    const int64_t ringMax = Scalar("SELECT COALESCE(max(n), 0) FROM (SELECT count(*) n FROM character_applied_ops WHERE" + in +
                                   " GROUP BY character_id) x");
    const int64_t opsTotal = Scalar("SELECT count(*) FROM character_applied_ops WHERE" + in);
    const int expected = kChars * kRounds;
    GS_CHECK(errIssue.load() == 0 && errClaim.load() == 0 && errFinal.load() == 0);
    GS_CHECK(leaseOk == kChars && rows == expected && finalized == expected && distinctClaims == expected &&
             distinctAttempts == expected && ringMax == kRounds && ringMax <= kAppliedOpsPerCharacter);
    std::vector<double> ai, ac, af;
    for (int t = 0; t < kThreads; t++) {
        ai.insert(ai.end(), tIssue[size_t(t)].begin(), tIssue[size_t(t)].end());
        ac.insert(ac.end(), tClaim[size_t(t)].begin(), tClaim[size_t(t)].end());
        af.insert(af.end(), tFinal[size_t(t)].begin(), tFinal[size_t(t)].end());
    }
    std::printf("6 many: chars=%d rounds=%d threads=%d transfers=%d errors issue/claim/finalize=%d/%d/%d\n"
                "  DB: ticketRows=%lld finalized=%lld distinctClaimFences=%lld distinctAttempts=%lld leasesConsistent=%d/%d"
                " opRingMax=%lld (limit %d) opRowsTotal=%lld\n"
                "  time total=%.1f ms; issue n=%zu p50=%.2f p99=%.2f ms; claim n=%zu p50=%.2f p99=%.2f ms;"
                " finalize n=%zu p50=%.2f p99=%.2f ms\n",
                kChars, kRounds, kThreads, expected, errIssue.load(), errClaim.load(), errFinal.load(), (long long)rows,
                (long long)finalized, (long long)distinctClaims, (long long)distinctAttempts, leaseOk, kChars,
                (long long)ringMax, kAppliedOpsPerCharacter, (long long)opsTotal, totalMs, ai.size(), Pct(ai, 0.5),
                Pct(ai, 0.99), ac.size(), Pct(ac, 0.5), Pct(ac, 0.99), af.size(), Pct(af, 0.5), Pct(af, 0.99));
    CheckGlobal("6");
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL transfer race tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_tr_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect to PostgreSQL\n"); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema\n"); return 1; }
    g_conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    {
        auto s0 = OpenStore();  // applies the schema
        auto raw = s0 ? pg::Conn::Open(g_conninfo, err) : nullptr;
        std::vector<std::unique_ptr<PgGameStore>> pool;
        bool okPool = s0 && raw;
        for (int i = 0; okPool && i < kThreads; i++) {
            pool.push_back(OpenStore());
            okPool = pool.back() != nullptr;
        }
        if (!okPool) {
            std::printf("FAIL: open stores / raw connection\n");
            gs_contract::g_fail++;
        } else {
            g_raw = raw.get();
            ScenarioClaimRace(*s0, pool);
            ScenarioClaimVsLogin(*s0, pool);
            ScenarioIssueRetry(*s0, pool);
            ScenarioFinalizeVsTakeover(*s0, pool);
            ScenarioPurgeVsClaim(*s0, pool);
            ScenarioMany(*s0, pool);
            g_raw = nullptr;
        }
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");
    std::printf("pg_transfer_race_tests: %d passed, %d failed\n", gs_contract::g_pass, gs_contract::g_fail);
    return gs_contract::g_fail == 0 ? 0 : 1;
}
