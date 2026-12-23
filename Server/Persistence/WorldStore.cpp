// SQLite backend of WorldStore. Writes use BEGIN IMMEDIATE so concurrent processes on the same file serialize
// their authoritative transactions; every write re-checks the lease inside the transaction.
#include "ExpiryClock.h"
#include "WorldStore.h"
#include "WorldStoreCommon.h"
#include "RegistrationRules.h"
#include "CappedOpen.h"
#include "Exp16KillReceipt.h"
#include "Exp16Migration.h"

#include "sqlite3.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace mmo::store {

const char* ToString(WErr e)
{
    switch (e) {
    case WErr::Ok: return "Ok";
    case WErr::InvalidInput: return "InvalidInput";
    case WErr::NotOwner: return "NotOwner";
    case WErr::StaleEpoch: return "StaleEpoch";
    case WErr::ExpiredLease: return "ExpiredLease";
    case WErr::Conflict: return "Conflict";
    case WErr::NotFound: return "NotFound";
    case WErr::AlreadyTaken: return "AlreadyTaken";
    case WErr::InventoryFull: return "InventoryFull";
    case WErr::LeaseHeld: return "LeaseHeld";
    case WErr::Io: return "Io";
    case WErr::ActorNotOwner: return "ActorNotOwner";
    case WErr::ActorLeaseExpired: return "ActorLeaseExpired";
    case WErr::ActorVersionMismatch: return "ActorVersionMismatch";
    case WErr::NotLootEligible: return "NotLootEligible";
    case WErr::OwnershipLost: return "OwnershipLost";
    }
    return "Unknown";
}

namespace {
using namespace detail;

constexpr const char* kDbNowMs = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";
class Q {
public:
    Q(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Q() { sqlite3_finalize(s_); }
    Q(const Q&) = delete;
    Q& operator=(const Q&) = delete;
    bool ok() const { return s_ != nullptr; }
    Q& B(int i, int64_t v) { sqlite3_bind_int64(s_, i, v); return *this; }
    Q& D(int i, double v) { sqlite3_bind_double(s_, i, v); return *this; }
    double F(int c) const { return sqlite3_column_double(s_, c); }
    Q& Blob(int i, const std::string& v) { sqlite3_bind_blob(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT); return *this; }
    int Step() { return s_ ? sqlite3_step(s_) : SQLITE_ERROR; }
    void Reset() { sqlite3_reset(s_); sqlite3_clear_bindings(s_); }
    int64_t I(int c) const { return sqlite3_column_int64(s_, c); }
    bool Null(int c) const { return sqlite3_column_type(s_, c) == SQLITE_NULL; }
    std::string Bytes(int c) const
    {
        auto* p = static_cast<const char*>(sqlite3_column_blob(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
private:
    sqlite3_stmt* s_ = nullptr;
};

// BEGIN IMMEDIATE ... COMMIT; rolls back unless committed. Refuses to nest (authoritative writes are top level).
class WriteTxn {
public:
    explicit WriteTxn(sqlite3* db) : db_(db)
    {
        active_ = sqlite3_get_autocommit(db) && sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
        if (active_ && !persist::detail::CapGuardCheck(db)) {  // v15 phase 3 cap guard (sticky OwnershipLost)
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            active_ = false;
        }
        lost_ = !active_ && persist::detail::CapOwnershipLost(db);
    }
    ~WriteTxn() { if (active_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    bool begun() const { return active_; }
    WErr failure() const { return lost_ ? WErr::OwnershipLost : WErr::Io; }
    bool Commit()
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) return false;  // dtor rolls back
        active_ = false;
        return true;
    }
private:
    sqlite3* db_;
    bool active_ = false;
    bool lost_ = false;
};

struct RegionRow {
    bool exists = false;
    uint64_t node = 0, boot = 0, epoch = 0, seq = 0;
    int64_t expires = 0, now = 0;
};

bool ReadRegion(sqlite3* db, const RegionKey& r, RegionRow& out)
{
    std::string sql = std::string("SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq, ") + kDbNowMs +
                      " FROM world_regions WHERE world_id=?1 AND map_id=?2 AND region_id=?3";
    Q q(db, sql.c_str());
    if (!q.ok()) return false;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
    int rc = q.Step();
    if (rc == SQLITE_ROW) {
        out.exists = true;
        out.node = U(q.I(0)); out.boot = U(q.I(1)); out.epoch = U(q.I(2));
        out.expires = q.I(3); out.seq = U(q.I(4)); out.now = persist::expiry::ObserveDbClock(q.I(5));
        return true;
    }
    if (rc != SQLITE_DONE) return false;
    Q n(db, (std::string("SELECT ") + kDbNowMs).c_str());
    if (!n.ok() || n.Step() != SQLITE_ROW) return false;
    out = RegionRow{};
    out.now = persist::expiry::ObserveDbClock(n.I(0));
    return true;
}

// Inside a write transaction: the caller is the current, unexpired owner with the expected sequence.
WErr CheckFence(sqlite3* db, const Fence& f, uint64_t expectedSeq, RegionRow& row)
{
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;
    if (row.seq != expectedSeq) return WErr::Conflict;
    return WErr::Ok;
}

bool InsertEvent(sqlite3* db, const RegionKey& r, uint64_t seq, uint64_t epoch, uint32_t type, const std::string& payload)
{
    Q q(db, "INSERT INTO world_events(world_id, map_id, region_id, seq, epoch, type, payload) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!q.ok()) return false;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(seq)).B(5, S(epoch)).B(6, type).Blob(7, payload);
    return q.Step() == SQLITE_DONE;
}

// Final conditional fence, evaluated at the END of the transaction with a fresh DB clock reading: the sequence
// only advances if the caller still owns an unexpired lease and nobody advanced the sequence. A slow transaction
// that outlived its lease fails here (ExpiredLease) and rolls back. (Commit/fsync time after this check is not
// covered; the lease TTL must exceed the worst commit latency, see contract.)
WErr AdvanceSeq(sqlite3* db, const Fence& f, uint64_t expectedSeq, uint64_t seq)
{
    std::string sql = std::string("UPDATE world_regions SET committed_seq=?4 WHERE world_id=?1 AND map_id=?2 AND region_id=?3"
                                  " AND owner_node=?5 AND owner_boot=?6 AND epoch=?7 AND committed_seq=?8 AND lease_expires_ms > ") + kDbNowMs;
    Q q(db, sql.c_str());
    if (!q.ok()) return WErr::Io;
    q.B(1, S(f.region.world)).B(2, S(f.region.map)).B(3, S(f.region.region)).B(4, S(seq)).B(5, S(f.owner.node))
        .B(6, S(f.owner.boot)).B(7, S(f.epoch)).B(8, S(expectedSeq));
    if (q.Step() != SQLITE_DONE) return WErr::Io;
    if (sqlite3_changes(db) != 1) return WErr::ExpiredLease;
    // Trigger work runs after the conditional predicate too. A separate read
    // obtains a fresh clock after that work rather than accepting an expired write.
    RegionRow finalRow;
    return CheckFence(db, f, seq, finalRow);
}

// Step result of a single-row lookup: ROW -> Ok, DONE -> NotFound, anything else -> Io (outcome unknown, retry).
WErr RowOr(int rc) { return rc == SQLITE_ROW ? WErr::Ok : rc == SQLITE_DONE ? WErr::NotFound : WErr::Io; }
// Failed INSERT/UPDATE: constraint -> Conflict, anything else -> Io.
WErr WriteFail(sqlite3* db) { return (sqlite3_extended_errcode(db) & 0xff) == SQLITE_CONSTRAINT ? WErr::Conflict : WErr::Io; }

// Returns Ok and fills (seq, slot) if the request was already committed; NotFound if new; Conflict if the same id
// was used for a different operation/target.
WErr LookupRequest(sqlite3* db, const RequestId& id, int kind, uint64_t target, const std::string& fp, uint64_t& seq, int& slot)
{
    Q q(db, "SELECT kind, target, seq, slot, fingerprint FROM world_requests WHERE request_hi=?1 AND request_lo=?2");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(id.hi)).B(2, S(id.lo));
    int rc = q.Step();
    if (rc == SQLITE_DONE) return WErr::NotFound;
    if (rc != SQLITE_ROW) return WErr::Io;
    if (q.I(0) != kind || U(q.I(1)) != target || q.Bytes(4) != fp) return WErr::Conflict;
    seq = U(q.I(2));
    slot = int(q.I(3));
    return WErr::Ok;
}

bool RecordRequest(sqlite3* db, const RequestId& id, int kind, uint64_t target, const std::string& fp, uint64_t seq, int slot)
{
    Q q(db, "INSERT INTO world_requests(request_hi, request_lo, kind, target, fingerprint, seq, slot) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!q.ok()) return false;
    q.B(1, S(id.hi)).B(2, S(id.lo)).B(3, kind).B(4, S(target)).Blob(5, fp).B(6, S(seq)).B(7, slot);
    return q.Step() == SQLITE_DONE;
}

// True if the global entity id is already used by an entity or a ground item of this world (one id namespace).
WErr IdInUse(sqlite3* db, uint64_t world, uint64_t id, bool& used)
{
    Q q(db, "SELECT 1 FROM world_entities WHERE world_id=?1 AND entity_id=?2 UNION ALL "
            "SELECT 1 FROM world_ground_items WHERE world_id=?1 AND entity_id=?2 LIMIT 1");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(world)).B(2, S(id));
    int rc = q.Step();
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) return WErr::Io;
    used = rc == SQLITE_ROW;
    return WErr::Ok;
}

// Distributed enforcement (RegistrationRules.h): caller boot must be the active registration of an enabled Map node.
// Runs first in the write transaction (lock order registry_nodes -> world_regions; BEGIN IMMEDIATE already
// excludes Register).
WErr CheckRegistration(sqlite3* db, const NodeIdentity& who)
{
    switch (registration::CheckSqlite(db, who)) {
    case registration::Check::Ok: return WErr::Ok;
    case registration::Check::Refused: return WErr::NotOwner;
    case registration::Check::Io: break;
    }
    return WErr::Io;
}

// Actor fence (character lease) with a fresh DB clock. Lock order: the caller already read the characters row in
// this BEGIN IMMEDIATE transaction; the lease row comes after it. Empty fence (fixture mode) -> Ok.
WErr CheckActorIn(sqlite3* db, const ActorFence& a)
{
    if (a.Empty()) return WErr::Ok;
    std::string sql = std::string("SELECT owner_node, owner_boot, epoch, expires_db_ms, ") + kDbNowMs +
                      " FROM character_leases WHERE character_id=?1";
    Q q(db, sql.c_str());
    if (!q.ok()) return WErr::Io;
    q.B(1, a.characterId);
    persist::lease::Row row;
    int64_t now = 0;
    const int rc = q.Step();
    if (rc == SQLITE_ROW) {
        row.exists = true;
        row.node = U(q.I(0)); row.boot = U(q.I(1)); row.epoch = U(q.I(2)); row.expiresDbMs = q.I(3);
        now = q.I(4);
    } else if (rc != SQLITE_DONE) {
        return WErr::Io;
    }
    return CheckActorLease(a, row, now);
}

// Actor fence + data_version precondition (version = current characters.data_version read in this transaction).
WErr CheckActorAndVersion(sqlite3* db, const ActorFence& a, int64_t version)
{
    if (WErr e = CheckActorIn(db, a); e != WErr::Ok) return e;
    if (!a.Empty() && version != a.expectedDataVersion) return WErr::ActorVersionMismatch;
    return WErr::Ok;
}

} // namespace

registration::Check registration::CheckSqlite(sqlite3* db, const NodeIdentity& who)
{
    Q q(db, "SELECT n.active_boot, n.role, n.registration_epoch, p.enabled, p.authorized_role FROM registry_nodes n"
            " JOIN registry_node_policy p ON p.node_id = n.node_id WHERE n.node_id=?1");
    if (!q.ok()) return Check::Io;
    q.B(1, S(who.node));
    const int rc = q.Step();
    if (rc == SQLITE_DONE) return Check::Refused;  // unknown node or no policy row
    if (rc != SQLITE_ROW) return Check::Io;
    Snapshot snap;
    snap.node = snap.policy = true;
    snap.activeBoot = U(q.I(0));
    snap.role = q.I(1);
    snap.registrationEpoch = q.I(2);
    snap.enabled = q.I(3) != 0;
    snap.authorizedRole = q.I(4);
    return Allowed(snap, who) ? Check::Ok : Check::Refused;
}

WResult<Lease> WorldStore::Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs)
{
    if (who.node == 0 || who.boot == 0 || ttlMs == 0 || ttlMs > detail::kMaxTtlMs) return WErr::InvalidInput;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    if (requireRegistration_)
        if (WErr e = CheckRegistration(db, who); e != WErr::Ok) return e;
    RegionRow row;
    if (!ReadRegion(db, r, row)) return WErr::Io;
    int64_t expires = 0;  // fail closed before any lease write: valid clock, no overflow, never saturated
    if (!persist::expiry::CheckedExpiry(row.now, ttlMs, detail::kMaxTtlMs, expires)) return WErr::Io;
    const bool mine = row.exists && row.node == who.node && row.boot == who.boot;
    const bool valid = row.exists && row.expires > row.now;
    if (valid && !mine) return WErr::LeaseHeld;
    Lease l;
    l.region = r;
    l.owner = who;
    l.dbNowMs = row.now;
    l.committedSeq = row.seq;
    if (valid && mine) {  // idempotent re-acquire: same epoch, lease unchanged
        l.epoch = row.epoch;
        l.expiresAtMs = row.expires;
        return t.Commit() ? WResult<Lease>(l) : WResult<Lease>(WErr::Io);
    }
    l.epoch = row.epoch + 1;  // new owner (or same node after expiry/restart): always a new epoch
    l.expiresAtMs = expires;
    Q q(db, "INSERT INTO world_regions(world_id, map_id, region_id, owner_node, owner_boot, epoch, lease_expires_ms, committed_seq)"
            " VALUES(?1,?2,?3,?4,?5,?6,?7,0) ON CONFLICT(world_id, map_id, region_id) DO UPDATE SET"
            " owner_node=excluded.owner_node, owner_boot=excluded.owner_boot, epoch=excluded.epoch,"
            " lease_expires_ms=excluded.lease_expires_ms");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(who.node)).B(5, S(who.boot)).B(6, S(l.epoch)).B(7, l.expiresAtMs);
    if (q.Step() != SQLITE_DONE) return WErr::Io;
    if (!t.Commit()) return WErr::Io;
    return l;
}

WResult<Lease> WorldStore::Renew(const Fence& f, uint32_t ttlMs)
{
    if (ttlMs == 0 || ttlMs > detail::kMaxTtlMs) return WErr::InvalidInput;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    if (requireRegistration_)
        if (WErr e = CheckRegistration(db, f.owner); e != WErr::Ok) return e;
    RegionRow row;
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    int64_t expires = 0;  // fail closed before any lease write: valid clock, no overflow, never saturated
    if (!persist::expiry::CheckedExpiry(row.now, ttlMs, detail::kMaxTtlMs, expires)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;  // never revive an expired lease
    Q q(db, "UPDATE world_regions SET lease_expires_ms=?4 WHERE world_id=?1 AND map_id=?2 AND region_id=?3");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(f.region.world)).B(2, S(f.region.map)).B(3, S(f.region.region)).B(4, expires);
    if (q.Step() != SQLITE_DONE || !t.Commit()) return WErr::Io;
    Lease l;
    l.region = f.region;
    l.owner = f.owner;
    l.epoch = f.epoch;
    l.dbNowMs = row.now;
    l.expiresAtMs = expires;
    l.committedSeq = row.seq;
    return l;
}

WResult<persist::Unit> WorldStore::Release(const Fence& f)
{
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    RegionRow row;
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    Q q(db, "UPDATE world_regions SET lease_expires_ms=0 WHERE world_id=?1 AND map_id=?2 AND region_id=?3");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(f.region.world)).B(2, S(f.region.map)).B(3, S(f.region.region));
    if (q.Step() != SQLITE_DONE || !t.Commit()) return WErr::Io;
    return persist::Unit{};
}

WResult<uint64_t> WorldStore::Append(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                     std::vector<Event> events, const std::vector<EntityState>& upserts)
{
    std::string fpb;
    if (WErr e = detail::AppendFp(f, expectedSeq, events, upserts, fpb); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    uint64_t prevSeq = 0;
    int unused = 0;
    WErr r = LookupRequest(db, request, kReqAppend, f.region.region, fpb, prevSeq, unused);
    if (r == WErr::Ok) return prevSeq;
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;
    for (const auto& u : upserts) {
        Q cur(db, "SELECT generation, version, map_id, region_id, kind, alive FROM world_entities WHERE world_id=?1 AND entity_id=?2");
        if (!cur.ok()) return WErr::Io;
        cur.B(1, S(f.region.world)).B(2, S(u.entityId));
        int rc = cur.Step();
        if (rc == SQLITE_ROW) {
            const uint64_t g = U(cur.I(0)), v = U(cur.I(1));
            if (u.generation < g || (u.generation == g && u.version <= v)) return WErr::Conflict;  // no regression
            // Only the owner of the region currently holding the entity may write it (handoff moves it explicitly).
            if (U(cur.I(2)) != f.region.map || U(cur.I(3)) != f.region.region) return WErr::NotOwner;
            if (uint32_t(cur.I(4)) != u.kind) return WErr::Conflict;                       // kind is immutable
            if (u.generation == g && cur.I(5) == 0 && u.alive) return WErr::Conflict;     // revival needs generation + 1
        } else if (rc == SQLITE_DONE) {
            bool used = false;
            if (WErr e = IdInUse(db, f.region.world, u.entityId, used); e != WErr::Ok) return e;
            if (used) return WErr::Conflict;  // id belongs to a ground item
        } else {
            return WErr::Io;
        }
        Q q(db, "INSERT INTO world_entities(world_id, entity_id, map_id, region_id, kind, generation, version, alive, state)"
                " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9) ON CONFLICT(world_id, entity_id) DO UPDATE SET kind=excluded.kind,"
                " generation=excluded.generation, version=excluded.version, alive=excluded.alive, state=excluded.state");
        if (!q.ok()) return WErr::Io;
        q.B(1, S(f.region.world)).B(2, S(u.entityId)).B(3, S(f.region.map)).B(4, S(f.region.region)).B(5, u.kind)
            .B(6, S(u.generation)).B(7, S(u.version)).B(8, u.alive ? 1 : 0).Blob(9, u.state);
        if (q.Step() != SQLITE_DONE) return WErr::Io;
    }
    uint64_t seq = expectedSeq;
    for (auto& e : events) {
        e.seq = ++seq;
        e.epoch = f.epoch;
        if (!InsertEvent(db, f.region, e.seq, e.epoch, e.type, e.payload)) return WErr::Io;
    }
    if (!RecordRequest(db, request, kReqAppend, f.region.region, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return seq;
}

// ---------------- schema16: profile + V16 kill ----------------

WorldStore::WorldStore(persist::Database& db, ExperienceProfile p)
    : db_(db), profile_(p),
      curve16_(p == ExperienceProfile::Exp16 ? std::optional<ExperienceProgressionRules::Curve>(Exp16Migration::BuildNewCurve())
                                             : std::nullopt)
{
}

// Schema16 E3: the Exp16 open validation, shared by WorldStore::Open(Exp16) and SqliteGameStore::OpenProfile(Exp16)
// (moved verbatim from WorldStore::Open; one definition, no duplicated schema text).
bool ValidateExp16Handle(persist::Database& db, std::string& error)
{
    error.clear();
    sqlite3* h = db.Handle();
    if (!h || !sqlite3_get_autocommit(h)) { error = "Exp16 validation needs an idle handle"; return false; }
    persist::DbMode mode = persist::DbMode::V1;
    if (!persist::detail::CapModeOf(h, mode) || mode != persist::DbMode::V16) {
        error = "Exp16 profile refused: the handle is not from OpenCapped(DbMode::V16)";
        return false;
    }
    const auto curve = Exp16Migration::BuildNewCurve();
    if (!curve || curve.MaxLevel() != Exp16KillReceipt::kMaxLevel) { error = "Exp16 profile refused: curve 16 invalid"; return false; }
    std::string canon;
    if (!persist::detail::Exp16CanonicalContractDump(canon)) { error = "Exp16 profile refused: canonical schema unavailable"; return false; }
    // Read-only validation in one read transaction (DEFERRED BEGIN; the cap guard runs on it as for every top txn).
    if (sqlite3_exec(h, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) { error = "Exp16 validation: BEGIN failed"; return false; }
    struct End {
        sqlite3* h;
        bool active = true;
        ~End() { if (active) sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr); }
    } end{h};
    if (!persist::detail::CapGuardCheck(h)) { error = "Exp16 profile refused: cap guard"; return false; }
    int version = -1;
    {
        Q v(h, "PRAGMA user_version");
        if (v.Step() != SQLITE_ROW) { error = "Exp16 validation: read failed"; return false; }
        version = int(v.I(0));
    }
    if (version != persist::kExp64SchemaVersion) { error = "Exp16 profile refused: schema " + std::to_string(version); return false; }
    bool profileOk = false;
    if (!persist::detail::Exp16ProfileRowOk(h, profileOk)) { error = "Exp16 validation: profile read failed"; return false; }
    if (!profileOk) { error = "Exp16 profile refused: mmo_exp_profile missing or not the approved row"; return false; }
    std::string dump;
    if (!persist::detail::Exp16ContractDump(h, dump)) { error = "Exp16 validation: schema read failed"; return false; }
    if (dump != canon) { error = "Exp16 profile refused: v16 contract tables/triggers/CHECKs differ from the canonical schema"; return false; }
    {
        const auto domain = persist::detail::ValidateExp16CharacterDomain(h);
        if (domain == persist::detail::Exp16CharacterDomainStatus::Io) {
            error = "Exp16 validation: characters read failed"; return false;
        }
        if (domain != persist::detail::Exp16CharacterDomainStatus::Ok) {
            error = "Exp16 profile refused: characters outside curve 16"; return false;
        }
    }
    if (sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK || !sqlite3_get_autocommit(h)) {
        error = "Exp16 validation: ROLLBACK failed";
        return false;
    }
    end.active = false;
    return true;
}

std::unique_ptr<WorldStore> WorldStore::Open(persist::Database& db, ExperienceProfile profile, std::string& error)
{
    error.clear();
    sqlite3* h = db.Handle();
    if (!h || !sqlite3_get_autocommit(h)) { error = "WorldStore::Open needs an idle handle"; return nullptr; }
    if (profile == ExperienceProfile::Legacy) {
        // R-07 L2 (S7): a Legacy store is adopted only on a live capped handle (OpenCappedAcquire(Legacy15 / V1)).
        if (!db.IsCapped() || db.OwnershipLost()) { error = "WorldStore::Open(Legacy): handle is not capped"; return nullptr; }
        const int v = db.SchemaVersion();
        if (v < 0 || v > persist::kProductionSchemaVersion) { error = "Legacy profile refused on schema " + std::to_string(v); return nullptr; }
        return std::unique_ptr<WorldStore>(new WorldStore(db, ExperienceProfile::Legacy));
    }
    if (profile != ExperienceProfile::Exp16) { error = "unknown profile"; return nullptr; }
    if (!ValidateExp16Handle(db, error)) return nullptr;
    return std::unique_ptr<WorldStore>(new WorldStore(db, ExperienceProfile::Exp16));
}

std::unique_ptr<WorldStore> WorldStore::OpenCapped(persist::Database& db, ExperienceProfile profile, std::string& error)
{
    error.clear();
    if (!db.IsCapped() || db.OwnershipLost()) { error = "WorldStore::OpenCapped: handle is not capped"; return nullptr; }
    return Open(db, profile, error);
}

WResult<KillOutcome> WorldStore::CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k)
{
    if (profile_ == ExperienceProfile::Exp16) return CommitKill16(f, expectedSeq, k);  // Legacy path below unchanged
    std::string fpb;
    if (WErr e = detail::KillFp(f, k, fpb); e != WErr::Ok) return e;
    if (WErr e = ValidateActor(k.actor, k.killerCharacterId, allowUnfencedActors_); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    // Replay first: a committed request answers with its original outcome even after the lease moved on.
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(db, k.request, kReqKill, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Ok) return KillOutcome{true, prevSeq, 0};
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;
    // Loot windows (v13): created = the DB clock read by this transaction's fence (or the fixture clock). Checked
    // here, before any write of the kill: valid clock, no overflow of created + window.
    const bool owned = !k.lootEligible.empty();
    const int64_t created = owned ? LootNow(row.now) : 0;
    if (owned && !detail::LootWindowsFit(created, k.lootPublicMs)) return WErr::Io;

    Q ent(db, "SELECT generation, alive, version, map_id, region_id, kind FROM world_entities WHERE world_id=?1 AND entity_id=?2");
    if (!ent.ok()) return WErr::Io;
    ent.B(1, S(f.region.world)).B(2, S(k.entityId));
    if (WErr e = RowOr(ent.Step()); e != WErr::Ok) return e;
    if (ent.I(5) != 2) return WErr::InvalidInput;  // only monsters can be killed for rewards
    if (U(ent.I(3)) != f.region.map || U(ent.I(4)) != f.region.region) return WErr::NotOwner;
    if (U(ent.I(0)) != k.generation || ent.I(1) == 0) return WErr::Conflict;  // old life or already dead
    const uint64_t version = U(ent.I(2)) + 1;

    // Killer: characters row, then its lease (actor fence) before any write.
    Q cur(db, "SELECT exp, gold, data_version FROM characters WHERE id=?1");
    if (!cur.ok()) return WErr::Io;
    cur.B(1, k.killerCharacterId);
    if (WErr e = RowOr(cur.Step()); e != WErr::Ok) return e;
    const int64_t curExp = cur.I(0), curGold = cur.I(1), dataVersion = cur.I(2);
    if (WErr e = CheckActorAndVersion(db, k.actor, dataVersion); e != WErr::Ok) return e;
    // v15 cap (uint32 game fields), bound-before-add (CheckedCappedRewardSum); out-of-profile rows refuse.
    int64_t exp = 0, gold = 0;
    if (!CheckedCappedRewardSum(curExp, k.expReward, exp) || !CheckedCappedRewardSum(curGold, k.goldReward, gold))
        return WErr::Io;

    const uint64_t seq = expectedSeq + 1;
    Q kill(db, "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
               " VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!kill.ok()) return WErr::Io;
    kill.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, k.killerCharacterId)
        .B(5, S(k.request.hi)).B(6, S(k.request.lo)).B(7, S(seq));
    if (kill.Step() != SQLITE_DONE) return WriteFail(db);  // constraint: this life was already killed by another request

    Q dead(db, "UPDATE world_entities SET alive=0, version=?3, state=?4 WHERE world_id=?1 AND entity_id=?2");
    if (!dead.ok()) return WErr::Io;
    dead.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(version)).Blob(4, k.finalState);
    if (dead.Step() != SQLITE_DONE) return WErr::Io;

    {
        Q reward(db, "UPDATE characters SET exp=?2, gold=?3, data_version = data_version + 1 WHERE id=?1");
        if (!reward.ok()) return WErr::Io;
        reward.B(1, k.killerCharacterId).B(2, exp).B(3, gold);
        if (reward.Step() != SQLITE_DONE) return WErr::Io;
    }

    // Loot windows: the absolute deadlines (created, checked above) are stored once and never recomputed.
    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(db, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        Q q(db, "INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y,"
                " loot_owner, loot_created_db_ms, loot_owner_until_db_ms, loot_public_at_db_ms)"
                " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)");
        if (!q.ok()) return WErr::Io;
        q.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, S(f.region.map)).B(5, S(f.region.region))
            .B(6, d.itemId).B(7, d.count).D(8, d.x).D(9, d.y).B(10, owned ? k.killerCharacterId : 0).B(11, created)
            .B(12, owned ? created + k.lootOwnerMs : 0).B(13, owned ? created + k.lootPublicMs : 0);
        if (q.Step() != SQLITE_DONE) return WriteFail(db);
        for (const int64_t c : k.lootEligible) {
            Q el(db, "INSERT INTO world_ground_item_loot(world_id, entity_id, generation, character_id) VALUES(?1,?2,?3,?4)");
            if (!el.ok()) return WErr::Io;
            el.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, c);
            if (el.Step() != SQLITE_DONE) return WriteFail(db);
        }
    }
    if (!InsertEvent(db, f.region, seq, f.epoch, kEventKill, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(db, k.request, kReqKill, k.entityId, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (WErr e = CheckActorIn(db, k.actor); e != WErr::Ok) return e;  // final actor check right before COMMIT
    if (!t.Commit()) return WErr::Io;
    return KillOutcome{false, seq, dataVersion + 1};
}

// Schema16 V16 kill (Exp16 profile only; mirrors PgWorldStore::CommitKill16, Codex 041). Same transaction, replay-first
// lookup, fence, locks (BEGIN IMMEDIATE), drops, event and request record as the Legacy CommitKill above; differences:
//   - the killer row is read with its level; Exp16KillReceipt::Compute yields the after-values BEFORE any write; a
//     request-side refusal (negative award / gold reward) is InvalidInput, a stored-state refusal is Conflict;
//   - world_kills gets legacy_v15 = 0 and the six after-values; characters gets level / exp / gold and data_version + 1
//     guarded by WHERE data_version = <read>; the row re-read in the same transaction must equal the receipt (else Io,
//     rollback; an AFTER trigger or any other writer that changes it is caught);
//   - replay: the idempotent result with mustReload = true; after-values only for a v16 receipt that satisfies the
//     CHECK predicate; a legacy_v15 = 1 receipt or a missing row gives after = nullopt.
WResult<KillOutcome> WorldStore::CommitKill16(const Fence& f, uint64_t expectedSeq, const KillRequest& k)
{
    namespace KR = Exp16KillReceipt;
    std::string fpb;
    // Wide EXP domain (Codex 046): 0..INT64_MAX; gold stays 0..UINT32_MAX (KillFp default). Legacy CommitKill unchanged.
    if (WErr e = detail::KillFp(f, k, fpb, KR::kI64Max); e != WErr::Ok) return e;
    if (WErr e = ValidateActor(k.actor, k.killerCharacterId, allowUnfencedActors_); e != WErr::Ok) return e;
    if (!curve16_) return WErr::Io;  // unreachable: an Exp16 store always holds curve 16
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(db, k.request, kReqKill, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Ok) {
        KillOutcome out{true, prevSeq, 0};
        out.mustReload = true;
        Q rc(db, "SELECT legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after"
                 " FROM world_kills WHERE world_id=?1 AND entity_id=?2 AND request_hi=?3 AND request_lo=?4");
        if (!rc.ok()) return WErr::Io;
        rc.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.request.hi)).B(4, S(k.request.lo));
        const int st = rc.Step();
        if (st != SQLITE_ROW && st != SQLITE_DONE) return WErr::Io;
        if (st == SQLITE_ROW && !rc.Null(0) && rc.I(0) == 0) {
            KR::StoredRow sr;
            sr.legacyV15 = 0;
            std::optional<int64_t>* cols[] = {&sr.levelAfter, &sr.expAfter, &sr.expApplied, &sr.expCapped, &sr.goldAfter, &sr.dataVersionAfter};
            for (int i = 0; i < 6; ++i)
                if (!rc.Null(i + 1)) *cols[i] = rc.I(i + 1);
            if (KR::SatisfiesCheck(sr))
                out.after = KillAfter{*sr.levelAfter, *sr.expAfter, *sr.expApplied, *sr.expCapped, *sr.goldAfter, *sr.dataVersionAfter};
        }
        return out;  // mustReload takes precedence: the caller applies nothing and reloads (read-only txn rolled back)
    }
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;
    const bool owned = !k.lootEligible.empty();
    const int64_t created = owned ? LootNow(row.now) : 0;
    if (owned && !detail::LootWindowsFit(created, k.lootPublicMs)) return WErr::Io;

    Q ent(db, "SELECT generation, alive, version, map_id, region_id, kind FROM world_entities WHERE world_id=?1 AND entity_id=?2");
    if (!ent.ok()) return WErr::Io;
    ent.B(1, S(f.region.world)).B(2, S(k.entityId));
    if (WErr e = RowOr(ent.Step()); e != WErr::Ok) return e;
    if (ent.I(5) != 2) return WErr::InvalidInput;
    if (U(ent.I(3)) != f.region.map || U(ent.I(4)) != f.region.region) return WErr::NotOwner;
    if (U(ent.I(0)) != k.generation || ent.I(1) == 0) return WErr::Conflict;
    const uint64_t version = U(ent.I(2)) + 1;

    Q cur(db, "SELECT level, exp, gold, data_version, typeof(level) = 'integer' AND typeof(exp) = 'integer'"
              " AND typeof(gold) = 'integer' AND typeof(data_version) = 'integer' FROM characters WHERE id=?1");
    if (!cur.ok()) return WErr::Io;
    cur.B(1, k.killerCharacterId);
    if (WErr e = RowOr(cur.Step()); e != WErr::Ok) return e;
    if (cur.I(4) != 1) return WErr::Conflict;  // stored state outside the integer domain
    const KR::PreKill pre{cur.I(0), cur.I(1), cur.I(2), cur.I(3)};
    if (WErr e = CheckActorAndVersion(db, k.actor, pre.dataVersion); e != WErr::Ok) return e;
    const KR::Result rec = KR::Compute(*curve16_, pre, k.expReward, k.goldReward);
    if (!rec) return (rec.status == KR::Status::InvalidAward || rec.status == KR::Status::InvalidGoldReward) ? WErr::InvalidInput : WErr::Conflict;
    const KR::After& a = rec.after;
    if (!KR::SatisfiesCheck(KR::ToStoredRow(a))) return WErr::Io;  // defensive; the table CHECK enforces it too

    const uint64_t seq = expectedSeq + 1;
    Q kill(db, "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq,"
               " legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after)"
               " VALUES(?1,?2,?3,?4,?5,?6,?7,0,?8,?9,?10,?11,?12,?13)");
    if (!kill.ok()) return WErr::Io;
    kill.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, k.killerCharacterId)
        .B(5, S(k.request.hi)).B(6, S(k.request.lo)).B(7, S(seq)).B(8, a.levelAfter).B(9, a.expAfter).B(10, a.expApplied)
        .B(11, a.expCapped).B(12, a.goldAfter).B(13, a.dataVersionAfter);
    if (kill.Step() != SQLITE_DONE) return WriteFail(db);

    Q dead(db, "UPDATE world_entities SET alive=0, version=?3, state=?4 WHERE world_id=?1 AND entity_id=?2");
    if (!dead.ok()) return WErr::Io;
    dead.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(version)).Blob(4, k.finalState);
    if (dead.Step() != SQLITE_DONE) return WErr::Io;

    {
        Q up(db, "UPDATE characters SET level=?2, exp=?3, gold=?4, data_version = data_version + 1 WHERE id=?1 AND data_version=?5");
        if (!up.ok()) return WErr::Io;
        up.B(1, k.killerCharacterId).B(2, a.levelAfter).B(3, a.expAfter).B(4, a.goldAfter).B(5, pre.dataVersion);
        if (up.Step() != SQLITE_DONE) return WriteFail(db);
        if (sqlite3_changes(db) != 1) return WErr::Io;
        // The receipt must equal the characters row of this same transaction.
        Q chk(db, "SELECT level, exp, gold, data_version FROM characters WHERE id=?1");
        if (!chk.ok()) return WErr::Io;
        chk.B(1, k.killerCharacterId);
        if (chk.Step() != SQLITE_ROW || chk.I(0) != a.levelAfter || chk.I(1) != a.expAfter || chk.I(2) != a.goldAfter ||
            chk.I(3) != a.dataVersionAfter)
            return WErr::Io;
    }

    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(db, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        Q q(db, "INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y,"
                " loot_owner, loot_created_db_ms, loot_owner_until_db_ms, loot_public_at_db_ms)"
                " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)");
        if (!q.ok()) return WErr::Io;
        q.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, S(f.region.map)).B(5, S(f.region.region))
            .B(6, d.itemId).B(7, d.count).D(8, d.x).D(9, d.y).B(10, owned ? k.killerCharacterId : 0).B(11, created)
            .B(12, owned ? created + k.lootOwnerMs : 0).B(13, owned ? created + k.lootPublicMs : 0);
        if (q.Step() != SQLITE_DONE) return WriteFail(db);
        for (const int64_t c : k.lootEligible) {
            Q el(db, "INSERT INTO world_ground_item_loot(world_id, entity_id, generation, character_id) VALUES(?1,?2,?3,?4)");
            if (!el.ok()) return WErr::Io;
            el.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, c);
            if (el.Step() != SQLITE_DONE) return WriteFail(db);
        }
    }
    if (!InsertEvent(db, f.region, seq, f.epoch, kEventKill, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(db, k.request, kReqKill, k.entityId, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (WErr e = CheckActorIn(db, k.actor); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    KillOutcome out{false, seq, a.dataVersionAfter};
    out.after = KillAfter{a.levelAfter, a.expAfter, a.expApplied, a.expCapped, a.goldAfter, a.dataVersionAfter};
    out.mustReload = false;
    return out;
}

// ---------------------------------------------------------------- schema17 party award (SQLite)
// Read-only v17 validation (one rolled-back read transaction): cap mode V17, schema exactly 17, the approved exp
// profile, the canonical v16 contract, characters on curve 16, the mmo_party17 marker and the canonical party17 contract.
bool ValidateParty17Handle(persist::Database& db, std::string& error)
{
    error.clear();
    sqlite3* h = db.Handle();
    if (!h || !sqlite3_get_autocommit(h)) { error = "Party17 validation needs an idle handle"; return false; }
    persist::DbMode mode = persist::DbMode::V1;
    if (!persist::detail::CapModeOf(h, mode) || mode != persist::DbMode::V17) {
        error = "Party17 refused: the handle is not from OpenCapped(DbMode::V17)";
        return false;
    }
    std::string c16, c17;
    if (!persist::detail::Exp16CanonicalContractDump(c16) || !persist::detail::Party17CanonicalContractDump(c17)) {
        error = "Party17 refused: canonical schema unavailable";
        return false;
    }
    if (sqlite3_exec(h, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) { error = "Party17 validation: BEGIN failed"; return false; }
    struct End {
        sqlite3* h;
        bool active = true;
        ~End() { if (active) sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr); }
    } end{h};
    if (!persist::detail::CapGuardCheck(h)) { error = "Party17 refused: cap guard"; return false; }
    {
        Q v(h, "PRAGMA user_version");
        if (v.Step() != SQLITE_ROW) { error = "Party17 validation: read failed"; return false; }
        if (v.I(0) != persist::kV17Schema) { error = "Party17 refused: schema " + std::to_string(v.I(0)); return false; }
    }
    bool profileOk = false, markerOk = false;
    std::string d16, d17;
    if (!persist::detail::Exp16ProfileRowOk(h, profileOk) || !persist::detail::Party17MarkerOk(h, markerOk) ||
        !persist::detail::Exp16ContractDump(h, d16) || !persist::detail::Party17ContractDump(h, d17)) {
        error = "Party17 validation: read failed";
        return false;
    }
    if (!profileOk || !markerOk || d16 != c16 || d17 != c17) { error = "Party17 refused: profile / marker / contract differ"; return false; }
    if (persist::detail::ValidateExp16CharacterDomain(h) != persist::detail::Exp16CharacterDomainStatus::Ok) {
        error = "Party17 refused: characters outside curve 16";
        return false;
    }
    if (sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK || !sqlite3_get_autocommit(h)) {
        error = "Party17 validation: ROLLBACK failed";
        return false;
    }
    end.active = false;
    return true;
}

namespace {
KillPartyOutcome PartyStatus(PartyKillStatus st)
{
    KillPartyOutcome o;
    o.status = st;
    return o;
}
KillPartyOutcome PartyFenceFailed(int64_t id, WErr why)
{
    KillPartyOutcome o;
    o.status = PartyKillStatus::FenceFailed;
    o.failedCharacterId = id;
    o.failure = why;
    return o;
}
}  // namespace

std::unique_ptr<WorldStore> WorldStore::OpenParty17(persist::Database& db, std::string& error)
{
    if (!ValidateParty17Handle(db, error)) return nullptr;
    std::unique_ptr<WorldStore> s(new WorldStore(db, ExperienceProfile::Exp16));
    s->party17_ = true;
    return s;
}

WResult<KillPartyOutcome> WorldStore::CommitKillParty16(const Fence& f, uint64_t expectedSeq, const KillPartyRequest& p)
{
    namespace KR = Exp16KillReceipt;
    if (p.mode == uint8_t(PartyAwardMode::Durable)) return PartyStatus(PartyKillStatus::Unsupported);  // fail closed
    if (!party17_ || !curve16_) return PartyStatus(PartyKillStatus::Unsupported);
    std::string fpb;
    std::vector<PartyParticipant> parts;
    if (WErr e = KillPartyFp(f, p, allowUnfencedActors_, fpb, parts); e != WErr::Ok) return e;
    const KillRequest& k = p.base;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();

    // 1. Replay by the ORIGINAL RequestId (own request kind). Never re-keyed; never returns after-values to apply.
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(db, k.request, kReqKillParty, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Conflict) return PartyStatus(PartyKillStatus::Conflict);
    if (r == WErr::Ok) {
        KillPartyOutcome out = PartyStatus(PartyKillStatus::Replayed);
        out.seq = prevSeq;
        out.mustReload = true;
        Q rc(db, "SELECT character_id, role, exp_intended, exp_applied, gold_intended, gold_applied, level_after, exp_after,"
                 " gold_after, data_version_after FROM world_kill_awards WHERE world_id=?1 AND entity_id=?2 AND generation=?3"
                 " ORDER BY character_id");
        if (!rc.ok()) return WErr::Io;
        rc.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation));
        int st;
        while ((st = rc.Step()) == SQLITE_ROW) {
            PartyAwardApplied a;
            a.characterId = rc.I(0); a.role = uint8_t(rc.I(1)); a.expIntended = rc.I(2); a.expApplied = rc.I(3);
            a.goldIntended = rc.I(4); a.goldApplied = rc.I(5);
            a.after.levelAfter = rc.I(6); a.after.expAfter = rc.I(7); a.after.expApplied = rc.I(3);
            a.after.expCapped = rc.I(3) != rc.I(2) ? 1 : 0; a.after.goldAfter = rc.I(8); a.after.dataVersionAfter = rc.I(9);
            out.historical.push_back(a);
        }
        if (st != SQLITE_DONE) return WErr::Io;
        return out;  // read-only transaction rolled back; the caller reloads every participant
    }
    if (r != WErr::NotFound) return r;

    // 2. Region fence, entity/life row.
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;
    const bool owned = !k.lootEligible.empty();
    const int64_t created = owned ? LootNow(row.now) : 0;
    if (owned && !detail::LootWindowsFit(created, k.lootPublicMs)) return WErr::Io;
    Q ent(db, "SELECT generation, alive, version, map_id, region_id, kind FROM world_entities WHERE world_id=?1 AND entity_id=?2");
    if (!ent.ok()) return WErr::Io;
    ent.B(1, S(f.region.world)).B(2, S(k.entityId));
    if (WErr e = RowOr(ent.Step()); e != WErr::Ok) return e;
    if (ent.I(5) != 2) return WErr::InvalidInput;
    if (U(ent.I(3)) != f.region.map || U(ent.I(4)) != f.region.region) return WErr::NotOwner;
    if (U(ent.I(0)) != k.generation || ent.I(1) == 0) return WErr::Conflict;
    const uint64_t version = U(ent.I(2)) + 1;

    // 3. Every participant's characters row (ascending CharId), THEN every lease (same order). BEGIN IMMEDIATE holds
    //    the write lock already; the reads keep the documented grouped order (no character/lease interleaving).
    std::vector<KR::PreKill> pre(parts.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        if (lockTrace_) lockTrace_('c', parts[i].characterId);
        Q cur(db, "SELECT level, exp, gold, data_version, typeof(level) = 'integer' AND typeof(exp) = 'integer'"
                  " AND typeof(gold) = 'integer' AND typeof(data_version) = 'integer' FROM characters WHERE id=?1");
        if (!cur.ok()) return WErr::Io;
        cur.B(1, parts[i].characterId);
        const int st = cur.Step();
        if (st == SQLITE_DONE) return PartyFenceFailed(parts[i].characterId, WErr::NotFound);
        if (st != SQLITE_ROW) return WErr::Io;
        if (cur.I(4) != 1) return PartyFenceFailed(parts[i].characterId, WErr::Conflict);
        pre[i] = KR::PreKill{cur.I(0), cur.I(1), cur.I(2), cur.I(3)};
    }
    for (size_t i = 0; i < parts.size(); ++i) {
        if (lockTrace_) lockTrace_('l', parts[i].characterId);
        const ActorFence& af = parts[i].fence;
        if (WErr e = CheckActorAndVersion(db, af, pre[i].dataVersion); e != WErr::Ok) return PartyFenceFailed(parts[i].characterId, e);
        // The frozen own level must still be the row's level (a level change also bumps data_version; belt and braces).
        if (parts[i].role == uint8_t(PartyAwardRole::Recipient) && pre[i].level != parts[i].level)
            return PartyFenceFailed(parts[i].characterId, WErr::ActorVersionMismatch);
    }

    // 4. After-values per participant (curve 16, gold capped at UINT32_MAX), all before any write.
    KillPartyOutcome out = PartyStatus(PartyKillStatus::Committed);
    size_t killerIdx = parts.size();
    for (size_t i = 0; i < parts.size(); ++i) {
        const KR::Result rec = KR::Compute(*curve16_, pre[i], parts[i].expIntended, parts[i].goldIntended);
        if (!rec) return PartyFenceFailed(parts[i].characterId, WErr::Conflict);
        if (!KR::SatisfiesCheck(KR::ToStoredRow(rec.after))) return WErr::Io;
        PartyAwardApplied a;
        a.characterId = parts[i].characterId;
        a.role = parts[i].role;
        a.expIntended = parts[i].expIntended;
        a.expApplied = rec.after.expApplied;
        a.goldIntended = parts[i].goldIntended;
        a.goldApplied = rec.after.goldAfter - pre[i].gold;
        a.after = KillAfter{rec.after.levelAfter, rec.after.expAfter, rec.after.expApplied, rec.after.expCapped,
                            rec.after.goldAfter, rec.after.dataVersionAfter};
        if (parts[i].characterId == k.killerCharacterId) killerIdx = i;
        out.lines.push_back(a);
    }
    if (killerIdx == parts.size()) return WErr::Io;  // unreachable: the killer is always a participant
    const KillAfter& ka = out.lines[killerIdx].after;

    // 5. Receipts, characters (each once), entity, drops, event, request.
    const uint64_t seq = expectedSeq + 1;
    Q kill(db, "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq,"
               " legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after)"
               " VALUES(?1,?2,?3,?4,?5,?6,?7,0,?8,?9,?10,?11,?12,?13)");
    if (!kill.ok()) return WErr::Io;
    kill.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, k.killerCharacterId)
        .B(5, S(k.request.hi)).B(6, S(k.request.lo)).B(7, S(seq)).B(8, ka.levelAfter).B(9, ka.expAfter).B(10, ka.expApplied)
        .B(11, ka.expCapped).B(12, ka.goldAfter).B(13, ka.dataVersionAfter);
    if (kill.Step() != SQLITE_DONE) return WriteFail(db);
    Q hdr(db, "INSERT INTO world_kill_party(world_id, entity_id, generation, award_mode, party_id, party_generation, eligible_n,"
              " monster_level, base_exp, base_gold, participants) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)");
    if (!hdr.ok()) return WErr::Io;
    hdr.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, p.mode).B(5, p.partyId)
        .B(6, S(p.expectedPartyGeneration)).B(7, p.eligibleN).B(8, p.monsterLevel).B(9, k.expReward).B(10, k.goldReward)
        .B(11, int64_t(parts.size()));
    if (hdr.Step() != SQLITE_DONE) return WriteFail(db);
    for (size_t i = 0; i < parts.size(); ++i) {
        const PartyAwardApplied& a = out.lines[i];
        Q aw(db, "INSERT INTO world_kill_awards(world_id, entity_id, generation, character_id, role, exp_intended, exp_applied,"
                 " gold_intended, gold_applied, level_after, exp_after, gold_after, data_version_after)"
                 " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)");
        if (!aw.ok()) return WErr::Io;
        aw.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, a.characterId).B(5, a.role)
            .B(6, a.expIntended).B(7, a.expApplied).B(8, a.goldIntended).B(9, a.goldApplied).B(10, a.after.levelAfter)
            .B(11, a.after.expAfter).B(12, a.after.goldAfter).B(13, a.after.dataVersionAfter);
        if (aw.Step() != SQLITE_DONE) return WriteFail(db);
        Q up(db, "UPDATE characters SET level=?2, exp=?3, gold=?4, data_version = data_version + 1 WHERE id=?1 AND data_version=?5");
        if (!up.ok()) return WErr::Io;
        up.B(1, a.characterId).B(2, a.after.levelAfter).B(3, a.after.expAfter).B(4, a.after.goldAfter).B(5, pre[i].dataVersion);
        if (up.Step() != SQLITE_DONE) return WriteFail(db);
        if (sqlite3_changes(db) != 1) return PartyFenceFailed(a.characterId, WErr::ActorVersionMismatch);
    }
    Q dead(db, "UPDATE world_entities SET alive=0, version=?3, state=?4 WHERE world_id=?1 AND entity_id=?2");
    if (!dead.ok()) return WErr::Io;
    dead.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(version)).Blob(4, k.finalState);
    if (dead.Step() != SQLITE_DONE) return WErr::Io;
    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(db, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        Q q(db, "INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y,"
                " loot_owner, loot_created_db_ms, loot_owner_until_db_ms, loot_public_at_db_ms)"
                " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13)");
        if (!q.ok()) return WErr::Io;
        q.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, S(f.region.map)).B(5, S(f.region.region))
            .B(6, d.itemId).B(7, d.count).D(8, d.x).D(9, d.y).B(10, owned ? k.killerCharacterId : 0).B(11, created)
            .B(12, owned ? created + k.lootOwnerMs : 0).B(13, owned ? created + k.lootPublicMs : 0);
        if (q.Step() != SQLITE_DONE) return WriteFail(db);
        for (const int64_t c : k.lootEligible) {
            Q el(db, "INSERT INTO world_ground_item_loot(world_id, entity_id, generation, character_id) VALUES(?1,?2,?3,?4)");
            if (!el.ok()) return WErr::Io;
            el.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, c);
            if (el.Step() != SQLITE_DONE) return WriteFail(db);
        }
    }
    if (!InsertEvent(db, f.region, seq, f.epoch, kEventKill, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(db, k.request, kReqKillParty, k.entityId, fpb, seq, -1)) return WErr::Io;

    // 6. Fresh DB clock before COMMIT: region fence (AdvanceSeq re-reads it) and EVERY participant's lease.
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    for (const auto& pp : parts)
        if (WErr e = CheckActorIn(db, pp.fence); e != WErr::Ok) return PartyFenceFailed(pp.characterId, e);
    if (!t.Commit()) return WErr::Io;
    out.seq = seq;
    return out;
}

WResult<PickupOutcome> WorldStore::CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p)
{
    std::string fpb;
    if (WErr e = detail::PickupFp(f, p, fpb); e != WErr::Ok) return e;
    if (WErr e = ValidateActor(p.actor, p.characterId, allowUnfencedActors_); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    uint64_t prevSeq = 0;
    int prevSlot = -1;
    WErr r = LookupRequest(db, p.request, kReqPickup, p.entityId, fpb, prevSeq, prevSlot);
    if (r == WErr::Ok) return PickupOutcome{true, prevSeq, prevSlot, 0};
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;

    Q item(db, "SELECT item_id, count, taken_by, map_id, region_id, loot_owner, loot_owner_until_db_ms, loot_public_at_db_ms,"
               " EXISTS (SELECT 1 FROM world_ground_item_loot l WHERE l.world_id=?1 AND l.entity_id=?2 AND l.generation=?3"
               " AND l.character_id=?4) FROM world_ground_items WHERE world_id=?1 AND entity_id=?2 AND generation=?3");
    if (!item.ok()) return WErr::Io;
    item.B(1, S(f.region.world)).B(2, S(p.entityId)).B(3, S(p.generation)).B(4, p.characterId);
    if (WErr e = RowOr(item.Step()); e != WErr::Ok) return e;
    if (U(item.I(3)) != f.region.map || U(item.I(4)) != f.region.region) return WErr::NotOwner;
    if (item.I(2) != 0) return WErr::AlreadyTaken;
    const int64_t itemId = item.I(0), count = item.I(1);
    // Loot windows (v13), decided in this BEGIN IMMEDIATE transaction before any write; the CAS below repeats the
    // predicate in SQL. Refused -> nothing written (the transaction rolls back).
    const int64_t lootNow = LootNow(row.now);
    if (!LootAllows(item.I(5), item.I(6), item.I(7), item.I(8) != 0, p.characterId, lootNow)) return WErr::NotLootEligible;

    // Picker: characters row, then its lease (actor fence) before any write.
    int64_t dataVersion = 0;
    {
        Q ch(db, "SELECT data_version FROM characters WHERE id=?1");
        if (!ch.ok()) return WErr::Io;
        ch.B(1, p.characterId);
        if (WErr e = RowOr(ch.Step()); e != WErr::Ok) return e;
        dataVersion = ch.I(0);
    }
    if (WErr e = CheckActorAndVersion(db, p.actor, dataVersion); e != WErr::Ok) return e;
    if (count > kMaxStack) return WErr::InventoryFull;  // legacy row above the shared stack bound: never grant it

    // Stack onto the same item if present, otherwise the lowest free slot. Full -> reject, nothing consumed.
    int slot = -1;
    {
        Q same(db, "SELECT slot FROM inventory WHERE character_id=?1 AND item_id=?2 AND slot < ?3 ORDER BY slot LIMIT 1");
        if (!same.ok()) return WErr::Io;
        same.B(1, p.characterId).B(2, itemId).B(3, p.maxSlots);
        int rc = same.Step();
        if (rc == SQLITE_ROW) slot = int(same.I(0));
        else if (rc != SQLITE_DONE) return WErr::Io;
    }
    if (slot >= 0) {
        Q have(db, "SELECT count FROM inventory WHERE character_id=?1 AND slot=?2");
        if (!have.ok()) return WErr::Io;
        have.B(1, p.characterId).B(2, slot);
        if (have.Step() != SQLITE_ROW) return WErr::Io;
        if (have.I(0) > kMaxStack - count) return WErr::InventoryFull;  // stack would overflow: reject, consume nothing
        Q q(db, "UPDATE inventory SET count = count + ?3 WHERE character_id=?1 AND slot=?2");
        if (!q.ok()) return WErr::Io;
        q.B(1, p.characterId).B(2, slot).B(3, count);
        if (q.Step() != SQLITE_DONE) return WErr::Io;
    } else {
        Q used(db, "SELECT slot FROM inventory WHERE character_id=?1 ORDER BY slot");
        if (!used.ok()) return WErr::Io;
        used.B(1, p.characterId);
        int next = 0;
        while (used.Step() == SQLITE_ROW) {
            if (used.I(0) != next) break;
            ++next;
        }
        if (next >= p.maxSlots) return WErr::InventoryFull;
        slot = next;
        Q q(db, "INSERT INTO inventory(character_id, slot, item_id, count) VALUES(?1,?2,?3,?4)");
        if (!q.ok()) return WErr::Io;
        q.B(1, p.characterId).B(2, slot).B(3, itemId).B(4, count);
        if (q.Step() != SQLITE_DONE) return sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_FOREIGNKEY ? WErr::NotFound : WErr::Io;
    }
    {
        Q bump(db, "UPDATE characters SET data_version = data_version + 1 WHERE id=?1");
        if (!bump.ok()) return WErr::Io;
        bump.B(1, p.characterId);
        if (bump.Step() != SQLITE_DONE) return WErr::Io;
    }
    // CAS: only an untaken item the picker may take (loot window predicate, v13) flips to taken (the tombstone row
    // stays for replay safety).
    Q take(db, "UPDATE world_ground_items SET taken_by=?4 WHERE world_id=?1 AND entity_id=?2 AND generation=?3 AND taken_by=0"
               " AND (loot_owner=0 OR loot_owner=?4 OR ?5 >= loot_public_at_db_ms OR (?5 >= loot_owner_until_db_ms AND EXISTS"
               " (SELECT 1 FROM world_ground_item_loot l WHERE l.world_id=?1 AND l.entity_id=?2 AND l.generation=?3"
               " AND l.character_id=?4)))");
    if (!take.ok()) return WErr::Io;
    take.B(1, S(f.region.world)).B(2, S(p.entityId)).B(3, S(p.generation)).B(4, p.characterId).B(5, lootNow);
    // A statement error (e.g. a trigger ABORT or I/O) is Io, never AlreadyTaken: the item is still on the ground and the
    // caller must resync, not hide it (PG parity). Only a clean "0 rows changed" means taken / not allowed.
    if (take.Step() != SQLITE_DONE) return WErr::Io;
    if (sqlite3_changes(db) != 1) return WErr::AlreadyTaken;

    const uint64_t seq = expectedSeq + 1;
    if (!InsertEvent(db, f.region, seq, f.epoch, kEventPickup, p.eventPayload)) return WErr::Io;
    if (!RecordRequest(db, p.request, kReqPickup, p.entityId, fpb, seq, slot)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (WErr e = CheckActorIn(db, p.actor); e != WErr::Ok) return e;  // final actor check right before COMMIT
    if (!t.Commit()) return WErr::Io;
    return PickupOutcome{false, seq, slot, dataVersion + 1};
}

WResult<uint64_t> WorldStore::ExpireGroundItems(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                                const std::vector<ItemKey>& items)
{
    std::vector<ItemKey> sorted;
    std::string fpb;
    if (WErr e = detail::ExpireFp(f, items, sorted, fpb); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    uint64_t prevSeq = 0;
    int unused = 0;
    WErr r = LookupRequest(db, request, kReqExpire, f.region.region, fpb, prevSeq, unused);
    if (r == WErr::Ok) return prevSeq;
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;

    std::vector<uint8_t> outcomes(sorted.size(), 0);
    Q get(db, "SELECT taken_by, map_id, region_id FROM world_ground_items WHERE world_id=?1 AND entity_id=?2 AND generation=?3");
    Q tomb(db, "UPDATE world_ground_items SET taken_by=?4 WHERE world_id=?1 AND entity_id=?2 AND generation=?3 AND taken_by=0");
    if (!get.ok() || !tomb.ok()) return WErr::Io;
    for (size_t i = 0; i < sorted.size(); i++) {
        const ItemKey& k = sorted[i];
        get.Reset();
        get.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation));
        if (WErr e = RowOr(get.Step()); e != WErr::Ok) return e;  // unknown item -> NotFound, nothing written
        if (U(get.I(1)) != f.region.map || U(get.I(2)) != f.region.region) return WErr::NotOwner;
        const int64_t takenBy = get.I(0);
        if (takenBy != 0) {
            outcomes[i] = takenBy == kTakenByExpired ? 2 : 1;  // no-op, recorded
            continue;
        }
        tomb.Reset();
        tomb.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, kTakenByExpired);
        if (tomb.Step() != SQLITE_DONE || sqlite3_changes(db) != 1) return WErr::Io;
    }
    const uint64_t seq = expectedSeq + 1;
    if (!InsertEvent(db, f.region, seq, f.epoch, kEventExpire, detail::ExpirePayload(sorted, outcomes))) return WErr::Io;
    if (!RecordRequest(db, request, kReqExpire, f.region.region, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return seq;
}

WResult<uint32_t> WorldStore::CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& batch)
{
    if (WErr e = detail::ValidateHpBatch(batch); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return t.failure();
    RegionRow row;
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    // Lease fence without a sequence precondition (a checkpoint neither reads nor advances the event sequence).
    if (WErr e = CheckFence(db, f, row.seq, row); e != WErr::Ok) return e;
    Q up(db, "UPDATE world_entities SET hp=?4, hp_generation=?3, cx=?7, cy=?8 WHERE world_id=?1 AND entity_id=?2 AND generation=?3"
             " AND alive=1 AND kind=2 AND map_id=?5 AND region_id=?6");
    if (!up.ok()) return WErr::Io;
    uint32_t updated = 0;
    for (const auto& h : batch) {
        up.Reset();
        up.B(1, S(f.region.world)).B(2, S(h.entityId)).B(3, S(h.generation)).B(4, h.hp).B(5, S(f.region.map))
            .B(6, S(f.region.region)).D(7, h.x).D(8, h.y);
        if (up.Step() != SQLITE_DONE) return WErr::Io;
        updated += uint32_t(sqlite3_changes(db));
    }
    // Final fence with a fresh DB clock (BEGIN IMMEDIATE: the sequence cannot have moved).
    RegionRow finalRow;
    if (WErr e = CheckFence(db, f, row.seq, finalRow); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return updated;
}

WResult<RegionSnapshot> WorldStore::LoadRegion(const RegionKey& r)
{
    sqlite3* db = db_.Handle();
    // One read transaction so lease, sequence, entities and items are a consistent cut.
    if (!sqlite3_get_autocommit(db) || sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
        return persist::detail::CapOwnershipLost(db) ? WErr::OwnershipLost : WErr::Io;
    struct End { sqlite3* db; ~End() { sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr); } } end{db};
    if (!persist::detail::CapGuardCheck(db)) return WErr::OwnershipLost;  // v15 phase 3 cap guard (read-only tx)
    RegionSnapshot snap;
    RegionRow row;
    if (!ReadRegion(db, r, row)) return WErr::Io;
    snap.lease.region = r;
    snap.lease.owner = {row.node, row.boot};
    snap.lease.epoch = row.epoch;
    snap.lease.expiresAtMs = row.expires;
    snap.lease.dbNowMs = row.now;
    snap.lease.committedSeq = row.seq;
    Q e(db, "SELECT entity_id, kind, generation, version, alive, state, hp, hp_generation, cx, cy FROM world_entities"
            " WHERE world_id=?1 AND map_id=?2 AND region_id=?3 ORDER BY entity_id");
    if (!e.ok()) return WErr::Io;
    e.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
    int rc;
    while ((rc = e.Step()) == SQLITE_ROW) {
        EntityState st{U(e.I(0)), uint32_t(e.I(1)), U(e.I(2)), U(e.I(3)), e.I(4) != 0, e.Bytes(5)};
        st.checkpointHp = detail::CheckpointHpOf(st, e.I(6), U(e.I(7)));
        detail::CheckpointPosOf(st, !e.Null(8) && !e.Null(9), e.F(8), e.F(9));
        snap.entities.push_back(std::move(st));
    }
    if (rc != SQLITE_DONE) return WErr::Io;
    // taken_by = 0 only: picked-up (> 0) and expired (kTakenByExpired) items are tombstones.
    Q g(db, "SELECT entity_id, generation, item_id, count, x, y, loot_owner, loot_owner_until_db_ms, loot_public_at_db_ms"
            " FROM world_ground_items WHERE world_id=?1 AND map_id=?2 AND region_id=?3 AND taken_by=0 ORDER BY entity_id");
    if (!g.ok()) return WErr::Io;
    g.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
    while ((rc = g.Step()) == SQLITE_ROW)
        snap.items.push_back({U(g.I(0)), U(g.I(1)), int32_t(g.I(2)), int32_t(g.I(3)), float(g.F(4)), float(g.F(5)), g.I(6),
                              g.I(7), g.I(8)});
    if (rc != SQLITE_DONE) return WErr::Io;
    return snap;
}

WResult<std::vector<Event>> WorldStore::ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max)
{
    if (max == 0 || max > 4096) return WErr::InvalidInput;
    sqlite3* db = db_.Handle();
    // v15 phase 3 C3a (S12): one guarded read transaction, like LoadRegion. Never inside a caller transaction.
    if (!sqlite3_get_autocommit(db) || sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
        return persist::detail::CapOwnershipLost(db) ? WErr::OwnershipLost : WErr::Io;
    struct End { sqlite3* db; ~End() { sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr); } } end{db};
    if (!persist::detail::CapGuardCheck(db)) return WErr::OwnershipLost;
    Q q(db, "SELECT seq, epoch, type, payload FROM world_events WHERE world_id=?1 AND map_id=?2 AND region_id=?3"
                      " AND seq > ?4 ORDER BY seq LIMIT ?5");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(afterSeq)).B(5, max);
    std::vector<Event> out;
    int rc;
    while ((rc = q.Step()) == SQLITE_ROW) out.push_back({U(q.I(0)), U(q.I(1)), uint32_t(q.I(2)), q.Bytes(3)});
    if (rc != SQLITE_DONE) return WErr::Io;
    return out;
}

WResult<RegionHead> WorldStore::ReadRegionHead(const RegionKey& r)
{
    // ReadRegion: region row, or the DB clock alone when the row is missing. Never inside a caller transaction:
    // refuse to piggy-back on someone else's open transaction.
    sqlite3* db = db_.Handle();
    // v15 phase 3 C3a (S13): the SELECT runs in one guarded read transaction (deferred BEGIN + cap guard).
    if (!sqlite3_get_autocommit(db) || sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
        return persist::detail::CapOwnershipLost(db) ? WErr::OwnershipLost : WErr::Io;
    struct End { sqlite3* db; ~End() { sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr); } } end{db};
    if (!persist::detail::CapGuardCheck(db)) return WErr::OwnershipLost;
    RegionRow row;
    if (!ReadRegion(db, r, row)) return WErr::Io;
    RegionHead h;
    h.exists = row.exists;
    h.owner = {row.node, row.boot};
    h.epoch = row.epoch;
    h.leaseExpiresDbMs = row.expires;
    h.committedSeq = row.seq;
    h.dbNowMs = row.now;
    return h;
}

} // namespace mmo::store
