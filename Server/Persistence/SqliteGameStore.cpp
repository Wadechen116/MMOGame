#include "ExpiryClock.h"
#include "SqliteGameStore.h"
#include "GuildKickRules.h"

#include "CharacterLeaseRules.h"
#include "RegistrationRules.h"
#include "RepoRules.h"
#include "WorldStore.h"  // schema16 E3: store::ValidateExp16Handle (shared Exp16 open validation)
#include "sqlite3.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace mmo::persist {

namespace {

constexpr const char* kDbNowSql = "SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)";

int64_t S(uint64_t v) { int64_t r; std::memcpy(&r, &v, sizeof r); return r; }
uint64_t U(int64_t v) { uint64_t r; std::memcpy(&r, &v, sizeof r); return r; }

class Q {
public:
    Q(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Q() { sqlite3_finalize(s_); }
    Q(const Q&) = delete;
    Q& operator=(const Q&) = delete;
    bool ok() const { return s_ != nullptr; }
    Q& B(int i, int64_t v) { sqlite3_bind_int64(s_, i, v); return *this; }
    int Step() { return s_ ? sqlite3_step(s_) : SQLITE_ERROR; }
    int64_t I(int c) const { return sqlite3_column_int64(s_, c); }
    Q& Bl(int i, const uint8_t* p, size_t n) { sqlite3_bind_blob(s_, i, p, int(n), SQLITE_TRANSIENT); return *this; }
    // Copies a column blob of exactly N bytes into out; false on NULL / other size.
    template <size_t N>
    bool Blob(int c, std::array<uint8_t, N>& out) const
    {
        const void* p = sqlite3_column_blob(s_, c);
        if (!p || sqlite3_column_bytes(s_, c) != int(N)) return false;
        std::memcpy(out.data(), p, N);
        return true;
    }
    Q& T(int i, const std::string& v) { sqlite3_bind_text(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT); return *this; }
    std::string Text(int c) const
    {
        const unsigned char* p = sqlite3_column_text(s_, c);
        return p ? std::string(reinterpret_cast<const char*>(p), size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
    bool Done() { return Step() == SQLITE_DONE; }
private:
    sqlite3_stmt* s_ = nullptr;
};

// Top-level BEGIN IMMEDIATE ... COMMIT; rolls back unless committed. Refuses to nest: an authoritative lease
// decision must not depend on a caller's open (possibly deferred, possibly stale) transaction.
class ImmediateTx {
public:
    explicit ImmediateTx(sqlite3* db)
        : db_(db), active_(sqlite3_get_autocommit(db) && sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK)
    {
        // v15 phase 3 cap guard: a capped handle whose version/identity changed refuses (OwnershipLost, sticky).
        if (active_ && !detail::CapGuardCheck(db)) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            active_ = false;
        }
        lost_ = !active_ && detail::CapOwnershipLost(db);
    }
    ~ImmediateTx() { if (active_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    ImmediateTx(const ImmediateTx&) = delete;
    ImmediateTx& operator=(const ImmediateTx&) = delete;
    bool begun() const { return active_; }
    Error failure() const { return lost_ ? Error::OwnershipLost : Error::Io; }
    bool Commit()
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) return false;  // dtor rolls back
        active_ = false;
        return true;
    }
private:
    sqlite3* db_;
    bool active_;
    bool lost_ = false;
};

// v15 phase 3 C3a: top-level read scope for the directory/lookup reads (S8..S11). Deferred BEGIN (SHARED lock only)
// + the cap guard, the same shape as WorldStore::LoadRegion. Refuses to nest: a read must not piggy-back on a
// caller's open transaction, whose guard (if any) this scope cannot see.
class ReadTx {
public:
    explicit ReadTx(sqlite3* db)
        : db_(db), active_(sqlite3_get_autocommit(db) && sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK)
    {
        if (active_ && !detail::CapGuardCheck(db)) {
            sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
            active_ = false;
        }
        lost_ = !active_ && detail::CapOwnershipLost(db);
    }
    ~ReadTx() { if (active_) sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr); }
    ReadTx(const ReadTx&) = delete;
    ReadTx& operator=(const ReadTx&) = delete;
    bool begun() const { return active_; }
    Error failure() const { return lost_ ? Error::OwnershipLost : Error::Io; }
private:
    sqlite3* db_;
    bool active_;
    bool lost_ = false;
};

// v15 phase 3 C3a: SAVEPOINT scope that nests inside a caller's transaction (the fenced SaveCharacterAndCreateGuild
// calls the legacy one inside its guarded BEGIN IMMEDIATE). At the OUTERMOST level it runs the cap guard right after
// the SAVEPOINT (same rule as persist::Txn); nested, the enclosing top-level scope already ran it.
// R-33: used only for writes, so at the OUTERMOST level it first takes the file write lock with BEGIN IMMEDIATE
// (busy_timeout waits), then nests the SAVEPOINT; a deferred start upgraded read->write after the guard read and
// could fail at once with SQLITE_BUSY / SQLITE_BUSY_SNAPSHOT (-> Io). Same rule as persist::Txn Mode::Write.
class GuardedSavepoint {
public:
    explicit GuardedSavepoint(sqlite3* db) : db_(db)
    {
        const bool top = sqlite3_get_autocommit(db) != 0;
        if (top) {
#ifndef MMO_R33_MUTANT_DEFERRED  // mutant: old deferred top-level start (regression test must fail)
            outer_ = sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
#else
            outer_ = sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK;
#endif
            if (!outer_) {
                lost_ = detail::CapOwnershipLost(db);
                return;
            }
        }
        active_ = sqlite3_exec(db, "SAVEPOINT mmo_gs_sp", nullptr, nullptr, nullptr) == SQLITE_OK;
        if (active_ && top && !detail::CapGuardCheck(db)) {
            Undo();
            active_ = false;
        }
        lost_ = !active_ && detail::CapOwnershipLost(db);
        if (!active_) EndOuter();
    }
    ~GuardedSavepoint()
    {
        if (active_) Undo();
        EndOuter();
    }
    GuardedSavepoint(const GuardedSavepoint&) = delete;
    GuardedSavepoint& operator=(const GuardedSavepoint&) = delete;
    bool begun() const { return active_; }
    Error failure() const { return lost_ ? Error::OwnershipLost : Error::Io; }
    bool Commit()
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "RELEASE mmo_gs_sp", nullptr, nullptr, nullptr) != SQLITE_OK) return false;  // dtor undoes
        active_ = false;
        if (outer_) {
            if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) return false;  // dtor rolls back
            outer_ = false;
        }
        return true;
    }
private:
    void Undo()
    {
        sqlite3_exec(db_, "ROLLBACK TO mmo_gs_sp", nullptr, nullptr, nullptr);
        sqlite3_exec(db_, "RELEASE mmo_gs_sp", nullptr, nullptr, nullptr);
    }
    void EndOuter()
    {
        if (outer_) {
            sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
            outer_ = false;
        }
    }
    sqlite3* db_;
    bool outer_ = false;
    bool active_ = false;
    bool lost_ = false;
};

bool DbNow(sqlite3* h, int64_t& out)
{
    Q q(h, kDbNowSql);
    if (!q.ok() || q.Step() != SQLITE_ROW) return false;
    out = persist::expiry::ObserveDbClock(q.I(0));
    return true;
}

// 1 exists, 0 missing, -1 error.
int CharacterExists(sqlite3* h, CharacterId id)
{
    Q q(h, "SELECT 1 FROM characters WHERE id=?1");
    if (!q.ok()) return -1;
    q.B(1, id);
    const int rc = q.Step();
    return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

// Registration enforcement (RegistrationRules.h): first row access of the lease transaction.
Error CheckRegistered(sqlite3* h, const store::NodeIdentity& owner)
{
    switch (store::registration::CheckSqlite(h, owner)) {
    case store::registration::Check::Ok: return Error::Ok;
    case store::registration::Check::Refused: return Error::Unregistered;
    case store::registration::Check::Io: break;
    }
    return Error::Io;
}

bool ReadLease(sqlite3* h, CharacterId id, lease::Row& out)
{
    Q q(h, "SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id=?1");
    if (!q.ok()) return false;
    q.B(1, id);
    out = lease::Row{};
    const int rc = q.Step();
    if (rc == SQLITE_DONE) return true;
    if (rc != SQLITE_ROW) return false;
    out.exists = true;
    out.node = U(q.I(0)); out.boot = U(q.I(1)); out.epoch = U(q.I(2)); out.expiresDbMs = q.I(3);
    return true;
}

// Inside the write transaction: character row first, then its lease row, then a fresh DB clock reading.
Error CheckFenceIn(sqlite3* h, const CharacterFence& f)
{
    const int exists = CharacterExists(h, f.characterId);
    if (exists < 0) return Error::Io;
    if (exists == 0) return Error::NotFound;
    lease::Row row;
    int64_t now = 0;
    if (!ReadLease(h, f.characterId, row) || !DbNow(h, now)) return Error::Io;
    return lease::CheckFence(row, f, now);
}

// Final check after all mutations, immediately before COMMIT: same lease row (the BEGIN IMMEDIATE write lock is
// still held, so no other connection can have changed it), fresh DB clock (a new statement reads a new time).
// A slow statement that outlived the lease then rolls back. Narrows the window to COMMIT; not an exact bound.
Error RecheckFenceIn(sqlite3* h, const CharacterFence& f)
{
    lease::Row row;
    int64_t now = 0;
    if (!ReadLease(h, f.characterId, row) || !DbNow(h, now)) return Error::Io;
    return lease::CheckFence(row, f, now);
}

// Durable op lookup (GameStore.h), after the fence check inside the write transaction. replay=true: the op was
// already applied with the same fingerprint (out = recorded outcome). OpConflict: same id, different content.
Error OpLookupIn(sqlite3* h, const CharacterFence& f, const CharacterOp& op, OpApplied& out, bool& replay)
{
    replay = false;
    if (op.Empty()) return Error::Ok;
    Q q(h, "SELECT fingerprint, result_data_version, result_value FROM character_applied_ops"
           " WHERE character_id=?1 AND op_id=?2");
    if (!q.ok()) return Error::Io;
    q.B(1, f.characterId).B(2, S(op.opId));
    const int rc = q.Step();
    if (rc == SQLITE_DONE) return Error::Ok;
    if (rc != SQLITE_ROW) return Error::Io;
    if (U(q.I(0)) != op.fingerprint) return Error::OpConflict;
    out.alreadyApplied = true;
    out.dataVersion = q.I(1);
    out.value = q.I(2);
    replay = true;
    return Error::Ok;
}

// Records an applied op after the mutations (before the final fence recheck) and trims the character's ring to the
// newest kAppliedOpsPerCharacter rows (at most one row per call is deleted: bounded work).
Error OpRecordIn(sqlite3* h, const CharacterFence& f, const CharacterOp& op, int64_t value, OpApplied& out)
{
    out = OpApplied{};
    if (op.Empty()) return Error::Ok;
    Q v(h, "SELECT data_version FROM characters WHERE id=?1");
    if (!v.ok()) return Error::Io;
    v.B(1, f.characterId);
    if (v.Step() != SQLITE_ROW) return Error::Io;
    out.dataVersion = v.I(0);
    out.value = value;
    Q ins(h, "INSERT INTO character_applied_ops(character_id, op_id, fingerprint, result_data_version, result_value,"
             " applied_seq, applied_at_ms) VALUES(?1, ?2, ?3, ?4, ?5,"
             " (SELECT COALESCE(MAX(applied_seq), 0) + 1 FROM character_applied_ops WHERE character_id=?1),"
             " CAST(unixepoch('subsec') * 1000 AS INTEGER))");
    if (!ins.ok() || !ins.B(1, f.characterId).B(2, S(op.opId)).B(3, S(op.fingerprint)).B(4, out.dataVersion)
                         .B(5, value).Done())
        return Error::Io;
    Q del(h, "DELETE FROM character_applied_ops WHERE character_id=?1 AND applied_seq <="
             " (SELECT MAX(applied_seq) FROM character_applied_ops WHERE character_id=?1) - ?2");
    if (!del.ok() || !del.B(1, f.characterId).B(2, kAppliedOpsPerCharacter).Done()) return Error::Io;
    return Error::Ok;
}

template <size_t N>
bool AllZero(const std::array<uint8_t, N>& a)
{
    for (uint8_t b : a) if (b) return false;
    return true;
}
bool ValidDestination(const TransferDestination& d) { return d.world != 0 && d.region != 0 && d.map >= 1 && d.map <= kMaxMapId; }

// Normal login (AcquireCharacterLease): every issued / claimed (unfinalized) ticket of the character becomes
// invalidated in the acquiring transaction.
bool InvalidateTicketsIn(sqlite3* h, CharacterId id, int64_t now)
{
    Q q(h, "UPDATE transfer_tickets SET state=3, ended_db_ms=?2 WHERE character_id=?1 AND state IN (0, 1)");
    return q.ok() && q.B(1, id).B(2, now).Done();
}

// 1: the live lease `row` is the lease of a claimed, unfinalized ticket claimed at least kTransferFinalizeWindowMs
// ago (a normal login may take it over); 0: no; -1: error.
int StaleClaimIn(sqlite3* h, CharacterId id, const lease::Row& row, int64_t now)
{
    Q q(h, "SELECT 1 FROM transfer_tickets WHERE character_id=?1 AND state=1 AND claim_node=?2 AND claim_boot=?3"
           " AND claim_epoch=?4 AND claimed_db_ms + ?5 <= ?6 LIMIT 1");
    if (!q.ok()) return -1;
    q.B(1, id).B(2, S(row.node)).B(3, S(row.boot)).B(4, S(row.epoch)).B(5, kTransferFinalizeWindowMs).B(6, now);
    const int rc = q.Step();
    return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

// 1: the live lease `row` is the lease of a claimed, unfinalized ticket claimed LESS than kTransferFinalizeWindowMs
// ago; 0: no; -1: error. Such a lease is exclusive to that claim, even against a normal acquire by the same owner.
int LiveClaimIn(sqlite3* h, CharacterId id, const lease::Row& row, int64_t now)
{
    Q q(h, "SELECT 1 FROM transfer_tickets WHERE character_id=?1 AND state=1 AND claim_node=?2 AND claim_boot=?3"
           " AND claim_epoch=?4 AND claimed_db_ms + ?5 > ?6 LIMIT 1");
    if (!q.ok()) return -1;
    q.B(1, id).B(2, S(row.node)).B(3, S(row.boot)).B(4, S(row.epoch)).B(5, kTransferFinalizeWindowMs).B(6, now);
    const int rc = q.Step();
    return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

} // namespace

Result<std::unique_ptr<SqliteGameStore>> SqliteGameStore::OpenUncappedForTest(const std::string& path, uint32_t kdfIterations)
{
    auto db = Database::Open(path);
    if (!db) return db.error();
    return std::unique_ptr<SqliteGameStore>(new SqliteGameStore(std::move(db.value()), kdfIterations));
}

std::unique_ptr<SqliteGameStore> SqliteGameStore::FromCapped(std::unique_ptr<Database> db, uint32_t kdfIterations,
                                                             std::unique_ptr<deploy::FileDeployLock> lock)
{
    // Close the handle before releasing its deployment lock on refusal AND exception paths.
    struct CloseBeforeUnlock {
        std::unique_ptr<Database>& database;
        std::unique_ptr<deploy::FileDeployLock>& deployment;
        ~CloseBeforeUnlock() { database.reset(); deployment.reset(); }
    } cleanup{db, lock};
    if (!db) return nullptr;
    // R-07: fail closed unless the handle carries a live CapToken (never adopt an uncapped / poisoned handle).
    if (!db->IsCapped() || db->OwnershipLost()) return nullptr;
    // Schema16 E3: a Legacy store never runs on schema 16 (only OpenProfile(Exp16) does).
    const int v = db->SchemaVersion();
    if (v < 0 || v > kProductionSchemaVersion) return nullptr;
    std::unique_ptr<SqliteGameStore> st(new SqliteGameStore(std::move(db), kdfIterations));
    st->lock_ = std::move(lock);
    return st;
}

std::unique_ptr<SqliteGameStore> SqliteGameStore::OpenProfile(std::unique_ptr<Database> db, store::ExperienceProfile profile,
                                                              uint32_t kdfIterations, std::string& error,
                                                              std::unique_ptr<deploy::FileDeployLock> lock)
{
    error.clear();
    // Close the handle before releasing its deployment lock on refusal AND exception paths.
    struct CloseBeforeUnlock {
        std::unique_ptr<Database>& database;
        std::unique_ptr<deploy::FileDeployLock>& deployment;
        ~CloseBeforeUnlock() { database.reset(); deployment.reset(); }
    } cleanup{db, lock};
    if (!db || !db->Handle()) { error = "OpenProfile: no database handle"; return nullptr; }
    if (profile == store::ExperienceProfile::Legacy) {
        // R-07 L1 (S4b): the public Legacy adoption takes only a live capped handle (same rule as FromCapped); the
        // uncapped Legacy store stays reachable only through OpenUncappedForTest (R-07 L2: tests only).
        if (!db->IsCapped() || db->OwnershipLost()) { error = "OpenProfile(Legacy): handle is not capped"; return nullptr; }
        const int v = db->SchemaVersion();
        if (v < 0 || v > kProductionSchemaVersion) { error = "Legacy profile refused on schema " + std::to_string(v); return nullptr; }
    } else if (profile == store::ExperienceProfile::Exp16) {
        if (!store::ValidateExp16Handle(*db, error)) return nullptr;
    } else {
        error = "unknown profile";
        return nullptr;
    }
    std::unique_ptr<SqliteGameStore> st(new SqliteGameStore(std::move(db), kdfIterations));
    st->lock_ = std::move(lock);
    st->profile_ = profile;
    st->chars_.SetExp16Profile(profile == store::ExperienceProfile::Exp16);
    return st;
}

std::unique_ptr<SqliteGameStore> SqliteGameStore::OpenParty17(std::unique_ptr<Database> db, uint32_t kdfIterations,
                                                              std::string& error, std::unique_ptr<deploy::FileDeployLock> lock)
{
    error.clear();
    struct CloseBeforeUnlock {
        std::unique_ptr<Database>& database;
        std::unique_ptr<deploy::FileDeployLock>& deployment;
        ~CloseBeforeUnlock() { database.reset(); deployment.reset(); }
    } cleanup{db, lock};
    if (!db || !db->Handle()) { error = "OpenParty17: no database handle"; return nullptr; }
    if (!store::ValidateParty17Handle(*db, error)) return nullptr;
    std::unique_ptr<SqliteGameStore> st(new SqliteGameStore(std::move(db), kdfIterations));
    st->lock_ = std::move(lock);
    st->profile_ = store::ExperienceProfile::Exp16;
    st->chars_.SetExp16Profile(true);
    return st;
}

Result<GuildId> SqliteGameStore::SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName)
{
    // v15 phase 3 C3a (S7): ONE guarded scope. Called at top level it is the outermost SAVEPOINT and runs the cap
    // guard; called from the fenced overload it nests inside that guarded BEGIN IMMEDIATE. The repos nest their own
    // SAVEPOINTs inside it; any failure rolls back both writes. The former raw SAVEPOINT made the inner scopes non-top
    // and skipped the guard for both writes.
    GuardedSavepoint t(db_->Handle());
    if (!t.begun()) return t.failure();
    auto saved = chars_.Save(rec);
    if (!saved) return saved.error();  // dtor rolls back
    auto created = guilds_.Create(rec.id, guildName);
    if (!created) return created.error();  // dtor rolls back the character save too
    if (!t.Commit()) return Error::Io;
    return created;
}

Result<CharacterId> SqliteGameStore::CreateCharacterAs(AccountId a, const std::string& n, int32_t c, const store::NodeIdentity& creator)
{
    if (!requireRegistration_) return chars_.Create(a, n, c);
    if (!lease::ValidOwner(creator)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);  // registration check and insert in ONE transaction: an unregistered node writes nothing
    if (!t.begun()) return t.failure();
    if (Error e = CheckRegistered(h, creator); e != Error::Ok) return e;
    auto created = chars_.Create(a, n, c);
    if (!created) return created.error();
    if (!t.Commit()) return Error::Io;
    return created;
}

Result<CharacterLease> SqliteGameStore::AcquireCharacterLease(CharacterId id, const store::NodeIdentity& owner, uint32_t ttlMs)
{
    if (id <= 0 || !lease::ValidOwner(owner) || !lease::ValidTtl(ttlMs)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (requireRegistration_)
        if (Error e = CheckRegistered(h, owner); e != Error::Ok) return e;
    const int exists = CharacterExists(h, id);
    if (exists < 0) return Error::Io;
    if (exists == 0) return Error::NotFound;
    lease::Row row;
    int64_t now = 0;
    if (!ReadLease(h, id, row) || !DbNow(h, now)) return Error::Io;
    CharacterLease l;
    l.characterId = id;
    l.owner = owner;
    l.dbNowMs = now;
    // merge: TTL CheckedExpiry (fail closed: clock > 0, ttl bounded, no overflow) AND v15 lease::AddMs (NUM-02)
    if (!persist::expiry::CheckedExpiry(now, ttlMs, persist::kMaxCharacterLeaseTtlMs, l.expiresAtMs)) return Error::Io;
    if (!lease::AddMs(now, int64_t(ttlMs), l.expiresAtMs)) return Error::Io;  // checked: no signed overflow
    lease::Acquire d = lease::DecideAcquire(row, owner, now);
    if (d == lease::Acquire::Held) {
        // A claimed transfer that was never finalized within the window does not block a normal login.
        const int stale = StaleClaimIn(h, id, row, now);
        if (stale < 0) return Error::Io;
        if (stale == 1) d = row.epoch >= lease::kMaxEpoch ? lease::Acquire::Overflow : lease::Acquire::Takeover;
    } else if (d == lease::Acquire::Keep) {
        // Same owner, but the live lease is a claimed transfer's: never Keep (that would reuse the claim's epoch, so
        // the claim's later release would drop this login's lease). Inside the window -> LeaseHeld; past it -> a
        // takeover with epoch + 1 (the old claim fence no longer matches anything).
        const int live = LiveClaimIn(h, id, row, now);
        if (live < 0) return Error::Io;
        if (live == 1) return Error::LeaseHeld;
        const int stale = StaleClaimIn(h, id, row, now);
        if (stale < 0) return Error::Io;
        if (stale == 1) d = row.epoch >= lease::kMaxEpoch ? lease::Acquire::Overflow : lease::Acquire::Takeover;
    }
    switch (d) {
    case lease::Acquire::Held: return Error::LeaseHeld;
    case lease::Acquire::Overflow: return Error::Io;
    case lease::Acquire::Insert: {
        l.epoch = 1;
        Q q(h, "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES(?1,?2,?3,?4,?5)");
        if (!q.ok() || !q.B(1, id).B(2, S(owner.node)).B(3, S(owner.boot)).B(4, S(l.epoch)).B(5, l.expiresAtMs).Done())
            return Error::Io;
        break;
    }
    case lease::Acquire::Keep:
    case lease::Acquire::Takeover: {
        l.epoch = d == lease::Acquire::Keep ? row.epoch : row.epoch + 1;
        // v15 W1 (party end marker, R5.1 s7.1): a Takeover ends the previous binding; Keep never writes the marker.
        Q q(h, d == lease::Acquire::Keep
                   ? "UPDATE character_leases SET owner_node=?2, owner_boot=?3, epoch=?4, expires_db_ms=?5 WHERE character_id=?1"
                   : "UPDATE character_leases SET owner_node=?2, owner_boot=?3, epoch=?4, expires_db_ms=?5, party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN MIN(expires_db_ms, ?6) ELSE party_end_db_ms END WHERE character_id=?1");
        if (d != lease::Acquire::Keep) q.B(6, now);
        if (!q.ok() || !q.B(1, id).B(2, S(owner.node)).B(3, S(owner.boot)).B(4, S(l.epoch)).B(5, l.expiresAtMs).Done() ||
            sqlite3_changes(h) != 1)
            return Error::Io;
        break;
    }
    }
    // Normal login: outstanding handoff tickets of this character can no longer be redeemed (same transaction).
    if (!InvalidateTicketsIn(h, id, now)) return Error::Io;
    {
        int64_t fresh = 0;  // final check: never extend (Keep) a lease that expired during this transaction
        if (!DbNow(h, fresh)) return Error::Io;
        if ((d == lease::Acquire::Keep && row.expiresDbMs <= fresh) || fresh >= l.expiresAtMs)
            return Error::Io;
        l.dbNowMs = fresh;
    }
    if (!t.Commit()) return Error::Io;
    return l;
}

Result<CharacterLease> SqliteGameStore::RenewCharacterLease(const CharacterFence& f, uint32_t ttlMs)
{
    if (!lease::ValidFence(f) || !lease::ValidTtl(ttlMs)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (requireRegistration_)
        if (Error e = CheckRegistered(h, f.owner); e != Error::Ok) return e;
    lease::Row row;
    int64_t now = 0;
    if (!ReadLease(h, f.characterId, row) || !DbNow(h, now)) return Error::Io;
    if (Error e = lease::CheckFence(row, f, now); e != Error::Ok) return e;  // never revives an expired lease
    CharacterLease l;
    l.characterId = f.characterId;
    l.owner = f.owner;
    l.epoch = f.epoch;
    l.dbNowMs = now;
    // merge: TTL CheckedExpiry (fail closed: clock > 0, ttl bounded, no overflow) AND v15 lease::AddMs (NUM-02)
    if (!persist::expiry::CheckedExpiry(now, ttlMs, persist::kMaxCharacterLeaseTtlMs, l.expiresAtMs)) return Error::Io;
    if (!lease::AddMs(now, int64_t(ttlMs), l.expiresAtMs)) return Error::Io;  // checked: no signed overflow
    Q q(h, "UPDATE character_leases SET expires_db_ms=?2 WHERE character_id=?1");
    if (!q.ok() || !q.B(1, f.characterId).B(2, l.expiresAtMs).Done() || sqlite3_changes(h) != 1) return Error::Io;
    int64_t fresh = 0;  // final check: the renewed lease must still be unexpired now (never revive)
    if (!DbNow(h, fresh)) return Error::Io;
    if (Error e = lease::CheckFence(row, f, fresh); e != Error::Ok) return e;
    l.dbNowMs = fresh;
    if (!t.Commit()) return Error::Io;
    return l;
}

Result<Unit> SqliteGameStore::ReleaseCharacterLease(const CharacterFence& f)
{
    if (!lease::ValidFence(f)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    lease::Row row;
    if (!ReadLease(h, f.characterId, row)) return Error::Io;
    if (Error e = lease::CheckRelease(row, f); e != Error::Ok) return e;
    // v15 W1: the release ends the binding (marker set once, DB clock after the write lock).
    Q q(h, "UPDATE character_leases SET party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN MIN(expires_db_ms, CAST(unixepoch('subsec') * 1000 AS INTEGER)) ELSE party_end_db_ms END, expires_db_ms=0 WHERE character_id=?1");
    if (!q.ok() || !q.B(1, f.characterId).Done() || sqlite3_changes(h) != 1) return Error::Io;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::SaveCharacter(const CharacterRecord& rec, const CharacterFence& f)
{
    TakeOp();
    if (!rules::ValidRecord(rec) || !lease::ValidFence(f) || rec.id != f.characterId) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    auto saved = chars_.Save(rec);  // nested SAVEPOINT: data_version (StaleSnapshot) check + write
    if (!saved) return saved.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;  // dtor rolls back
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::TransferCharacterMap(const CharacterRecord& rec, const CharacterFence& f, uint32_t targetMap,
                                                   float x, float y)
{
    return TransferIn(rec, f, targetMap, x, y, nullptr);
}

Result<Unit> SqliteGameStore::IssueTransferTicket(const CharacterRecord& rec, const CharacterFence& f, const TransferTicketIssue& t)
{
    return TransferIn(rec, f, t.destination.map, t.x, t.y, &t);
}

Result<Unit> SqliteGameStore::TransferIn(const CharacterRecord& rec, const CharacterFence& f, uint32_t targetMap, float x,
                                         float y, const TransferTicketIssue* ticket)
{
    TakeOp();
    if (!rules::ValidRecord(rec) || !lease::ValidFence(f) || rec.id != f.characterId || !ValidTransferTarget(targetMap, x, y))
        return Error::InvalidInput;
    if (ticket && (!ValidDestination(ticket->destination) || ticket->ttlMs < 1 || ticket->ttlMs > kMaxTransferTicketTtlMs ||
                   AllZero(ticket->transferId) || AllZero(ticket->ticketHash)))
        return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);  // BEGIN IMMEDIATE: the write lock covers the character and lease rows until COMMIT
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (ticket) {
        Q e(h, "SELECT 1 FROM transfer_tickets WHERE transfer_id=?1");
        if (!e.ok()) return Error::Io;
        e.Bl(1, ticket->transferId.data(), kTransferIdBytes);
        const int rc = e.Step();
        if (rc == SQLITE_ROW) return Error::OpConflict;  // transfer ids are immutable: never reused by another op
        if (rc != SQLITE_DONE) return Error::Io;
    }
    {
        Q m(h, "SELECT map_id FROM characters WHERE id=?1");
        if (!m.ok()) return Error::Io;
        m.B(1, f.characterId);
        if (m.Step() != SQLITE_ROW) return Error::Io;
        if (uint64_t(m.I(0)) == targetMap) return Error::InvalidInput;  // not a transfer
    }
    if (f.epoch >= lease::kMaxEpoch) return Error::Io;  // release could not bump the epoch
    CharacterRecord moved = rec;
    moved.mapId = int32_t(targetMap);
    moved.x = x;
    moved.y = y;
    auto saved = chars_.Save(moved);  // nested SAVEPOINT: data_version (StaleSnapshot) check + full write
    if (!saved) return saved.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (ticket) {
        // Ticket row in the same transaction: resulting data_version, DB-clock expiry, hash only (never the secret).
        int64_t now = 0;
        if (!DbNow(h, now)) return Error::Io;
        int64_t tixExp = 0;  // merge: TTL CheckedExpiry (fail closed) AND v15 lease::AddMs (NUM-02), refused before the insert
        if (!persist::expiry::CheckedExpiry(now, ticket->ttlMs, kMaxTransferTicketTtlMs, tixExp)) return Error::Io;
        if (!lease::AddMs(now, int64_t(ticket->ttlMs), tixExp)) return Error::Io;
        Q ins(h, "INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                 " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                 " issued_db_ms, expires_db_ms, state) SELECT ?1, id, account_id, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10,"
                 " data_version, ?11, ?12, ?13, 0 FROM characters WHERE id=?2");
        if (!ins.ok()) return Error::Io;
        ins.Bl(1, ticket->transferId.data(), kTransferIdBytes).B(2, f.characterId).B(3, S(curOp_.opId))
            .B(4, S(curOp_.fingerprint)).B(5, S(f.owner.node)).B(6, S(f.owner.boot)).B(7, S(f.epoch))
            .B(8, S(ticket->destination.world)).B(9, int64_t(ticket->destination.map)).B(10, S(ticket->destination.region))
            .Bl(11, ticket->ticketHash.data(), kTransferHashBytes).B(12, now).B(13, tixExp);
        if (!ins.Done() || sqlite3_changes(h) != 1) return Error::Io;
    }
    // Final fresh-clock recheck BEFORE the release (the release clears the owner, so the fence cannot match after
    // it); the write lock is held throughout, so nothing changes between this check and the release.
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;
    Q rel(h, "UPDATE character_leases SET party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN MIN(expires_db_ms, CAST(unixepoch('subsec') * 1000 AS INTEGER)) ELSE party_end_db_ms END, owner_node=0, owner_boot=0, epoch=epoch+1,"
             " expires_db_ms=0 WHERE character_id=?1 AND epoch=?2");  // v15 W1
    if (!rel.ok() || !rel.B(1, f.characterId).B(2, S(f.epoch)).Done() || sqlite3_changes(h) != 1) return Error::Io;
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<GuildId> SqliteGameStore::SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName,
                                                             const CharacterFence& f)
{
    TakeOp();
    if (!rules::ValidRecord(rec) || !lease::ValidFence(f) || rec.id != f.characterId) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return GuildId(op.value); }  // already applied: nothing written (dtor rolls back)
    auto created = SaveCharacterAndCreateGuild(rec, guildName);  // nested SAVEPOINTs, all or nothing
    if (!created) return created.error();
    if (Error e = OpRecordIn(h, f, curOp_, created.value(), op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;  // dtor rolls back
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return created;
}

Result<Unit> SqliteGameStore::AddGuildMember(GuildId g, CharacterId m, size_t max, const CharacterFence& f)
{
    TakeOp();
    if (!lease::ValidFence(f) || m != f.characterId) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    auto r = guilds_.AddMember(g, m, max);  // nested SAVEPOINT
    if (!r) return r.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::JoinGuildViaInvite(GuildId g, CharacterId m, CharacterId inviter, size_t max,
                                                 const CharacterFence& f)
{
    TakeOp();
    if (!lease::ValidFence(f) || m != f.characterId) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);  // BEGIN IMMEDIATE: inviter rank, capacity and membership checks hold the write lock
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    auto r = guilds_.AddMemberByInvite(g, m, inviter, max);  // nested SAVEPOINT, same transaction
    if (!r) return r.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::RemoveGuildMember(GuildId g, CharacterId m, const CharacterFence& f)
{
    TakeOp();
    if (!lease::ValidFence(f) || m != f.characterId) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::NotInGuild : e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    auto r = guilds_.RemoveMember(g, m);
    if (!r) return r.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

namespace {

// Inside the guild-serialized transaction: Ok iff `actor` is the CURRENT durable leader of guild g
// (guilds.leader_id == actor AND its guild_members rank is Leader). Unknown guild -> NotFound; otherwise NotAuthorized.
Error GuildLeaderActorIn(sqlite3* h, GuildId g, CharacterId actor)
{
    Q q(h, "SELECT leader_id, COALESCE((SELECT rank FROM guild_members WHERE guild_id = ?1 AND character_id = ?2), -1)"
           " FROM guilds WHERE id = ?1");
    if (!q.ok()) return Error::Io;
    q.B(1, g).B(2, actor);
    int rc = q.Step();
    if (rc == SQLITE_DONE) return Error::NotFound;
    if (rc != SQLITE_ROW) return Error::Io;
    if (q.I(0) != actor || q.I(1) != int64_t(GuildRank::Leader)) return Error::NotAuthorized;
    return Error::Ok;
}

} // namespace

Result<Unit> SqliteGameStore::SetGuildRank(GuildId g, CharacterId m, GuildRank r, const CharacterFence& f)
{
    TakeOp();
    if (!lease::ValidFence(f)) return Error::InvalidInput;
    if (r != GuildRank::Member && r != GuildRank::Officer) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    // Actor: characters -> character_leases, then the guild rows (nested SAVEPOINT). BEGIN IMMEDIATE holds the write
    // lock, so the actor authorization below and the rank write are serialized with every other guild change.
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (Error e = GuildLeaderActorIn(h, g, f.characterId); e != Error::Ok) return e;  // leader only
    if (m == f.characterId) return Error::NotAuthorized;  // the leader cannot change its own rank
    auto res = guilds_.SetRank(g, m, r);
    if (!res) return res.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;  // dtor rolls back
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::TransferGuildLeader(GuildId g, CharacterId m, const CharacterFence& f)
{
    TakeOp();
    if (!lease::ValidFence(f)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    if (Error e = GuildLeaderActorIn(h, g, f.characterId); e != Error::Ok) return e;  // current durable leader only
    auto res = guilds_.TransferLeader(g, m);
    if (!res) return res.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;  // dtor rolls back
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::KickGuildMember(GuildId g, CharacterId target, const CharacterFence& f)
{
    TakeOp();
    if (!lease::ValidFence(f)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);  // BEGIN IMMEDIATE: write lock held, so the rank check and the delete are serialized
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::ForeignKey : e;
    OpApplied op;
    bool replay = false;
    if (Error e = OpLookupIn(h, f, curOp_, op, replay); e != Error::Ok) return e;
    if (replay) { lastOp_ = op; return Unit{}; }  // already applied: nothing written (dtor rolls back)
    Q q(h, "SELECT COALESCE((SELECT rank FROM guild_members WHERE guild_id = ?1 AND character_id = ?2), -1),"
           " COALESCE((SELECT rank FROM guild_members WHERE guild_id = ?1 AND character_id = ?3), -1)"
           " FROM guilds WHERE id = ?1");
    if (!q.ok()) return Error::Io;
    q.B(1, g).B(2, f.characterId).B(3, target);
    int rc = q.Step();
    if (rc == SQLITE_DONE) return Error::NotFound;
    if (rc != SQLITE_ROW) return Error::Io;
    if (Error e = GuildKickDecision(int(q.I(0)), int(q.I(1)), target == f.characterId); e != Error::Ok) return e;
    auto res = guilds_.RemoveMember(g, target);  // nested SAVEPOINT; target is never the leader here
    if (!res) return res.error();
    if (Error e = OpRecordIn(h, f, curOp_, 0, op); e != Error::Ok) return e;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;  // dtor rolls back
    if (!t.Commit()) return Error::Io;
    lastOp_ = op;
    if (DropReplyForTest()) return Error::Io;
    return Unit{};
}

Result<CharacterIdLookup> SqliteGameStore::LookupCharacterIdByName(const std::string& name)
{
    if (!rules::ValidCharacterName(name)) return Error::InvalidInput;
    // characters.name is UNIQUE COLLATE NOCASE: '=' uses the column collation (and its index), the same
    // case-insensitive rule that makes CreateCharacter report NameTaken.
    ReadTx t(db_->Handle());  // v15 phase 3 C3a (S8): guarded read scope
    if (!t.begun()) return t.failure();
    Q q(db_->Handle(), "SELECT id FROM characters WHERE name = ?1");
    if (!q.ok()) return Error::Io;
    q.T(1, name);
    const int rc = q.Step();
    CharacterIdLookup out;
    if (rc == SQLITE_ROW) {
        out.found = true;
        out.characterId = q.I(0);
        return out;
    }
    if (rc != SQLITE_DONE) return Error::Io;
    return out;
}

Result<std::vector<CharacterNameEntry>> SqliteGameStore::LookupCharacterNames(const std::vector<CharacterId>& ids)
{
    if (ids.size() > kMaxCharacterNameLookup) return Error::InvalidInput;
    for (CharacterId id : ids)
        if (id <= 0) return Error::InvalidInput;
    std::vector<CharacterNameEntry> out;
    if (ids.empty()) return out;
    std::string sql = "SELECT id, name FROM characters WHERE id IN (";
    for (size_t i = 0; i < ids.size(); i++) sql += i ? ",?" : "?";
    sql += ") ORDER BY id";
    ReadTx t(db_->Handle());  // v15 phase 3 C3a (S9): guarded read scope
    if (!t.begun()) return t.failure();
    Q q(db_->Handle(), sql.c_str());
    if (!q.ok()) return Error::Io;
    for (size_t i = 0; i < ids.size(); i++) q.B(int(i + 1), ids[i]);  // IN() ignores duplicates
    int rc;
    while ((rc = q.Step()) == SQLITE_ROW) out.push_back({q.I(0), q.Text(1)});
    if (rc != SQLITE_DONE) return Error::Io;
    return out;
}

// One query over the character's ring (<= kAppliedOpsPerCharacter rows via the primary key prefix).
Result<AppliedOpLookup> SqliteGameStore::LookupAppliedOp(CharacterId characterId, uint64_t opId)
{
    if (characterId <= 0 || opId == 0) return Error::InvalidInput;
    ReadTx t(db_->Handle());  // v15 phase 3 C3a (S10): guarded read scope
    if (!t.begun()) return t.failure();
    Q q(db_->Handle(), "SELECT COUNT(*), COALESCE(SUM(CASE WHEN op_id=?2 THEN 1 ELSE 0 END), 0), COALESCE(MAX(CASE WHEN op_id=?2 THEN fingerprint END), 0) FROM character_applied_ops WHERE character_id=?1");
    if (!q.ok()) return Error::Io;
    q.B(1, characterId).B(2, S(opId));
    if (q.Step() != SQLITE_ROW) return Error::Io;
    AppliedOpLookup out;
    out.ringSize = int(q.I(0));
    out.found = q.I(1) != 0;
    if (out.found) out.fingerprint = U(q.I(2));
    return out;
}

// ---------------- map-transfer handoff tickets (schema v12) ----------------

Result<TransferReceipt> SqliteGameStore::LookupTransferReceipt(const TransferId& transferId)
{
    if (AllZero(transferId)) return Error::InvalidInput;
    ReadTx t(db_->Handle());  // v15 phase 3 C3a (S11): guarded read scope
    if (!t.begun()) return t.failure();
    Q q(db_->Handle(), "SELECT character_id, account_id, op_id, fingerprint, dest_world, dest_map, dest_region,"
                       " result_data_version, expires_db_ms, state FROM transfer_tickets WHERE transfer_id=?1");
    if (!q.ok()) return Error::Io;
    q.Bl(1, transferId.data(), kTransferIdBytes);
    const int rc = q.Step();
    TransferReceipt out;
    if (rc == SQLITE_DONE) return out;
    if (rc != SQLITE_ROW) return Error::Io;
    out.found = true;
    out.characterId = q.I(0);
    out.account = q.I(1);
    out.opId = U(q.I(2));
    out.fingerprint = U(q.I(3));
    out.destination = {U(q.I(4)), uint32_t(q.I(5)), U(q.I(6))};
    out.resultDataVersion = q.I(7);
    out.expiresDbMs = q.I(8);
    out.state = TransferState(q.I(9));
    return out;
}

Result<TransferClaimResult> SqliteGameStore::ClaimTransferTicket(const TransferClaim& c, const store::NodeIdentity& owner,
                                                                 uint32_t leaseTtlMs)
{
    if (!lease::ValidOwner(owner) || !lease::ValidTtl(leaseTtlMs) || !ValidDestination(c.destination) ||
        AllZero(c.clientAttempt))
        return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);  // one writer: character, lease and ticket rows are judged and changed together
    if (!t.begun()) return t.failure();
    if (requireRegistration_)
        if (Error e = CheckRegistered(h, owner); e != Error::Ok) return e;
    TransferClaimResult out;
    TransferDestination dest;
    int64_t resultVersion = 0, expires = 0, state = 0;
    TransferAttempt claimAttempt{};
    bool hasAttempt = false;
    uint64_t claimNode = 0, claimBoot = 0, claimEpoch = 0;
    {
        Q q(h, "SELECT transfer_id, character_id, account_id, dest_world, dest_map, dest_region, result_data_version,"
               " expires_db_ms, state, claim_attempt, claim_node, claim_boot, claim_epoch FROM transfer_tickets"
               " WHERE ticket_hash=?1");
        if (!q.ok()) return Error::Io;
        q.Bl(1, c.ticketHash.data(), kTransferHashBytes);
        const int rc = q.Step();
        if (rc == SQLITE_DONE) return Error::TicketInvalid;
        if (rc != SQLITE_ROW || !q.Blob(0, out.transferId)) return Error::Io;
        out.characterId = q.I(1);
        out.account = q.I(2);
        dest = {U(q.I(3)), uint32_t(q.I(4)), U(q.I(5))};
        resultVersion = q.I(6);
        expires = q.I(7);
        state = q.I(8);
        hasAttempt = q.Blob(9, claimAttempt);
        claimNode = U(q.I(10)); claimBoot = U(q.I(11)); claimEpoch = U(q.I(12));
    }
    if (!(dest == c.destination)) return Error::TicketInvalid;
    int64_t mapId = 0, dataVersion = 0;
    AccountId charAccount = 0;
    {
        Q ch(h, "SELECT map_id, data_version, account_id FROM characters WHERE id=?1");
        if (!ch.ok()) return Error::Io;
        ch.B(1, out.characterId);
        const int rc = ch.Step();
        if (rc == SQLITE_DONE) return Error::TicketInvalid;
        if (rc != SQLITE_ROW) return Error::Io;
        mapId = ch.I(0); dataVersion = ch.I(1); charAccount = ch.I(2);
    }
    lease::Row row;
    int64_t now = 0;
    if (!ReadLease(h, out.characterId, row) || !DbNow(h, now)) return Error::Io;
    if (state == int64_t(TransferState::Invalidated)) return Error::TicketInvalid;
    if (state == int64_t(TransferState::Finalized)) return Error::TicketConsumed;
    if (state == int64_t(TransferState::Claimed)) {
        // Idempotent per client attempt: the same attempt gets its claim back while that lease is still live.
        if (!hasAttempt || claimAttempt != c.clientAttempt) return Error::TicketConsumed;
        if (!row.exists || row.node != claimNode || row.boot != claimBoot || row.epoch != claimEpoch ||
            row.expiresDbMs <= now || claimNode != owner.node || claimBoot != owner.boot)
            return Error::TicketConsumed;
        out.lease.characterId = out.characterId;
        out.lease.owner = owner;
        out.lease.epoch = row.epoch;
        out.lease.expiresAtMs = row.expiresDbMs;
        out.lease.dbNowMs = now;
        out.alreadyClaimed = true;
        return out;  // nothing written (dtor rolls back)
    }
    if (state != int64_t(TransferState::Issued)) return Error::Io;
    if (now >= expires) return Error::TicketExpired;
    if (uint64_t(mapId) != dest.map || dataVersion != resultVersion || charAccount != out.account) return Error::TicketInvalid;
    if (row.exists && row.expiresDbMs > now) return Error::LeaseHeld;  // exclusive: never Keep, even for owner itself
    if (row.exists && row.epoch >= lease::kMaxEpoch) return Error::Io;
    out.lease.characterId = out.characterId;
    out.lease.owner = owner;
    out.lease.epoch = row.exists ? row.epoch + 1 : 1;
    // merge: TTL CheckedExpiry (fail closed) AND v15 lease::AddMs (NUM-02) for the claim lease; finalize_by stays lease::AddMs
    if (!persist::expiry::CheckedExpiry(now, leaseTtlMs, persist::kMaxCharacterLeaseTtlMs, out.lease.expiresAtMs))
        return Error::Io;
    if (!lease::AddMs(now, int64_t(leaseTtlMs), out.lease.expiresAtMs)) return Error::Io;  // checked: no signed overflow
    int64_t finalizeBy = 0;
    if (!lease::AddMs(now, int64_t(kTransferFinalizeWindowMs), finalizeBy)) return Error::Io;
    {
        Q w(h, row.exists ? "UPDATE character_leases SET owner_node=?2, owner_boot=?3, epoch=?4, expires_db_ms=?5, party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN MIN(expires_db_ms, ?6) ELSE party_end_db_ms END WHERE character_id=?1"
                          : "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES(?1,?2,?3,?4,?5)");
        if (!w.ok() || !w.B(1, out.characterId).B(2, S(owner.node)).B(3, S(owner.boot)).B(4, S(out.lease.epoch))
                           .B(5, out.lease.expiresAtMs).B(6, now).Done() || sqlite3_changes(h) != 1)
            return Error::Io;
    }
    {
        Q u(h, "UPDATE transfer_tickets SET state=1, claim_attempt=?2, claim_node=?3, claim_boot=?4, claim_epoch=?5,"
               " claimed_db_ms=?6, finalize_by_db_ms=?7 WHERE transfer_id=?1 AND state=0");  // v15: hard finalize deadline
        if (!u.ok()) return Error::Io;
        u.Bl(1, out.transferId.data(), kTransferIdBytes).Bl(2, c.clientAttempt.data(), kTransferAttemptBytes)
            .B(3, S(owner.node)).B(4, S(owner.boot)).B(5, S(out.lease.epoch)).B(6, now).B(7, finalizeBy);
        if (!u.Done() || sqlite3_changes(h) != 1) return Error::Io;
    }
    int64_t fresh = 0;  // final check: the granted lease must still be unexpired
    if (!DbNow(h, fresh) || fresh >= out.lease.expiresAtMs) return Error::Io;
    out.lease.dbNowMs = fresh;
    if (!t.Commit()) return Error::Io;
    return out;
}

Result<Unit> SqliteGameStore::FinalizeTransferClaim(const TransferId& transferId, const TransferAttempt& clientAttempt,
                                                    const CharacterFence& f)
{
    if (!lease::ValidFence(f) || AllZero(transferId) || AllZero(clientAttempt)) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    if (Error e = CheckFenceIn(h, f); e != Error::Ok) return e == Error::NotFound ? Error::TicketInvalid : e;
    Q q(h, "SELECT character_id, state, claim_attempt, claim_node, claim_boot, claim_epoch FROM transfer_tickets"
           " WHERE transfer_id=?1");
    if (!q.ok()) return Error::Io;
    q.Bl(1, transferId.data(), kTransferIdBytes);
    const int rc = q.Step();
    if (rc == SQLITE_DONE) return Error::TicketInvalid;
    if (rc != SQLITE_ROW) return Error::Io;
    TransferAttempt attempt{};
    const bool hasAttempt = q.Blob(2, attempt);
    const int64_t state = q.I(1);
    if (q.I(0) != f.characterId || state == int64_t(TransferState::Invalidated) || state == int64_t(TransferState::Issued))
        return Error::TicketInvalid;
    if (!hasAttempt || attempt != clientAttempt) return Error::TicketConsumed;
    if (U(q.I(3)) != f.owner.node || U(q.I(4)) != f.owner.boot || U(q.I(5)) != f.epoch) return Error::TicketInvalid;
    if (state == int64_t(TransferState::Finalized)) return Unit{};  // idempotent (dtor rolls back)
    int64_t now = 0;
    if (!DbNow(h, now)) return Error::Io;
    Q u(h, "UPDATE transfer_tickets SET state=2, ended_db_ms=?2 WHERE transfer_id=?1 AND state=1");
    if (!u.ok()) return Error::Io;
    u.Bl(1, transferId.data(), kTransferIdBytes).B(2, now);
    if (!u.Done() || sqlite3_changes(h) != 1) return Error::Io;
    if (Error e = RecheckFenceIn(h, f); e != Error::Ok) return e;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

Result<size_t> SqliteGameStore::PurgeTransferTickets(size_t limit)
{
    if (limit < 1 || limit > kMaxTransferPurgeBatch) return Error::InvalidInput;
    sqlite3* h = db_->Handle();
    ImmediateTx t(h);
    if (!t.begun()) return t.failure();
    int64_t now = 0;
    if (!DbNow(h, now)) return Error::Io;
    Q d(h, "DELETE FROM transfer_tickets WHERE transfer_id IN (SELECT transfer_id FROM transfer_tickets"
           " WHERE expires_db_ms <= ?1 ORDER BY expires_db_ms LIMIT ?2)");
    if (!d.ok() || !d.B(1, now - kTransferTicketRetentionMs).B(2, int64_t(limit)).Done()) return Error::Io;
    const size_t n = size_t(sqlite3_changes(h));
    if (!t.Commit()) return Error::Io;
    return n;
}


// ---- GM extension (GameStore.h). Explicit provisioning only; Open never creates these tables. ----
namespace {
// 1 = extension present at kGmExtensionVersion, 0 = absent, -1 = partial / other version, -2 = read error.
int SqliteGmExtensionState(sqlite3* db)
{
    Q t(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN ('gm_extension', 'gm_accounts')");
    if (!t.ok() || t.Step() != SQLITE_ROW) return -2;
    const int64_t n = t.I(0);
    if (n == 0) return 0;
    if (n != 2) return -1;
    Q v(db, "SELECT version FROM gm_extension WHERE id = 1");
    if (!v.ok()) return -2;
    const int rc = v.Step();
    if (rc != SQLITE_ROW) return rc == SQLITE_DONE ? -1 : -2;
    return v.I(0) == kGmExtensionVersion ? 1 : -1;
}
}  // namespace

Result<int> SqliteGameStore::LoadGmLevel(AccountId account)
{
    if (account <= 0) return 0;
    ReadTx t(db_->Handle());  // guarded read scope (v15 C3a)
    if (!t.begun()) return t.failure();
    const int st = SqliteGmExtensionState(db_->Handle());
    if (st == -2) return Error::Io;
    if (st != 1) return 0;
    Q q(db_->Handle(), "SELECT gm_level FROM gm_accounts WHERE account_id = ?1");
    if (!q.ok()) return Error::Io;
    q.B(1, account);
    const int rc = q.Step();
    if (rc == SQLITE_DONE) return 0;
    if (rc != SQLITE_ROW) return Error::Io;
    const int64_t level = q.I(0);
    return (level >= 1 && level <= kMaxGmLevel) ? int(level) : 0;
}

Result<Unit> SqliteGameStore::ProvisionGmExtension()
{
    sqlite3* db = db_->Handle();
    ImmediateTx t(db);  // guarded write scope (v15 C3a); rolls back unless committed
    if (!t.begun()) return t.failure();
    const int st = SqliteGmExtensionState(db);
    if (st == 1) return Unit{};
    if (st != 0) return st == -1 ? Error::InvalidInput : Error::Io;
    const std::string ddl =
        "CREATE TABLE gm_extension (id INTEGER PRIMARY KEY CHECK (id = 1), version INTEGER NOT NULL);"
        "CREATE TABLE gm_accounts ("
        "  account_id INTEGER PRIMARY KEY REFERENCES accounts(id) ON DELETE CASCADE,"
        "  gm_level INTEGER NOT NULL CHECK (gm_level BETWEEN 1 AND " + std::to_string(kMaxGmLevel) + "));"
        "INSERT INTO gm_extension (id, version) VALUES (1, " + std::to_string(kGmExtensionVersion) + ");";
    if (sqlite3_exec(db, ddl.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) return Error::Io;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

Result<Unit> SqliteGameStore::SetGmLevel(AccountId account, int level)
{
    if (account <= 0 || level < 0 || level > kMaxGmLevel) return Error::InvalidInput;
    sqlite3* db = db_->Handle();
    ImmediateTx t(db);
    if (!t.begun()) return t.failure();
    const int st = SqliteGmExtensionState(db);
    if (st != 1) return st == 0 ? Error::NotFound : st == -1 ? Error::InvalidInput : Error::Io;
    {
        Q a(db, "SELECT 1 FROM accounts WHERE id = ?1");
        if (!a.ok()) return Error::Io;
        a.B(1, account);
        const int rc = a.Step();
        if (rc == SQLITE_DONE) return Error::ForeignKey;
        if (rc != SQLITE_ROW) return Error::Io;
    }
    {
        Q w(db, level == 0 ? "DELETE FROM gm_accounts WHERE account_id = ?1"
                           : "INSERT INTO gm_accounts (account_id, gm_level) VALUES (?1, ?2) "
                             "ON CONFLICT(account_id) DO UPDATE SET gm_level = excluded.gm_level");
        if (!w.ok()) return Error::Io;
        w.B(1, account);
        if (level != 0) w.B(2, level);
        if (w.Step() != SQLITE_DONE) return Error::Io;
    }
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

} // namespace mmo::persist
