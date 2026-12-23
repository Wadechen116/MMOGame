#include "PgExp16Upgrade.h"
#include "PgParty17Upgrade.h"

#include "DeployLock.h"
#include "PgCappedOpen.h"
#include "PgWorldStore.h"

#include <algorithm>
#include <cinttypes>
#include <optional>
#include <cstdio>
#include <limits>
#include <unordered_set>

namespace mmo::store {

namespace EPR = ExperienceProgressionRules;
using pg::Param;

namespace {
constexpr const char* kNow16 = "(extract(epoch from clock_timestamp()) * 1000)::bigint";
constexpr int64_t kI64Max = (std::numeric_limits<int64_t>::max)();

exp16_testing::Fault g_fault = exp16_testing::Fault::None;
int g_faultHits = 0;  // times the armed fault point was actually reached (test evidence)
// True iff fault f is armed; counts the hit so a test can prove the exact fault point was reached.
bool FaultHit(exp16_testing::Fault f)
{
    if (g_fault != f) return false;
    ++g_faultHits;
    return true;
}
std::function<void(std::vector<Exp16Migration::Row>&)> g_rowsHook;
std::function<void(EPR::Curve&, EPR::Curve&)> g_curveHook;
int g_chunk = 2000;
std::function<void()> g_beforeCommit;

// Owns the SERIALIZABLE transaction. ROLLBACK in the destructor unless COMMIT was SENT. Never Reset.
enum class CommitResult { Committed, RolledBack, Unknown };
class SerTx {
public:
    explicit SerTx(pg::Conn& c) : c_(c) { begun_ = c_.Idle() && c_.Run("BEGIN ISOLATION LEVEL SERIALIZABLE"); }
    ~SerTx() { if (begun_ && !commitSent_ && c_.Healthy() && !c_.Idle()) c_.Run("ROLLBACK"); }
    bool begun() const { return begun_; }
    CommitResult Commit()
    {
        commitSent_ = true;
        auto r = c_.Exec("COMMIT");
        if (r.Ok() && r.CmdStatus() == "COMMIT" && c_.Idle()) return CommitResult::Committed;
        // The server answered (e.g. ROLLBACK tag after a deferred failure) on a still-healthy, idle connection:
        // the transaction definitely did not commit. Anything else (no answer, broken connection): unknown.
        if (r.Ok() && r.CmdStatus() == "ROLLBACK" && c_.Healthy() && c_.Idle()) return CommitResult::RolledBack;
        return CommitResult::Unknown;
    }
    // Test seam: ends the transaction with ROLLBACK while claiming COMMIT was sent.
    void RollbackAsIfCommitted() { commitSent_ = true; c_.Run("ROLLBACK"); }
private:
    pg::Conn& c_;
    bool begun_ = false;
    bool commitSent_ = false;
};

// Session-level schema serializer S, taken in autocommit BEFORE any BEGIN (bounded by the connection's
// lock_timeout). Fail-closed rule (same as pg::Tx::ReleaseS): whenever the lock state is UNCERTAIN - an acquire
// whose reply failed (it may have been granted), an unlock that failed / timed out / returned false, a connection
// not idle or broken at release - the connection is POISONED (PQfinish frees every session advisory lock of the
// backend and the Conn is unusable for good). A caller connection is never left usable while holding S.
class SessionS {
public:
    SessionS(pg::Conn& c, bool exclusive) : c_(c), exclusive_(exclusive)
    {
        if (!c_.Healthy() || !c_.Idle()) return;
        auto r = c_.Exec(exclusive ? "SELECT pg_advisory_lock($1::int8)" : "SELECT pg_advisory_lock_shared($1::int8)",
                         {Param::I(pg::kSchemaSerializerKey)});
        if (r.Ok() && c_.Idle() && !FaultHit(exp16_testing::Fault::SessionSAcquireUncertain)) { held_ = true; return; }
        c_.Poison();  // granted or not is unknown
        poisoned_ = true;
    }
    ~SessionS() { Release(); }
    bool held() const { return held_; }
    bool poisoned() const { return poisoned_; }
    // true = S released cleanly (or never held). false = state was uncertain: the connection has been poisoned.
    bool Release()
    {
        if (!held_) return !poisoned_;
        held_ = false;
        bool ok = false;
        if (c_.Healthy() && c_.Idle() && !FaultHit(exp16_testing::Fault::SessionSUnlockFails)) {
            auto r = c_.Exec(exclusive_ ? "SELECT pg_advisory_unlock($1::int8)" : "SELECT pg_advisory_unlock_shared($1::int8)",
                             {Param::I(pg::kSchemaSerializerKey)});
            ok = r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "t" && c_.Idle();
        }
        if (!ok) { c_.Poison(); poisoned_ = true; }
        return ok;
    }
private:
    pg::Conn& c_;
    bool exclusive_;
    bool held_ = false;
    bool poisoned_ = false;
};

std::string Arr(const std::vector<int64_t>& v, std::size_t from, std::size_t to)
{
    std::string s = "{";
    for (std::size_t i = from; i < to; ++i) {
        if (i != from) s += ',';
        s += std::to_string(v[i]);
    }
    return s + "}";
}
}  // namespace

namespace {
// Quiescence gate shared by the explicit PG upgrades (15 -> 16 and 16 -> 17). Read-only, inside the caller's
// SERIALIZABLE transaction AFTER character_leases and transfer_tickets are ACCESS EXCLUSIVE locked, before any write.
// Refuses an active character lease (DB-clock expiry in the future) and a transfer ticket in flight (claimed, state 1,
// not finalized; or issued, state 0, not yet expired by the DB clock). Expired leases / expired issued tickets pass.
// The exclusive deployment lock alone does not prove "no authority outstanding". msg: refusal text, or the Io step.
enum class PgQuiet { Ok, Io, ActiveLeases, TransfersInFlight, ClaimIntegrity };
PgQuiet PgQuiescentInTx(pg::Conn& c, const std::string& S, std::string& msg)
{
    auto ls = c.Exec("SELECT count(*) FROM " + S + ".character_leases WHERE expires_db_ms > " + kNow16);
    if (!ls.Ok() || ls.Rows() != 1) { msg = "lease query"; return PgQuiet::Io; }
    if (ls.I(0, 0) != 0) { msg = std::to_string(ls.I(0, 0)) + " active character lease(s)"; return PgQuiet::ActiveLeases; }
    auto tk = c.Exec("SELECT count(*) FROM " + S + ".transfer_tickets WHERE state = 1 OR (state = 0 AND expires_db_ms > " +
                     std::string(kNow16) + ")");
    if (!tk.Ok() || tk.Rows() != 1) { msg = "transfer ticket query"; return PgQuiet::Io; }
    if (tk.I(0, 0) != 0) {
        msg = std::to_string(tk.I(0, 0)) + " transfer ticket(s) in flight (claimed, or issued and unexpired)";
        return PgQuiet::TransfersInFlight;
    }
    return PgQuiet::Ok;
}

#ifndef MMO_R28_MUTANT
#define MMO_R28_MUTANT 0
#endif
// R-28 option (b) gate (PgExp16Upgrade.h). Without the opt-in: exactly PgQuiescentInTx. Caller holds the SERIALIZABLE
// transaction with character_leases + transfer_tickets ACCESS EXCLUSIVE locked.
PgQuiet PgClaimAwareGateInTx(pg::Conn& c, const std::string& S, const persist::claims::ExpiredClaimOptions& o,
                             std::string& msg, std::vector<std::string>& invalidated, std::string& summary,
                             std::vector<std::string>& claimed, bool& scanned)
{
    invalidated.clear();
    if (!o.invalidateExpiredClaims) return PgQuiescentInTx(c, S, msg);
    namespace cl = persist::claims;
    cl::Input in;
    {
        auto n = c.Exec(std::string("SELECT ") + kNow16);
        if (!n.Ok() || n.Rows() != 1 || n.IsNull(0, 0)) { msg = "claim gate: DB clock"; return PgQuiet::Io; }
        in.nowDbMs = n.I(0, 0);
    }
    {
        auto l = c.Exec("SELECT count(*) FROM " + S + ".character_leases WHERE expires_db_ms > $1", {Param::I(in.nowDbMs)});
        if (!l.Ok() || l.Rows() != 1) { msg = "claim gate: lease count"; return PgQuiet::Io; }
        in.liveLeases = l.I(0, 0);
        auto t = c.Exec("SELECT count(*) FROM " + S + ".transfer_tickets WHERE state = 0 AND expires_db_ms > $1", {Param::I(in.nowDbMs)});
        if (!t.Ok() || t.Rows() != 1) { msg = "claim gate: issued count"; return PgQuiet::Io; }
        in.liveIssued = t.I(0, 0);
    }
    auto r = c.Exec("SELECT encode(t.transfer_id, 'hex'), t.character_id, t.expires_db_ms, t.finalize_by_db_ms, t.claimed_db_ms,"
                    " (t.claim_attempt IS NOT NULL AND octet_length(t.claim_attempt) = 16)::int, t.claim_node, t.claim_boot,"
                    " t.claim_epoch, (l.character_id IS NOT NULL)::int, coalesce(l.owner_node, 0), coalesce(l.owner_boot, 0),"
                    " coalesce(l.epoch, 0), coalesce(l.expires_db_ms, 0)"
                    " FROM " + S + ".transfer_tickets t LEFT JOIN " + S + ".character_leases l ON l.character_id = t.character_id"
                    " WHERE t.state = 1 ORDER BY t.transfer_id");
    if (!r.Ok()) { msg = "claim gate: claimed scan"; return PgQuiet::Io; }
    for (int i = 0; i < r.Rows(); ++i) {
        cl::ClaimedTicket t;
        t.transferIdHex = r.Text(i, 0);
        t.characterId = r.I(i, 1);
        t.expiresDbMs = r.I(i, 2);
        t.finalizeByDbMs = r.I(i, 3);
        t.claimedDbMs = r.I(i, 4);
        t.attemptOk = r.I(i, 5) == 1;
        t.claimNode = r.I(i, 6);
        t.claimBoot = r.I(i, 7);
        t.claimEpoch = r.I(i, 8);
        t.leaseExists = r.I(i, 9) == 1;
        t.leaseNode = r.I(i, 10);
        t.leaseBoot = r.I(i, 11);
        t.leaseEpoch = r.I(i, 12);
        t.leaseExpiresDbMs = r.I(i, 13);
        in.claimed.push_back(std::move(t));
    }
    claimed = cl::ClaimedIds(in);
    scanned = true;
    const cl::Plan plan = cl::Evaluate(in);
    summary = plan.Summary(in);
    msg = summary;
    switch (plan.verdict) {
    case cl::Verdict::Integrity: return PgQuiet::ClaimIntegrity;
    case cl::Verdict::Blocked: return in.liveLeases > 0 ? PgQuiet::ActiveLeases : PgQuiet::TransfersInFlight;
    case cl::Verdict::Clean: break;
    case cl::Verdict::Eligible: {
        std::vector<std::string> done;
        for (std::size_t i : plan.eligible) {
            auto u = c.Exec("UPDATE " + S + ".transfer_tickets SET state = 3, ended_db_ms = $2"
                            " WHERE transfer_id = decode($1, 'hex') AND state = 1",
                            {Param::T(in.claimed[i].transferIdHex), Param::I(in.nowDbMs)});
            if (!u.Ok() || u.Affected() != 1) {
                msg = "claim gate: invalidation of ticket " + in.claimed[i].transferIdHex + " did not change exactly one row";
                return PgQuiet::Io;
            }
            done.push_back(in.claimed[i].transferIdHex);
        }
#if MMO_R28_MUTANT == 9  // mutant 9: the invalidation is committed on its own (atomicity with the migration broken)
        if (!c.Run("COMMIT") || !c.Run("BEGIN ISOLATION LEVEL SERIALIZABLE")) { msg = "mutant 9"; return PgQuiet::Io; }
#endif
        if (FaultHit(exp16_testing::Fault::AfterClaimInvalidation)) { msg = "fault AfterClaimInvalidation"; return PgQuiet::Io; }
        invalidated = std::move(done);
        break;
    }
    }
    std::string m2;
    const PgQuiet q = PgQuiescentInTx(c, S, m2);
    if (q != PgQuiet::Ok) {
        invalidated.clear();
        msg = "claim gate postcondition: " + m2;
        return PgQuiet::Io;
    }
    return PgQuiet::Ok;
}

// R-28 re-probe part: inside the caller's read-only snapshot. 3 = all ids state 3, 1 = all ids state 1, 0 = other.
int TicketsAllInState(pg::Conn& c, const std::string& S, const std::vector<std::string>& ids)
{
    if (ids.empty()) return -1;
    int all3 = 1, all1 = 1;
    for (const auto& id : ids) {
        auto r = c.Exec("SELECT state FROM " + S + ".transfer_tickets WHERE transfer_id = decode($1, 'hex')", {Param::T(id)});
        if (!r.Ok() || r.Rows() != 1 || r.IsNull(0, 0)) return 0;
        const int64_t st = r.I(0, 0);
        if (st != 3) all3 = 0;
        if (st != 1) all1 = 0;
    }
    return all3 ? 3 : all1 ? 1 : 0;
}
}  // namespace


const char* ToString(PgExp16Refusal r)
{
    switch (r) {
    case PgExp16Refusal::None: return "None";
    case PgExp16Refusal::Config: return "Config";
    case PgExp16Refusal::BackupNotConfirmed: return "BackupNotConfirmed";
    case PgExp16Refusal::DeployLockNotHeld: return "DeployLockNotHeld";
    case PgExp16Refusal::IdentityMismatch: return "IdentityMismatch";
    case PgExp16Refusal::WrongVersion: return "WrongVersion";
    case PgExp16Refusal::ActiveLeases: return "ActiveLeases";
    case PgExp16Refusal::CurveNotApproved: return "CurveNotApproved";
    case PgExp16Refusal::DuplicateId: return "DuplicateId";
    case PgExp16Refusal::BadRow: return "BadRow";
    case PgExp16Refusal::DataVersionOverflow: return "DataVersionOverflow";
    case PgExp16Refusal::RowChanged: return "RowChanged";
    case PgExp16Refusal::Io: return "Io";
    case PgExp16Refusal::Binding: return "Binding";
    case PgExp16Refusal::UnknownCommit: return "UnknownCommit";
    case PgExp16Refusal::TransfersInFlight: return "TransfersInFlight";
    case PgExp16Refusal::ClaimIntegrity: return "ClaimIntegrity";
    case PgExp16Refusal::CommittedCleanupFailed: return "CommittedCleanupFailed";
    }
    return "Unknown";
}

namespace exp16_testing {
void SetFault(Fault f) { g_fault = f; g_faultHits = 0; }
int FaultHits() { return g_faultHits; }
void SetRowsHook(std::function<void(std::vector<Exp16Migration::Row>&)> hook) { g_rowsHook = std::move(hook); }
void SetCurveHook(std::function<void(EPR::Curve&, EPR::Curve&)> hook) { g_curveHook = std::move(hook); }
void SetChunkRows(int n) { g_chunk = n > 0 ? n : 2000; }
void SetBeforeCommitHook(std::function<void()> hook) { g_beforeCommit = std::move(hook); }
}  // namespace exp16_testing

const char* ToString(PgExp16Outcome o)
{
    switch (o) {
    case PgExp16Outcome::NotCommitted: return "NotCommitted";
    case PgExp16Outcome::Committed: return "Committed";
    case PgExp16Outcome::Unknown: return "Unknown";
    }
    return "Unknown";
}

namespace {
// The schema binding inside the open transaction: exactly [schema] as current_schemas(false) and search_path.
bool SchemaBoundInTx(pg::Conn& c, const std::string& schema)
{
    auto r = c.Exec("SELECT array_to_string(current_schemas(false), ','), current_setting('search_path')");
    if (!r.Ok() || r.Rows() != 1) return false;
    std::vector<std::string> sp;
    return r.Text(0, 0) == schema && persist::ParseSearchPath(r.Text(0, 1), sp) && sp == std::vector<std::string>{schema};
}

// Read-only decision after a lost COMMIT acknowledgement, on a FRESH re-bound connection. RR1-4 pattern: session
// shared S BEFORE BEGIN (waits for an in-flight upgrade, which holds S exclusive until its transaction ended), then
// a READ ONLY REPEATABLE READ snapshot taken after the wait, then ROLLBACK and a checked unlock. Any failure
// (lock timeout, disconnect, failed unlock, unexpected state) -> Unknown. Committed iff version 16 AND one profile
// row; NotCommitted iff version 15 AND no profile table.
PgExp16Outcome Reprobe(persist::DeploymentSession& session, std::string& detail,
                       const std::vector<std::string>& claimIds = std::vector<std::string>())
{
    const persist::PgTarget& t = session.Target();
    const std::string& S = t.schemas[0];
    std::string e;
    auto c = pg::Conn::Open(persist::BuildConninfo(t), e);
    if (!c) { detail = "re-probe: cannot connect"; return PgExp16Outcome::Unknown; }
    if (!persist::VerifyBinding(*c, t, session.Binding(), e)) { detail = "re-probe: binding " + e; return PgExp16Outcome::Unknown; }
    PgExp16Outcome out = PgExp16Outcome::Unknown;
    {
        SessionS sguard(*c, /*exclusive=*/false);
        if (!sguard.held()) { detail = "re-probe: schema serializer not granted (timeout / connection)"; return PgExp16Outcome::Unknown; }
        if (!c->Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { detail = "re-probe: BEGIN"; return PgExp16Outcome::Unknown; }
        auto v = c->Exec("SELECT version FROM " + S + ".mmo_schema_version");
        auto p = c->Exec("SELECT to_regclass($1) IS NOT NULL", {Param::T(S + ".mmo_exp_profile")});
        if (v.Ok() && v.Rows() == 1 && !v.IsNull(0, 0) && p.Ok() && p.Rows() == 1) {
            const int64_t ver = v.I(0, 0);
            if (ver == 15 && p.Text(0, 0) == "f") out = PgExp16Outcome::NotCommitted;
            else if (ver == 16 && p.Text(0, 0) == "t") {
                auto n = c->Exec("SELECT count(*) FROM " + S + ".mmo_exp_profile");
                if (n.Ok() && n.Rows() == 1 && n.I(0, 0) == 1) out = PgExp16Outcome::Committed;
            }
            // R-28: the ticket outcome must agree with the schema outcome (else Unknown; no guessing).
            if (!claimIds.empty() && out != PgExp16Outcome::Unknown) {
                const int tk = TicketsAllInState(*c, S, claimIds);
                if ((out == PgExp16Outcome::Committed && tk != 3) || (out == PgExp16Outcome::NotCommitted && tk != 1)) {
                    out = PgExp16Outcome::Unknown;
                    detail = "re-probe: schema and invalidated-ticket states disagree";
                }
            }
        }
        auto rb = c->Exec("ROLLBACK");
        if (!rb.Ok() || !c->Idle()) { detail = "re-probe: ROLLBACK failed"; return PgExp16Outcome::Unknown; }
        if (!sguard.Release()) { detail = "re-probe: serializer release failed"; return PgExp16Outcome::Unknown; }
    }
    if (out == PgExp16Outcome::Unknown && detail.empty()) detail = "re-probe could not decide";
    return out;
}
}  // namespace

bool UpgradePgSchemaExplicit(persist::DeploymentSession& session, int toVersion, bool operatorConfirmedBackup,
                             PgExp16Report& rep, std::string& error, const persist::claims::ExpiredClaimOptions& claimOptions)
{
    rep = PgExp16Report{};
    std::string e;
    auto c = pg::Conn::Open(persist::BuildConninfo(session.Target()), e);
    if (!c) {
        rep.why = PgExp16Refusal::Io;
        error = "exp16 upgrade: cannot connect; nothing was changed";
        return false;
    }
    return UpgradePgSchemaExplicitOnConn(*c, session, toVersion, operatorConfirmedBackup, rep, error, claimOptions);
}

bool UpgradePgSchemaExplicitOnConn(pg::Conn& c, persist::DeploymentSession& session, int toVersion,
                                   bool operatorConfirmedBackup, PgExp16Report& rep, std::string& error,
                                   const persist::claims::ExpiredClaimOptions& claimOptions)
{
    rep = PgExp16Report{};
    auto refuse = [&](PgExp16Refusal why, const std::string& msg) {
        rep.invalidatedClaims.clear();  // nothing committed
        rep.why = why;
        rep.outcome = PgExp16Outcome::NotCommitted;
        error = std::string("exp16 upgrade refused (") + ToString(why) + "): " + msg + "; not committed, nothing was changed";
        return false;
    };
    auto io = [&](const std::string& what) {
        rep.invalidatedClaims.clear();  // COMMIT not sent: nothing committed
        rep.why = PgExp16Refusal::Io;
        rep.outcome = PgExp16Outcome::NotCommitted;
        error = "exp16 upgrade failed (" + what + "): " + c.LastError() + "; COMMIT was not sent, not committed";
        return false;
    };
    using F = exp16_testing::Fault;
    auto fault = [&](F f) { return FaultHit(f); };

    const persist::PgTarget& t = session.Target();
    if (toVersion != kPgExp16SchemaVersion) return refuse(PgExp16Refusal::Config, "only to = 16 is supported");
    if (!operatorConfirmedBackup)
        return refuse(PgExp16Refusal::BackupNotConfirmed, "--confirm-pg-backup-taken is required (take a PostgreSQL backup first)");
    if (session.Mode() != deploy::LockMode::Exclusive)
        return refuse(PgExp16Refusal::DeployLockNotHeld, "the deployment session must be EXCLUSIVE");
    if (t.schemas.size() != 1 || !persist::ValidPgSchemaName(t.schemas[0]))
        return refuse(PgExp16Refusal::Binding, "exactly one valid target schema is required");
    const std::string& S = t.schemas[0];
    if (!c.Idle() || c.Fence()) return refuse(PgExp16Refusal::Config, "requires an idle, unfenced connection");
    std::string bwhy;
    if (!session.CheckHealthy(bwhy)) return refuse(PgExp16Refusal::DeployLockNotHeld, "deployment lock session lost");
    if (!persist::VerifyBinding(c, t, session.Binding(), bwhy)) return refuse(PgExp16Refusal::Binding, bwhy);

    // Schema serializer S at SESSION level BEFORE BEGIN (RR1-4 pattern): any wait on another upgrader happens before
    // this transaction exists, so no snapshot predates it. Released after the transaction ends (guard destroyed
    // after SerTx); a dropped connection releases it server-side.
    SessionS sguard(c, /*exclusive=*/true);
    if (!sguard.held()) {
        rep.connectionPoisoned = sguard.poisoned();
        return io(sguard.poisoned() ? "schema serializer (session S) acquire uncertain; connection poisoned" : "schema serializer (session S)");
    }
    SerTx tx(c);
    if (!tx.begun()) return io("BEGIN");
    // LOCK TABLE is the FIRST statement: it takes no snapshot, so the SERIALIZABLE snapshot is taken by the first
    // query AFTER every table lock is granted. Names are schema-qualified. (Concurrency claims beyond this ordering
    // are not yet verified against real PostgreSQL; see the step C report.)
    if (!c.Run("LOCK TABLE " + S + ".mmo_schema_version, " + S + ".characters, " + S + ".character_leases, " + S +
               ".world_kills, " + S + ".transfer_tickets IN ACCESS EXCLUSIVE MODE"))
        return io("table locks");
    if (!SchemaBoundInTx(c, S)) return refuse(PgExp16Refusal::Binding, "schema binding changed (search_path / current_schemas)");
    // Every relation must resolve inside S (no fallback to another schema).
    for (const char* rel : {"mmo_schema_version", "characters", "character_leases", "world_kills", "transfer_tickets"}) {
        auto r = c.Exec("SELECT n.nspname FROM pg_class k JOIN pg_namespace n ON n.oid = k.relnamespace WHERE k.oid = to_regclass($1)",
                        {Param::T(S + "." + rel)});
        if (!r.Ok()) return io("relation probe");
        if (r.Rows() != 1 || r.Text(0, 0) != S) return refuse(PgExp16Refusal::Binding, std::string("relation ") + rel + " not in the target schema");
    }

    // Exclusive deployment lock K granted to the session's own lock backend, in this database.
    auto lk = c.Exec("SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND mode = 'ExclusiveLock' AND granted"
                     " AND pid = $2 AND objsubid = 1 AND database = (SELECT oid FROM pg_database WHERE datname = current_database())"
                     " AND classid::bigint = (($1::bigint >> 32) & 4294967295) AND objid::bigint = ($1::bigint & 4294967295)",
                     {Param::I(session.Key()), Param::I(session.LockBackendPid())});
    if (!lk.Ok() || lk.Rows() != 1) return io("deploy lock query");
    if (lk.I(0, 0) != 1) return refuse(PgExp16Refusal::DeployLockNotHeld, "exclusive deployment lock not granted to the session");

    // Identity of the target.
    auto idt = c.Exec("SELECT to_regclass($1) IS NOT NULL", {Param::T(S + ".mmo_db_identity")});
    if (!idt.Ok() || idt.Rows() != 1) return io("identity probe");
    if (idt.Text(0, 0) == "t") {
        auto r = c.Exec("SELECT db_instance_id FROM " + S + ".mmo_db_identity WHERE k = 1");
        if (!r.Ok()) return io("identity read");
        if (t.identity.legacy || r.Rows() != 1 || r.IsNull(0, 0) || r.Text(0, 0) != t.identity.id)
            return refuse(PgExp16Refusal::IdentityMismatch, "db_instance_id does not match the target");
    } else if (!t.identity.legacy) {
        return refuse(PgExp16Refusal::IdentityMismatch, "database has no identity; the target expects one");
    }

    // 1. Version re-check: exactly one row, exactly 15.
    auto v = c.Exec("SELECT version FROM " + S + ".mmo_schema_version");
    if (!v.Ok()) return io("version read");
    if (v.Rows() != 1 || v.IsNull(0, 0)) return refuse(PgExp16Refusal::WrongVersion, "mmo_schema_version must hold exactly one row");
    rep.fromVersion = int(v.I(0, 0));
    if (rep.fromVersion == kPgExp16SchemaVersion) {
        // Already 16? Only a genuine v16 counts: read-only contract check in THIS transaction (search_path is bound to
        // S above), still under session S and the exclusive deployment lock. Nothing is written either way.
        std::string why;
        const bool genuine = ValidatePgExp16SchemaInTx(c, why);
        if (!c.Healthy()) return io("v16 contract check");
        if (!genuine) return refuse(PgExp16Refusal::WrongVersion, "schema version is 16 but NOT a genuine v16: " + why);
        // End the read-only verification explicitly before releasing the serializer; no DDL/DML was sent.
        if (!c.Run("ROLLBACK") || !c.Idle()) return io("already verification rollback");
        if (!sguard.Release()) { rep.connectionPoisoned = true; return io("already verification serializer release"); }
        if (!session.CheckHealthy(why)) return refuse(PgExp16Refusal::DeployLockNotHeld, "deployment session lost during verification");
        rep.alreadyVerified = true;
        return refuse(PgExp16Refusal::WrongVersion, "schema version is 16 (genuine v16 contract verified)");
    }
    if (rep.fromVersion != kPgProductionSchemaVersion)
        return refuse(PgExp16Refusal::WrongVersion, "schema version is " + std::to_string(rep.fromVersion) + ", exactly 15 is required");

    // No active character lease, no map transfer in flight (shared gate, also used by 16 -> 17).
    {
        std::string msg;
        switch (PgClaimAwareGateInTx(c, S, claimOptions, msg, rep.invalidatedClaims, rep.claimSummary,
                                     rep.claimedTickets, rep.claimsScanned)) {
        case PgQuiet::Ok: break;
        case PgQuiet::Io: return io(msg);
        case PgQuiet::ActiveLeases: return refuse(PgExp16Refusal::ActiveLeases, msg);
        case PgQuiet::TransfersInFlight: return refuse(PgExp16Refusal::TransfersInFlight, msg);
        case PgQuiet::ClaimIntegrity: return refuse(PgExp16Refusal::ClaimIntegrity, msg);
        }
    }

    // Approved curves (validated independently of the planner).
    EPR::Curve oldCurve = Exp16Migration::BuildOldCurve();
    EPR::Curve newCurve = Exp16Migration::BuildNewCurve();
    if (g_curveHook) g_curveHook(oldCurve, newCurve);
    std::string cwhy;
    if (!Exp16CurvesApproved(oldCurve, newCurve, cwhy)) return refuse(PgExp16Refusal::CurveNotApproved, cwhy);

    // 2. DDL (schema-qualified).
    std::string e;
    if (!detail16::RunPgExp16DdlInTx(c, S, e)) return io("v16 DDL");
    if (fault(F::AfterDdl)) return io("fault AfterDdl");

    // 3. Plan.
    auto rs = c.Exec("SELECT id, level, exp, data_version FROM " + S + ".characters ORDER BY id");
    if (!rs.Ok()) return io("character read");
    std::vector<Exp16Migration::Row> rows;
    std::vector<int64_t> versions;
    rows.reserve(std::size_t(rs.Rows()));
    for (int i = 0; i < rs.Rows(); ++i) {
        rows.push_back({rs.I(i, 0), rs.I(i, 1), rs.I(i, 2)});
        versions.push_back(rs.I(i, 3));
    }
    if (g_rowsHook) {
        g_rowsHook(rows);
        versions.resize(rows.size(), 0);
    }
    int64_t dup = 0;
    if (!Exp16UniqueIds(rows, dup)) return refuse(PgExp16Refusal::DuplicateId, "duplicate character id " + std::to_string(dup));
    for (std::size_t i = 0; i < rows.size(); ++i)
        if (versions[i] < 0 || versions[i] == kI64Max)
            return refuse(PgExp16Refusal::DataVersionOverflow, "character " + std::to_string(rows[i].id) + " data_version cannot be bumped");
    const Exp16Migration::PlanAllResult plan = Exp16Migration::PlanAll(rows, oldCurve, newCurve);
    if (!plan) {
        rep.rowErrors = plan.errors;
        const auto& f = plan.errors.front();
        return refuse(PgExp16Refusal::BadRow, std::to_string(plan.errors.size()) + " row(s) refused; first: character " +
                                                  std::to_string(f.id) + " " + Exp16Migration::StatusName(f.status));
    }
    if (plan.plans.size() != rows.size()) return refuse(PgExp16Refusal::BadRow, "plan size mismatch");

    // 4. + 5. Rewrite rows (compare-and-set on id/level/exp/data_version) and write the audit, chunk by chunk.
    std::vector<int64_t> id, lvl, oexp, nexp, odv, ot, nt, rem, full;
    int64_t atFull = 0;
    for (std::size_t i = 0; i < plan.plans.size(); ++i) {
        const auto& p = plan.plans[i];
        if (p.id != rows[i].id || p.oldExp > uint64_t(kI64Max) || p.newExp > uint64_t(kI64Max) || p.oldT > uint64_t(kI64Max) ||
            p.newT > uint64_t(kI64Max) || p.remainder > uint64_t(kI64Max))
            return refuse(PgExp16Refusal::BadRow, "plan value outside BIGINT");
        id.push_back(p.id); lvl.push_back(p.level); oexp.push_back(int64_t(p.oldExp)); nexp.push_back(int64_t(p.newExp));
        odv.push_back(versions[i]); ot.push_back(int64_t(p.oldT)); nt.push_back(int64_t(p.newT));
        rem.push_back(int64_t(p.remainder)); full.push_back(p.atFull ? 1 : 0);
        if (p.atFull) ++atFull;
    }
    for (std::size_t from = 0; from < id.size(); from += std::size_t(g_chunk)) {
        const std::size_t to = std::min(id.size(), from + std::size_t(g_chunk));
        const auto n = int64_t(to - from);
        auto u = c.Exec("UPDATE " + S + ".characters c SET exp = u.nexp, data_version = c.data_version + 1, exp_curve_version = 16"
                        " FROM unnest($1::bigint[], $2::bigint[], $3::bigint[], $4::bigint[], $5::bigint[]) AS u(id, lvl, oexp, nexp, odv)"
                        " WHERE c.id = u.id AND c.level = u.lvl AND c.exp = u.oexp AND c.data_version = u.odv AND c.exp_curve_version = 15",
                        {Param::T(Arr(id, from, to)), Param::T(Arr(lvl, from, to)), Param::T(Arr(oexp, from, to)),
                         Param::T(Arr(nexp, from, to)), Param::T(Arr(odv, from, to))});
        if (!u.Ok()) return io("character update");
        if (u.Affected() != n) return refuse(PgExp16Refusal::RowChanged, "a character row changed during the upgrade");
        auto a = c.Exec("INSERT INTO " + S + ".mmo_exp16_migration(character_id, level, old_exp, new_exp, old_threshold, new_threshold,"
                        " remainder, at_full, old_data_version, new_data_version)"
                        " SELECT id, lvl, oexp, nexp, ot, nt, rem, is_full::smallint, odv, odv + 1 FROM unnest($1::bigint[], $2::bigint[],"
                        " $3::bigint[], $4::bigint[], $5::bigint[], $6::bigint[], $7::bigint[], $8::bigint[], $9::bigint[])"
                        " AS u(id, lvl, oexp, nexp, ot, nt, rem, is_full, odv)",
                        {Param::T(Arr(id, from, to)), Param::T(Arr(lvl, from, to)), Param::T(Arr(oexp, from, to)),
                         Param::T(Arr(nexp, from, to)), Param::T(Arr(ot, from, to)), Param::T(Arr(nt, from, to)),
                         Param::T(Arr(rem, from, to)), Param::T(Arr(full, from, to)), Param::T(Arr(odv, from, to))});
        if (!a.Ok()) return io("audit insert");
        if (a.Affected() != n) return io("audit row count");
        if (from == 0 && fault(F::AfterFirstChunk)) return io("fault AfterFirstChunk");
    }
    auto left = c.Exec("SELECT count(*) FROM " + S + ".characters WHERE exp_curve_version <> 16");
    if (!left.Ok() || left.Rows() != 1) return io("coverage check");
    if (left.I(0, 0) != 0) return refuse(PgExp16Refusal::RowChanged, "characters not covered by the plan");
    const auto nrows = int64_t(id.size());
    if (fault(F::AfterAudit)) return io("fault AfterAudit");

    auto pr = c.Exec("INSERT INTO " + S + ".mmo_exp_profile(id, curve_version, old_curve, old_max_level, old_curve_fnv64, new_curve,"
                     " new_max_level, new_curve_fnv64, from_schema, migrated_rows, backup_evidence, migrated_db_ms)"
                     " VALUES (1, 16, 'legacy-reference-capped-u32', 100, $1, 'cubic-10L3', 1000, $2, 15, $3,"
                     " 'pg-operator-confirmed', " + std::string(kNow16) + ")",
                     {Param::T(Exp16CurveFnv64Hex(oldCurve)), Param::T(Exp16CurveFnv64Hex(newCurve)), Param::I(nrows)});
    if (!pr.Ok() || pr.Affected() != 1) return io("profile insert");
    if (fault(F::AfterProfile)) return io("fault AfterProfile");

    if (!detail16::RunPgExp16FinalizeInTx(c, S, e)) return io("v16 finalize");
    if (fault(F::AfterFinalize)) return io("fault AfterFinalize");

    // 6. Version 16.
    auto up = c.Exec("UPDATE " + S + ".mmo_schema_version SET version = 16 WHERE version = 15");
    if (!up.Ok() || up.Affected() != 1) return io("version update");
    if (fault(F::AfterVersion)) return io("fault AfterVersion");

    if (g_beforeCommit) g_beforeCommit();
    CommitResult cr;
    if (fault(F::CommitLostNoCommit)) { tx.RollbackAsIfCommitted(); cr = CommitResult::Unknown; }
    else {
        cr = tx.Commit();
        if (cr == CommitResult::Committed && (fault(F::CommitAckLost) || fault(F::CommitLostNoProbe))) cr = CommitResult::Unknown;
    }
    // The transaction has ended (or the connection is gone): release S before any re-probe, which needs S shared.
    // A failed release on a broken connection is released server-side at disconnect.
    const bool cleanOk = sguard.Release();  // false: S state uncertain, connection already poisoned
    if (cr == CommitResult::RolledBack) {
        rep.why = PgExp16Refusal::Io;
        rep.outcome = PgExp16Outcome::NotCommitted;
        rep.invalidatedClaims.clear();
        error = "exp16 upgrade failed: the server answered COMMIT with ROLLBACK; not committed, nothing was changed";
        return false;
    }
    if (cr == CommitResult::Unknown) {
        std::string d;
        const PgExp16Outcome o = fault(F::CommitLostNoProbe) ? PgExp16Outcome::Unknown : Reprobe(session, d, rep.invalidatedClaims);
        if (o == PgExp16Outcome::NotCommitted) {
            rep.why = PgExp16Refusal::Io;
            rep.outcome = o;
            rep.invalidatedClaims.clear();
            error = "exp16 upgrade: COMMIT acknowledgement lost; re-probe found version 15 without a profile: not committed";
            return false;
        }
        if (o == PgExp16Outcome::Unknown) {
            rep.why = PgExp16Refusal::UnknownCommit;
            rep.outcome = o;
            error = "exp16 upgrade: COMMIT OUTCOME UNKNOWN (" + d + "). Do NOT assume it was not migrated: check " + S +
                    ".mmo_schema_version (16 = committed) and " + S + ".mmo_exp_profile, or re-run the upgrade (it refuses "
                    "with WrongVersion when v16 committed)";
            return false;
        }
        rep.committedByReprobe = true;
    }
    // COMMIT is known (or re-probed) committed: never reported as NotCommitted. A failed S release is reported
    // separately; the connection was poisoned so it cannot be reused while possibly holding S.
    rep.outcome = PgExp16Outcome::Committed;
    rep.connectionPoisoned = !cleanOk;
    rep.why = cleanOk ? PgExp16Refusal::None : PgExp16Refusal::CommittedCleanupFailed;
    rep.rows = nrows;
    rep.atFull = atFull;
    if (cleanOk) error.clear();
    else error = "exp16 upgrade COMMITTED (schema 16); cleanup failed: schema serializer release uncertain, the "
                 "connection was poisoned (its session locks are freed by the disconnect); do not reuse it";
    return true;
}

// ---------------------------------------------------------------- schema17 (party award) 16 -> 17
namespace {
PgExp16Outcome ReprobeParty17(persist::DeploymentSession& session, std::string& detail, const std::vector<std::string>& claimIds)
{
    const persist::PgTarget& t = session.Target();
    const std::string& S = t.schemas[0];
    std::string e;
    auto c = pg::Conn::Open(persist::BuildConninfo(t), e);
    if (!c) { detail = "re-probe: cannot connect"; return PgExp16Outcome::Unknown; }
    if (!persist::VerifyBinding(*c, t, session.Binding(), e)) { detail = "re-probe: binding " + e; return PgExp16Outcome::Unknown; }
    PgExp16Outcome out = PgExp16Outcome::Unknown;
    {
        SessionS sguard(*c, /*exclusive=*/false);
        if (!sguard.held()) { detail = "re-probe: schema serializer not granted"; return PgExp16Outcome::Unknown; }
        if (!c->Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { detail = "re-probe: BEGIN"; return PgExp16Outcome::Unknown; }
        auto v = c->Exec("SELECT version FROM " + S + ".mmo_schema_version");
        auto p = c->Exec("SELECT to_regclass($1) IS NOT NULL", {Param::T(S + ".mmo_party17")});
        if (v.Ok() && v.Rows() == 1 && !v.IsNull(0, 0) && p.Ok() && p.Rows() == 1) {
            if (v.I(0, 0) == 16 && p.Text(0, 0) == "f") out = PgExp16Outcome::NotCommitted;
            else if (v.I(0, 0) == 17 && p.Text(0, 0) == "t") out = PgExp16Outcome::Committed;
            if (!claimIds.empty() && out != PgExp16Outcome::Unknown) {  // R-28: tickets must agree with the schema
                const int tk = TicketsAllInState(*c, S, claimIds);
                if ((out == PgExp16Outcome::Committed && tk != 3) || (out == PgExp16Outcome::NotCommitted && tk != 1)) {
                    out = PgExp16Outcome::Unknown;
                    detail = "re-probe: schema and invalidated-ticket states disagree";
                }
            }
        }
        auto rb = c->Exec("ROLLBACK");
        if (!rb.Ok() || !c->Idle()) { detail = "re-probe: ROLLBACK failed"; return PgExp16Outcome::Unknown; }
        if (!sguard.Release()) { detail = "re-probe: serializer release failed"; return PgExp16Outcome::Unknown; }
    }
    if (out == PgExp16Outcome::Unknown && detail.empty()) detail = "re-probe could not decide";
    return out;
}
}  // namespace

bool UpgradePgParty17Explicit(persist::DeploymentSession& session, bool operatorConfirmedBackup, PgParty17Report& rep,
                              std::string& error, const persist::claims::ExpiredClaimOptions& claimOptions)
{
    rep = PgParty17Report{};
    auto refuse = [&](const std::string& msg) {
        rep.invalidatedClaims.clear();
        rep.outcome = PgExp16Outcome::NotCommitted;
        error = "party17 upgrade refused: " + msg + "; not committed, nothing was changed";
        return false;
    };
    if (!operatorConfirmedBackup) return refuse("--confirm-pg-backup-taken is required (take a PostgreSQL backup first)");
    if (session.Mode() != deploy::LockMode::Exclusive) return refuse("the deployment session must be EXCLUSIVE");
    const persist::PgTarget& t = session.Target();
    if (t.schemas.size() != 1 || !persist::ValidPgSchemaName(t.schemas[0])) return refuse("exactly one valid target schema is required");
    const std::string& S = t.schemas[0];
    std::string e;
    auto conn = pg::Conn::Open(persist::BuildConninfo(t), e);
    if (!conn) return refuse("cannot connect");
    pg::Conn& c = *conn;
    auto io = [&](const std::string& what) {
        rep.invalidatedClaims.clear();
        rep.outcome = PgExp16Outcome::NotCommitted;
        error = "party17 upgrade failed (" + what + "): " + c.LastError() + "; COMMIT was not sent, not committed";
        return false;
    };
    std::string bwhy;
    if (!session.CheckHealthy(bwhy)) return refuse("deployment lock session lost");
    if (!persist::VerifyBinding(c, t, session.Binding(), bwhy)) return refuse("binding: " + bwhy);
    SessionS sguard(c, /*exclusive=*/true);
    if (!sguard.held()) {
        rep.connectionPoisoned = sguard.poisoned();
        return io("schema serializer (session S)");
    }
    SerTx tx(c);
    if (!tx.begun()) return io("BEGIN");
    // Same table set and order as the 15 -> 16 upgrade: character_leases and transfer_tickets are locked too, so the
    // quiescence gate below reads a frozen authority state.
    if (!c.Run("LOCK TABLE " + S + ".mmo_schema_version, " + S + ".characters, " + S + ".character_leases, " + S +
               ".world_kills, " + S + ".transfer_tickets IN ACCESS EXCLUSIVE MODE"))
        return io("table locks");
    if (!SchemaBoundInTx(c, S)) return refuse("schema binding changed (search_path / current_schemas)");
    for (const char* rel : {"mmo_schema_version", "characters", "character_leases", "world_kills", "transfer_tickets"}) {
        auto r = c.Exec("SELECT n.nspname FROM pg_class k JOIN pg_namespace n ON n.oid = k.relnamespace WHERE k.oid = to_regclass($1)",
                        {Param::T(S + "." + rel)});
        if (!r.Ok()) return io("relation probe");
        if (r.Rows() != 1 || r.Text(0, 0) != S) return refuse(std::string("relation ") + rel + " not in the target schema");
    }
    auto lk = c.Exec("SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND mode = 'ExclusiveLock' AND granted"
                     " AND pid = $2 AND objsubid = 1 AND database = (SELECT oid FROM pg_database WHERE datname = current_database())"
                     " AND classid::bigint = (($1::bigint >> 32) & 4294967295) AND objid::bigint = ($1::bigint & 4294967295)",
                     {Param::I(session.Key()), Param::I(session.LockBackendPid())});
    if (!lk.Ok() || lk.Rows() != 1) return io("deploy lock query");
    if (lk.I(0, 0) != 1) return refuse("exclusive deployment lock not granted to the session");
    {
        auto r = c.Exec("SELECT db_instance_id FROM " + S + ".mmo_db_identity WHERE k = 1");
        if (!r.Ok()) return io("identity read");
        if (t.identity.legacy || r.Rows() != 1 || r.IsNull(0, 0) || r.Text(0, 0) != t.identity.id)
            return refuse("db_instance_id does not match the target");
    }
    auto v = c.Exec("SELECT version FROM " + S + ".mmo_schema_version");
    if (!v.Ok()) return io("version read");
    if (v.Rows() != 1 || v.IsNull(0, 0)) return refuse("mmo_schema_version must hold exactly one row");
    rep.fromVersion = int(v.I(0, 0));
    if (rep.fromVersion == kPgParty17SchemaVersion) {
        std::string why;
        const bool genuine = ValidatePgParty17SchemaInTx(c, why);
        if (!c.Healthy()) return io("v17 contract check");
        if (!genuine) return refuse("schema version is 17 but NOT a genuine v17: " + why);
        if (!c.Run("ROLLBACK") || !c.Idle()) return io("already verification rollback");
        if (!sguard.Release()) { rep.connectionPoisoned = true; return io("already verification serializer release"); }
        rep.alreadyVerified = true;
        return refuse("schema version is 17 (genuine v17 contract verified)");
    }
    if (rep.fromVersion != kPgExp16SchemaVersion) return refuse("schema version is " + std::to_string(rep.fromVersion) + ", exactly 16 is required");
    {
        std::string why;
        if (!ValidatePgExp16SchemaInTx(c, why)) return c.Healthy() ? refuse("not a genuine v16: " + why) : io("v16 contract check");
    }
#if MMO_PARTY17_MUTANT != 2  // mutant 2: the PG 16 -> 17 quiescence gate removed
    {
        std::string msg;
        const PgQuiet q = PgClaimAwareGateInTx(c, S, claimOptions, msg, rep.invalidatedClaims, rep.claimSummary,
                                                  rep.claimedTickets, rep.claimsScanned);
        if (q == PgQuiet::Io) return io(msg);
        if (q == PgQuiet::ClaimIntegrity) { rep.claimIntegrity = true; return refuse(msg); }
        if (q != PgQuiet::Ok) { rep.refusedInFlight = true; return refuse(msg); }
    }
#endif
    if (!detail17::RunPgParty17DdlInTx(c, S, e)) return io("v17 DDL: " + e);
    auto mk = c.Exec("INSERT INTO " + S + ".mmo_party17(k, schema_version, backup_evidence, migrated_by, migrated_db_ms)"
                     " VALUES (1, 17, 'pg-operator-confirmed', 'party17-upgrade', " + std::string(kNow16) + ")");
    if (!mk.Ok() || mk.Affected() != 1) return io("marker insert");
    auto up = c.Exec("UPDATE " + S + ".mmo_schema_version SET version = 17 WHERE version = 16");
    if (!up.Ok() || up.Affected() != 1) return io("version update");
    {
        std::string why;
        if (!ValidatePgParty17SchemaInTx(c, why)) return io("post-DDL v17 validation: " + why);
    }
    CommitResult cr = tx.Commit();
    const bool noProbe = FaultHit(exp16_testing::Fault::CommitLostNoProbe);  // TEST SEAM: ack lost and no re-probe
    if (cr == CommitResult::Committed && noProbe) cr = CommitResult::Unknown;
    const bool cleanOk = sguard.Release();
    if (cr == CommitResult::RolledBack) return io("COMMIT answered ROLLBACK");
    if (cr == CommitResult::Unknown) {
        std::string d;
        const PgExp16Outcome o = noProbe ? PgExp16Outcome::Unknown : ReprobeParty17(session, d, rep.invalidatedClaims);
        if (o != PgExp16Outcome::Committed) {
            if (o == PgExp16Outcome::NotCommitted) rep.invalidatedClaims.clear();
            rep.outcome = o;
            error = o == PgExp16Outcome::NotCommitted ? "party17 upgrade: COMMIT ack lost; re-probe found 16: not committed"
                                                      : "party17 upgrade: COMMIT OUTCOME UNKNOWN (" + d + "); check " + S + ".mmo_schema_version";
            return false;
        }
        rep.committedByReprobe = true;
    }
    rep.outcome = PgExp16Outcome::Committed;
    rep.connectionPoisoned = !cleanOk;
    error = cleanOk ? "" : "party17 upgrade COMMITTED; serializer release uncertain, connection poisoned";
    return true;
}

namespace exp16_testing {
PgExp16Outcome RunReprobe(persist::DeploymentSession& session, std::string& detail) { return Reprobe(session, detail); }
PgExp16Outcome RunReprobeWithTickets(persist::DeploymentSession& session, const std::vector<std::string>& ids, std::string& detail)
{
    return Reprobe(session, detail, ids);
}
}  // namespace exp16_testing

}  // namespace mmo::store
