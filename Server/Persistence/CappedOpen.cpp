// v15 phase 3 C1: SQLite capped opener, per-transaction cap guard, offline migrator/init seam. See CappedOpen.h.
#include "CappedOpen.h"
#include <cctype>
#include "OwnershipLatch.h"
#include "Crypto.h"

#include "sqlite3.h"

#include <atomic>
#include <filesystem>
#include <limits>
#include <set>

namespace mmo::persist {

namespace detail {
const char* MigrationSql(int fromVersion);  // Persistence.cpp
int LatestSchemaVersion();
const char* IdentityDdl();
const char* Exp16CurveSha256();        // Persistence.cpp (pinned in the v16 DDL CHECKs)
const char* Exp16LegacyCurveSha256();
int ProductionProbeNoWrite(const std::string& path, int& version);  // Persistence.cpp (R-07 L2)
}  // namespace detail

namespace {

constexpr const char* kCapKey = "mmo.cap_token";
constexpr int kStrictMinVersion = 3037000;

struct CapState {
    CapToken token;
    bool lost = false;
};

void FreeCapState(void* p) { delete static_cast<CapState*>(p); }

bool Exec(sqlite3* db, const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

class Stmt {
public:
    Stmt(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Stmt() { sqlite3_finalize(s_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    bool valid() const { return s_ != nullptr; }
    int Step() { return s_ ? sqlite3_step(s_) : SQLITE_ERROR; }
    int64_t Int(int c) const { return sqlite3_column_int64(s_, c); }
    int Type(int c) const { return sqlite3_column_type(s_, c); }
    std::string Text(int c) const
    {
        auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
    void Bind(int i, const std::string& v) { sqlite3_bind_text(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT); }
    void Bind(int i, int64_t v) { sqlite3_bind_int64(s_, i, v); }
    sqlite3_stmt* get() const { return s_; }

private:
    sqlite3_stmt* s_ = nullptr;
};

// Rolls back unless committed; top level only.
class ImmediateTx {
public:
    explicit ImmediateTx(sqlite3* db) : db_(db), active_(sqlite3_get_autocommit(db) && Exec(db, "BEGIN IMMEDIATE")) {}
    ~ImmediateTx() { if (active_) Exec(db_, "ROLLBACK"); }
    bool begun() const { return active_; }
    bool Rollback()
    {
#if MMO_EXP16_CLI_MUTANT == 13
        const bool rolledBack = active_;  // mutant: claims the rollback without sending it (the transaction stays open)
#else
        const bool rolledBack = active_ && Exec(db_, "ROLLBACK") && sqlite3_get_autocommit(db_);
#endif
        if (!rolledBack) return false;
        active_ = false;
        return true;
    }
    bool Commit()
    {
        if (!active_ || !Exec(db_, "COMMIT")) return false;
        active_ = false;
        return true;
    }

private:
    sqlite3* db_;
    bool active_;
};

// Raw read of the guard values inside the caller's transaction. false = a read failed (I/O, corrupt schema).
struct GuardRead {
    int version = -1;
    bool table = false;
    int rows = 0;
    bool rowValid = false;  // exactly one row, k = 1, TEXT id
    std::string id;
    std::string createdBy;
};

bool ReadGuard(sqlite3* h, GuardRead& g)
{
    {
        Stmt s(h, "PRAGMA user_version");
        if (s.Step() != SQLITE_ROW) return false;
        g.version = int(s.Int(0));
    }
    {
        Stmt s(h, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'mmo_db_identity'");
        if (s.Step() != SQLITE_ROW) return false;
        g.table = s.Int(0) != 0;
    }
    if (!g.table) return true;
    Stmt s(h, "SELECT k, db_instance_id, created_by FROM mmo_db_identity");
    if (!s.valid()) return false;
    int rc;
    while ((rc = s.Step()) == SQLITE_ROW) {
        ++g.rows;
        if (g.rows == 1) {
            g.rowValid = s.Int(0) == 1 && s.Type(1) == SQLITE_TEXT;
            g.id = s.Text(1);
            g.createdBy = s.Text(2);
        }
    }
    if (rc != SQLITE_DONE) return false;
    if (g.rows != 1) g.rowValid = false;
    return true;
}

// Identity verdict (plan R1 §2.5, R2 §7). None = acceptable.
OpenRefusal IdentityVerdict(const DbIdentity& want, const GuardRead& g)
{
    if (want.legacy) return g.rows == 0 ? OpenRefusal::None : OpenRefusal::IdentityMismatch;
    if (g.rows == 0) return OpenRefusal::IdentityMissing;
    if (!g.rowValid || !ValidDbInstanceId(g.id) || g.id != want.id) return OpenRefusal::IdentityMismatch;
    return OpenRefusal::None;
}

OpenRefusal VersionVerdict(DbMode mode, int v)
{
    if (v < 0) return OpenRefusal::Io;
    if (mode == DbMode::V17) {  // schema17: exactly 17 (above the migration list; only MigrateV16ToV17 writes it)
        if (v > kV17Schema) return OpenRefusal::NewerThanBuild;
        if (v < kV17Schema) return OpenRefusal::BelowRequired;
        return OpenRefusal::None;
    }
    if (v > detail::LatestSchemaVersion()) return OpenRefusal::NewerThanBuild;
    if (mode == DbMode::Legacy15) {  // R-07 L2: exactly 15 (the default production schema), never migrated
        if (v > kV15Schema) return OpenRefusal::AboveCap;
        if (v < kV15Schema) return OpenRefusal::BelowRequired;
        return OpenRefusal::None;
    }
    if (mode == DbMode::V1 && v > kV1SchemaCap) return OpenRefusal::AboveCap;
    if (mode == DbMode::V15 && v > kV15Schema) return OpenRefusal::AboveCap;
    if (mode == DbMode::V15 && v < kV15Schema) return OpenRefusal::BelowRequired;
    if (mode == DbMode::V16 && v > kV16Schema) return OpenRefusal::AboveCap;
    if (mode == DbMode::V16 && v < kV16Schema) return OpenRefusal::BelowRequired;
    if (mode != DbMode::V1 && mode != DbMode::V15 && mode != DbMode::V16) return OpenRefusal::Config;  // fail closed
    return OpenRefusal::None;
}

// Schema16 step B: the single approved mmo_exp_profile row (the table CHECKs pin every value; this re-reads them so a
// DB whose profile table was dropped/recreated by hand is still refused). false = a read failed.
bool ReadProfileOk(sqlite3* h, bool& ok)
{
    ok = false;
    {
        Stmt t(h, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'mmo_exp_profile'");
        if (t.Step() != SQLITE_ROW) return false;
        if (t.Int(0) == 0) return true;
    }
    Stmt s(h, "SELECT k, exp_curve_version, max_level, exp_cap, curve_sha256, legacy_max_level, legacy_curve_sha256"
              " FROM mmo_exp_profile");
    if (!s.valid()) return false;
    int rows = 0;
    bool rowOk = false;
    int rc;
    while ((rc = s.Step()) == SQLITE_ROW) {
        if (++rows == 1)
            rowOk = s.Int(0) == 1 && s.Int(1) == kV16Schema && s.Int(2) == ExperienceProgressionRules::ApprovedCubicMaxLevel &&
                    s.Int(3) == (std::numeric_limits<int64_t>::max)() && s.Text(4) == detail::Exp16CurveSha256() &&
                    s.Int(5) == int64_t(Exp16Migration::LegacyMaxLevel) && s.Text(6) == detail::Exp16LegacyCurveSha256();
    }
    if (rc != SQLITE_DONE) return false;
    ok = rows == 1 && rowOk;
    return true;
}

bool LockFor(const std::string& path, const deploy::FileDeployLock& lock, std::string& err)
{
    std::string lp;
    if (deploy::CanonicalLockPath(path, lp, err) != deploy::LockStatus::Acquired) return false;
    if (lp != lock.LockPath()) { err = "deployment lock belongs to another database"; return false; }
    return true;
}

bool FileExists(const std::string& path)
{
    std::error_code ec;
#if defined(_WIN32)
    auto p = std::filesystem::u8path(path);
#else
    std::filesystem::path p(path);
#endif
    return std::filesystem::exists(std::filesystem::symlink_status(p, ec)) || std::filesystem::exists(p, ec);
}

// The single raw sqlite3_open site of this file (capped_open T-inv): `name` is a path, or a file: URI with
// SQLITE_OPEN_URI (C3f read-only immutable verification of a backup).
sqlite3* RawOpenFlags(const std::string& name, int flags)
{
    sqlite3* raw = nullptr;
    if (sqlite3_open_v2(name.c_str(), &raw, flags, nullptr) != SQLITE_OK) {
        sqlite3_close_v2(raw);
        return nullptr;
    }
    return raw;
}

sqlite3* RawOpen(const std::string& path, bool create)
{
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | (create ? SQLITE_OPEN_CREATE : 0);
    sqlite3* raw = RawOpenFlags(path, flags);
    if (!raw) {
        return nullptr;
    }
    sqlite3_busy_timeout(raw, 5000);
    // Connection-local settings only: neither writes the file.
    if (!Exec(raw, "PRAGMA foreign_keys = ON") || !Exec(raw, "PRAGMA synchronous = FULL")) {
        sqlite3_close_v2(raw);
        return nullptr;
    }
    return raw;
}

bool SetWal(sqlite3* raw)
{
    Stmt wal(raw, "PRAGMA journal_mode = WAL");
    return wal.Step() == SQLITE_ROW && wal.Text(0) == "wal";
}

// Applies migrations from..to-1 inside the caller's transaction (no commit).
bool MigrateInTx(sqlite3* h, int from, int to)
{
    for (int v = from; v < to; ++v) {
        const char* sql = detail::MigrationSql(v);
        if (!sql || !Exec(h, sql)) return false;
    }
    std::string bump = "PRAGMA user_version = " + std::to_string(to);
    return from == to || Exec(h, bump.c_str());
}

bool InsertIdentity(sqlite3* h, const std::string& id, const std::string& createdBy)
{
    Stmt s(h, "INSERT INTO mmo_db_identity(k, db_instance_id, created_by) VALUES(1, ?1, ?2)");
    if (!s.valid()) return false;
    s.Bind(1, id);
    s.Bind(2, createdBy);
    return s.Step() == SQLITE_DONE && sqlite3_changes(h) == 1;
}

// ---- schema16 step B helpers ----

// Connection-local; only valid outside a transaction (SQLite ignores it inside one), so it is verified by reading back.
bool SetForeignKeys(sqlite3* h, bool on)
{
    if (!sqlite3_get_autocommit(h)) return false;
    if (!Exec(h, on ? "PRAGMA foreign_keys = ON" : "PRAGMA foreign_keys = OFF")) return false;
    Stmt s(h, "PRAGMA foreign_keys");
    return s.Step() == SQLITE_ROW && s.Int(0) == (on ? 1 : 0);
}

bool ForeignKeyCheckEmpty(sqlite3* h)
{
    Stmt s(h, "PRAGMA foreign_key_check");
    return s.valid() && s.Step() == SQLITE_DONE;
}

bool InsertExpProfile(sqlite3* h, const std::string& migratedBy, const std::string& backupSha256)
{
    Stmt s(h, "INSERT INTO mmo_exp_profile(k, exp_curve_version, max_level, exp_cap, curve_sha256, legacy_max_level,"
              " legacy_curve_sha256, backup_sha256, migrated_by, migrated_db_ms)"
              " VALUES(1, 16, 1000, 9223372036854775807, ?1, 100, ?2, ?3, ?4, CAST(unixepoch('subsec') * 1000 AS INTEGER))");
    if (!s.valid()) return false;
    s.Bind(1, std::string(detail::Exp16CurveSha256()));
    s.Bind(2, std::string(detail::Exp16LegacyCurveSha256()));
    if (backupSha256.empty()) sqlite3_bind_null(s.get(), 3);
    else s.Bind(3, backupSha256);
    s.Bind(4, migratedBy);
    return s.Step() == SQLITE_DONE && sqlite3_changes(h) == 1;
}

void RemoveDbFiles(const std::string& path)
{
    std::error_code ec;
    for (const char* sfx : {"", "-journal", "-wal", "-shm"}) {
#if defined(_WIN32)
        std::filesystem::remove(std::filesystem::u8path(path + sfx), ec);
#else
        std::filesystem::remove(std::filesystem::path(path + sfx), ec);
#endif
    }
}

}  // namespace

// Construction access for Database (private ctor).
class CapOpenAccess {
public:
    static std::unique_ptr<Database> Wrap(sqlite3* raw) { return std::unique_ptr<Database>(new Database(raw)); }
};

bool ValidDbInstanceId(const std::string& id)
{
    if (id.size() < 8 || id.size() > 64) return false;
    for (char c : id) {
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

const char* ToString(OpenRefusal r)
{
    switch (r) {
    case OpenRefusal::None: return "None";
    case OpenRefusal::AboveCap: return "AboveCap";
    case OpenRefusal::BelowRequired: return "BelowRequired";
    case OpenRefusal::NewerThanBuild: return "NewerThanBuild";
    case OpenRefusal::IdentityMissing: return "IdentityMissing";
    case OpenRefusal::IdentityMismatch: return "IdentityMismatch";
    case OpenRefusal::LockBusy: return "LockBusy";
    case OpenRefusal::LockUnsupported: return "LockUnsupported";
    case OpenRefusal::LockLost: return "LockLost";
    case OpenRefusal::OwnershipLost: return "OwnershipLost";
    case OpenRefusal::Io: return "Io";
    case OpenRefusal::Config: return "Config";
    case OpenRefusal::ProfileMismatch: return "ProfileMismatch";
    }
    return "Unknown";
}

// ---------------- per-transaction guard ----------------

namespace detail {

bool CapGuardCheck(sqlite3* h)
{
    auto* st = static_cast<CapState*>(sqlite3_get_clientdata(h, kCapKey));
    if (!st) return true;  // uncapped handle
    if (st->lost) return false;
    GuardRead g;
    if (!ReadGuard(h, g) || VersionVerdict(st->token.mode, g.version) != OpenRefusal::None ||
        (st->token.mode == DbMode::V1 && g.version != kV1SchemaCap) ||
        IdentityVerdict(st->token.identity, g) != OpenRefusal::None) {
        st->lost = true;
        ownership::Trip("sqlite.CapGuardCheck");  // C3c process latch
        return false;
    }
    return true;
}

// Schema16 step D (WorldStore Exp16 open): the cap mode of a handle (false = uncapped) and the approved profile row.
bool CapModeOf(sqlite3* h, DbMode& mode)
{
    auto* st = static_cast<CapState*>(sqlite3_get_clientdata(h, kCapKey));
    if (!st || st->lost) return false;
    mode = st->token.mode;
    return true;
}
bool Exp16ProfileRowOk(sqlite3* h, bool& ok) { return ReadProfileOk(h, ok); }

Exp16CharacterDomainStatus ValidateExp16CharacterDomain(sqlite3* h)
{
    if (!h) return Exp16CharacterDomainStatus::Io;
    Stmt rows(h, "SELECT count(*) FROM characters WHERE exp_curve_version IS NOT 16"
                 " OR typeof(exp_curve_version) != 'integer' OR typeof(level) != 'integer'"
                 " OR level NOT BETWEEN 1 AND 1000 OR typeof(exp) != 'integer' OR exp < 0");
    if (rows.Step() != SQLITE_ROW) return Exp16CharacterDomainStatus::Io;
    return rows.Int(0) == 0 ? Exp16CharacterDomainStatus::Ok : Exp16CharacterDomainStatus::DomainMismatch;
}

// Normalized definitions (type|name|tbl_name|sql, ordered) of every schema object on the v16 contract tables.
bool Exp16ContractDump(sqlite3* h, std::string& out)
{
    out.clear();
    Stmt s(h, "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE tbl_name IN"
              " ('mmo_exp_profile', 'mmo_exp16_migration', 'world_kills', 'characters') ORDER BY type, name");
    if (!s.valid()) return false;
    int rc;
    while ((rc = s.Step()) == SQLITE_ROW) out += s.Text(0) + "|" + s.Text(1) + "|" + s.Text(2) + "|" + s.Text(3) + "\n";
    return rc == SQLITE_DONE;
}

// The same dump of the canonical schema: migrations 0..16 applied to a private in-memory database (computed once).
bool Exp16CanonicalContractDump(std::string& out)
{
    static const std::string cached = [] {
        std::string r;
        sqlite3* m = RawOpenFlags(":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY);
        if (!m) return r;
        bool ok = Exec(m, "BEGIN");
        for (int v = 0; ok && v < kV16Schema; ++v) {
            const char* sql = detail::MigrationSql(v);
            ok = sql && Exec(m, sql);
        }
        if (ok && !Exp16ContractDump(m, r)) r.clear();
        if (!ok) r.clear();
        Exec(m, "ROLLBACK");
        sqlite3_close_v2(m);
        return r;
    }();
    out = cached;
    return !out.empty();
}

// Schema17 DDL (additive: three new tables + immutability triggers; nothing existing changes). Receipts are
// insert-only. CHECKs pin the domains (INT64 by STRICT INTEGER; gold UINT32; applied <= intended).
const char* Party17Ddl()
{
    return "CREATE TABLE mmo_party17 ("
           "  k INTEGER PRIMARY KEY CHECK (k = 1),"
           "  schema_version INTEGER NOT NULL CHECK (schema_version = 17),"
           "  backup_sha256 TEXT CHECK (backup_sha256 IS NULL OR (length(backup_sha256) = 64 AND backup_sha256 NOT GLOB '*[^0-9a-f]*')),"
           "  migrated_by TEXT NOT NULL CHECK (length(migrated_by) BETWEEN 1 AND 200),"
           "  migrated_db_ms INTEGER NOT NULL CHECK (migrated_db_ms > 0)) STRICT;"
           "CREATE TRIGGER mmo_party17_no_insert BEFORE INSERT ON mmo_party17"
           "  WHEN (SELECT count(*) FROM mmo_party17) > 0 BEGIN SELECT RAISE(ABORT, 'party17 marker immutable'); END;"
           "CREATE TRIGGER mmo_party17_no_update BEFORE UPDATE ON mmo_party17"
           "  BEGIN SELECT RAISE(ABORT, 'party17 marker immutable'); END;"
           "CREATE TRIGGER mmo_party17_no_delete BEFORE DELETE ON mmo_party17"
           "  BEGIN SELECT RAISE(ABORT, 'party17 marker immutable'); END;"
           "CREATE TABLE world_kill_party ("
           "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL, generation INTEGER NOT NULL,"
           "  award_mode INTEGER NOT NULL CHECK (award_mode = 1),"
           "  party_id INTEGER NOT NULL CHECK (party_id = 0),"
           "  party_generation INTEGER NOT NULL CHECK (party_generation = 0),"
           "  eligible_n INTEGER NOT NULL CHECK (eligible_n BETWEEN 0 AND 7),"
           "  monster_level INTEGER NOT NULL CHECK (monster_level BETWEEN 1 AND 65535),"
           "  base_exp INTEGER NOT NULL CHECK (base_exp >= 0),"
           "  base_gold INTEGER NOT NULL CHECK (base_gold BETWEEN 0 AND 4294967295),"
           "  participants INTEGER NOT NULL CHECK (participants BETWEEN 1 AND 8),"
           "  PRIMARY KEY (world_id, entity_id, generation)) STRICT;"
           "CREATE TRIGGER world_kill_party_no_update BEFORE UPDATE ON world_kill_party"
           "  BEGIN SELECT RAISE(ABORT, 'party kill receipt immutable'); END;"
           "CREATE TRIGGER world_kill_party_no_delete BEFORE DELETE ON world_kill_party"
           "  BEGIN SELECT RAISE(ABORT, 'party kill receipt immutable'); END;"
           "CREATE TABLE world_kill_awards ("
           "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL, generation INTEGER NOT NULL,"
           "  character_id INTEGER NOT NULL CHECK (character_id > 0),"
           "  role INTEGER NOT NULL CHECK (role IN (1, 2, 3)),"
           "  exp_intended INTEGER NOT NULL CHECK (exp_intended >= 0),"
           "  exp_applied INTEGER NOT NULL CHECK (exp_applied >= 0 AND exp_applied <= exp_intended),"
           "  gold_intended INTEGER NOT NULL CHECK (gold_intended BETWEEN 0 AND 4294967295),"
           "  gold_applied INTEGER NOT NULL CHECK (gold_applied >= 0 AND gold_applied <= gold_intended),"
           "  level_after INTEGER NOT NULL CHECK (level_after BETWEEN 1 AND 1000),"
           "  exp_after INTEGER NOT NULL CHECK (exp_after >= 0),"
           "  gold_after INTEGER NOT NULL CHECK (gold_after BETWEEN 0 AND 4294967295),"
           "  data_version_after INTEGER NOT NULL CHECK (data_version_after > 0),"
           "  CHECK (role = 1 OR exp_intended = 0),"
           "  CHECK (role <> 2 OR gold_intended = 0),"
           "  PRIMARY KEY (world_id, entity_id, generation, character_id)) STRICT;"
           "CREATE TRIGGER world_kill_awards_no_update BEFORE UPDATE ON world_kill_awards"
           "  BEGIN SELECT RAISE(ABORT, 'party award receipt immutable'); END;"
           "CREATE TRIGGER world_kill_awards_no_delete BEFORE DELETE ON world_kill_awards"
           "  BEGIN SELECT RAISE(ABORT, 'party award receipt immutable'); END;";
}

bool Party17ContractDump(sqlite3* h, std::string& out)
{
    out.clear();
    Stmt s(h, "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE tbl_name IN"
              " ('mmo_party17', 'world_kill_party', 'world_kill_awards') ORDER BY type, name");
    if (!s.valid()) return false;
    int rc;
    while ((rc = s.Step()) == SQLITE_ROW) out += s.Text(0) + "|" + s.Text(1) + "|" + s.Text(2) + "|" + s.Text(3) + "\n";
    return rc == SQLITE_DONE;
}

bool Party17CanonicalContractDump(std::string& out)
{
    static const std::string cached = [] {
        std::string r;
        sqlite3* m = RawOpenFlags(":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY);
        if (!m) return r;
        if (!Exec(m, "BEGIN") || !Exec(m, Party17Ddl()) || !Party17ContractDump(m, r)) r.clear();
        Exec(m, "ROLLBACK");
        sqlite3_close_v2(m);
        return r;
    }();
    out = cached;
    return !out.empty();
}

// Exactly one marker row, schema_version 17, a valid 64-hex backup digest, k = 1 (the CHECKs pin the rest).
bool Party17MarkerOk(sqlite3* h, bool& ok)
{
    ok = false;
    {
        Stmt t(h, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'mmo_party17'");
        if (t.Step() != SQLITE_ROW) return false;
        if (t.Int(0) == 0) return true;
    }
    Stmt s(h, "SELECT k, schema_version, length(backup_sha256), typeof(backup_sha256) FROM mmo_party17");
    if (!s.valid()) return false;
    int rows = 0;
    bool rowOk = false;
    int rc;
    while ((rc = s.Step()) == SQLITE_ROW)
        if (++rows == 1) rowOk = s.Int(0) == 1 && s.Int(1) == kV17Schema && s.Int(2) == 64 && s.Text(3) == "text";
    if (rc != SQLITE_DONE) return false;
    ok = rows == 1 && rowOk;
    return true;
}

bool CapOwnershipLost(sqlite3* h)
{
    auto* st = static_cast<CapState*>(sqlite3_get_clientdata(h, kCapKey));
    return st && st->lost;
}

bool CapInstalled(sqlite3* h) { return h && sqlite3_get_clientdata(h, kCapKey) != nullptr; }

}  // namespace detail

bool Database::OwnershipLost() const { return db_ && detail::CapOwnershipLost(db_); }
bool Database::IsCapped() const { return db_ && detail::CapInstalled(db_); }

// ---------------- OpenCapped ----------------

std::unique_ptr<Database> OpenCapped(const std::string& path, const CapPolicy& policy,
                                     const deploy::FileDeployLock& lock, OpenRefusal& why, std::string& detailMsg)
{
    why = OpenRefusal::Config;
    detailMsg.clear();
    if (sqlite3_libversion_number() < kStrictMinVersion) { detailMsg = "SQLite < 3.37 (STRICT)"; return nullptr; }
    if (path.empty() || path == ":memory:" || path.rfind("file:", 0) == 0) { detailMsg = "invalid path"; return nullptr; }
    if (policy.mode != DbMode::V1 && policy.mode != DbMode::V15 && policy.mode != DbMode::V16 && policy.mode != DbMode::V17 &&
        policy.mode != DbMode::Legacy15) {
        detailMsg = "unknown mode";
        return nullptr;
    }
    if (policy.mode == DbMode::V15 && policy.expected.legacy) { detailMsg = "V15 requires an exact db_instance_id"; return nullptr; }
    if (policy.mode == DbMode::V16 && policy.expected.legacy) { detailMsg = "V16 requires an exact db_instance_id"; return nullptr; }
    if (policy.mode == DbMode::V17 && policy.expected.legacy) { detailMsg = "V17 requires an exact db_instance_id"; return nullptr; }
    if (policy.mode == DbMode::Legacy15 && !policy.expected.legacy) { detailMsg = "Legacy15 requires the legacy identity (no row)"; return nullptr; }
    if (!policy.expected.legacy && !ValidDbInstanceId(policy.expected.id)) { detailMsg = "malformed db_instance_id"; return nullptr; }
    if (policy.allowCreate && ((policy.mode != DbMode::V1 && policy.mode != DbMode::Legacy15) || !policy.expected.legacy)) {
        detailMsg = "allowCreate only for V1 / Legacy15 + legacy";
        return nullptr;
    }
    if (!LockFor(path, lock, detailMsg)) return nullptr;

    const bool exists = FileExists(path);
    // R-07 L2: Legacy15 refuses exactly like the default Database::Open, BEFORE sqlite3_open (no hot-journal rollback,
    // no WAL/journal-mode change on a refused file). freshOk: only an absent / 0-byte file may be created at 15.
    bool legacyFresh = false;
    if (policy.mode == DbMode::Legacy15) {
        int pv = -1;
        const int pk = detail::ProductionProbeNoWrite(path, pv);
        if (pk < 0) { why = OpenRefusal::Io; detailMsg = "production probe: corrupt or unreadable database"; return nullptr; }
        if (pk == 1) {
            if (pv == 0) { why = OpenRefusal::Io; detailMsg = "production probe: unversioned non-fresh database"; return nullptr; }
            const OpenRefusal pr = VersionVerdict(DbMode::Legacy15, pv);
            if (pr != OpenRefusal::None) {
                why = pr;
                detailMsg = "production probe: schema " + std::to_string(pv) + ": " + ToString(pr);
                return nullptr;
            }
        } else {
            legacyFresh = true;
            if (!policy.allowCreate) { why = OpenRefusal::IdentityMissing; detailMsg = "database file missing or empty (not created)"; return nullptr; }
        }
    }
    if (!exists && !policy.allowCreate) {
        why = OpenRefusal::IdentityMissing;
        detailMsg = "database file missing (not created)";
        return nullptr;
    }
    sqlite3* raw = RawOpen(path, !exists);
    if (!raw) { why = OpenRefusal::Io; detailMsg = "open failed"; return nullptr; }
    std::unique_ptr<Database> db = CapOpenAccess::Wrap(raw);

    {
        ImmediateTx t(raw);
        if (!t.begun()) { why = OpenRefusal::Io; detailMsg = "BEGIN IMMEDIATE failed"; return nullptr; }
        GuardRead g;
        if (!ReadGuard(raw, g)) { why = OpenRefusal::Io; detailMsg = "guard read failed"; return nullptr; }
        // R-07 L2: a probe-fresh Legacy15 file that is still empty in this IMMEDIATE txn is created at 15 here (same
        // kMigrations DDL as Database::Open). A concurrent creator that won the race leaves 15: then it is just opened.
        if (policy.mode == DbMode::Legacy15 && legacyFresh && g.version == 0) {
            {  // scoped: an unfinalized statement would make the migration's DROP TABLE fail ("table is locked")
                Stmt objs(raw, "SELECT count(*) FROM sqlite_master");
                if (objs.Step() != SQLITE_ROW || objs.Int(0) != 0) { why = OpenRefusal::Io; detailMsg = "fresh file is not empty"; return nullptr; }
            }
            g = GuardRead{};
            if (!MigrateInTx(raw, 0, kV15Schema) || !ReadGuard(raw, g)) {
                why = OpenRefusal::Io; detailMsg = std::string("fresh create at 15 failed: ") + sqlite3_errmsg(raw); return nullptr;
            }
        }
        OpenRefusal r = VersionVerdict(policy.mode, g.version);
        if (r == OpenRefusal::None) r = IdentityVerdict(policy.expected, g);
        if (r != OpenRefusal::None) {
            why = r;
            detailMsg = "schema " + std::to_string(g.version) + ": " + ToString(r);
            return nullptr;  // ~ImmediateTx rolls back; nothing was written
        }
        if (policy.mode == DbMode::V16 || policy.mode == DbMode::V17) {
            bool profileOk = false;
            if (!ReadProfileOk(raw, profileOk)) { why = OpenRefusal::Io; detailMsg = "profile read failed"; return nullptr; }
            if (!profileOk) { why = OpenRefusal::ProfileMismatch; detailMsg = "mmo_exp_profile missing or not approved"; return nullptr; }
            // Validate before SetWal can persist a journal-mode/header change on a refused database.
            std::string actual, canonical;
            if (!detail::Exp16ContractDump(raw, actual) || !detail::Exp16CanonicalContractDump(canonical)) {
                why = OpenRefusal::Io; detailMsg = "v16 contract read failed"; return nullptr;
            }
            if (actual != canonical) {
                why = OpenRefusal::ProfileMismatch; detailMsg = "v16 contract differs from approved schema"; return nullptr;
            }
            const auto domain = detail::ValidateExp16CharacterDomain(raw);
            if (domain == detail::Exp16CharacterDomainStatus::Io) {
                why = OpenRefusal::Io; detailMsg = "v16 character validation failed"; return nullptr;
            }
            if (domain != detail::Exp16CharacterDomainStatus::Ok) {
                why = OpenRefusal::ProfileMismatch; detailMsg = "characters outside approved v16 domain"; return nullptr;
            }
        }
        if (policy.mode == DbMode::V17) {
            bool markerOk = false;
            std::string actual, canonical;
            if (!detail::Party17MarkerOk(raw, markerOk) || !detail::Party17ContractDump(raw, actual) ||
                !detail::Party17CanonicalContractDump(canonical)) {
                why = OpenRefusal::Io; detailMsg = "v17 contract read failed"; return nullptr;
            }
            if (!markerOk || actual != canonical) {
                why = OpenRefusal::ProfileMismatch; detailMsg = "v17 party contract / marker differs from approved schema"; return nullptr;
            }
        }
        if (policy.mode == DbMode::V1 && g.version < kV1SchemaCap) {
            if (!MigrateInTx(raw, g.version, kV1SchemaCap)) { why = OpenRefusal::Io; detailMsg = "migration failed"; return nullptr; }
        }
        if (!t.Commit()) { why = OpenRefusal::Io; detailMsg = "commit failed"; return nullptr; }
    }
    if (!SetWal(raw)) { why = OpenRefusal::Io; detailMsg = "journal_mode=WAL failed"; return nullptr; }
    auto* st = new CapState{CapToken{policy.mode, policy.expected}, false};
    if (sqlite3_set_clientdata(raw, kCapKey, st, FreeCapState) != SQLITE_OK) {
        why = OpenRefusal::Io;
        detailMsg = "install cap token failed";
        return nullptr;
    }
    why = OpenRefusal::None;
    return db;
}

std::unique_ptr<Database> OpenCappedAcquire(const std::string& path, const CapPolicy& policy,
                                            std::unique_ptr<deploy::FileDeployLock>& lockOut, OpenRefusal& why,
                                            std::string& detailMsg)
{
    lockOut.reset();
    deploy::LockStatus ls = deploy::LockStatus::Error;
    auto lock = deploy::AcquireShared(path, ls, detailMsg);
    if (!lock) {
        why = ls == deploy::LockStatus::Busy ? OpenRefusal::LockBusy
            : ls == deploy::LockStatus::Unsupported ? OpenRefusal::LockUnsupported : OpenRefusal::Io;
        return nullptr;
    }
    auto db = OpenCapped(path, policy, *lock, why, detailMsg);
    if (db) lockOut = std::move(lock);
    return db;  // on refusal `lock` is destroyed here (released)
}

// ---------------- offline seam ----------------

namespace offline {

const char* ToString(OfflineStatus s)
{
    switch (s) {
    case OfflineStatus::Ok: return "Ok";
    case OfflineStatus::NotExclusive: return "NotExclusive";
    case OfflineStatus::WrongLock: return "WrongLock";
    case OfflineStatus::Missing: return "Missing";
    case OfflineStatus::Exists: return "Exists";
    case OfflineStatus::WrongVersion: return "WrongVersion";
    case OfflineStatus::AlreadyMigrated: return "AlreadyMigrated";
    case OfflineStatus::IdentityPresent: return "IdentityPresent";
    case OfflineStatus::IdentityMismatch: return "IdentityMismatch";
    case OfflineStatus::InvalidId: return "InvalidId";
    case OfflineStatus::NewerThanBuild: return "NewerThanBuild";
    case OfflineStatus::Io: return "Io";
    case OfflineStatus::HandleMismatch: return "HandleMismatch";
    case OfflineStatus::Exp16Refused: return "Exp16Refused";
    case OfflineStatus::CommittedCleanupFailed: return "CommittedCleanupFailed";
    case OfflineStatus::IdentityTargetMismatch: return "IdentityTargetMismatch";
    case OfflineStatus::ActiveLeases: return "ActiveLeases";
    case OfflineStatus::TransfersInFlight: return "TransfersInFlight";
    case OfflineStatus::ClaimIntegrity: return "ClaimIntegrity";
    }
    return "Unknown";
}

namespace {
OfflineStatus CheckLock(const std::string& path, const deploy::FileDeployLock& lock)
{
    if (lock.Mode() != deploy::LockMode::Exclusive) return OfflineStatus::NotExclusive;
    std::string err;
    if (!LockFor(path, lock, err)) return OfflineStatus::WrongLock;
    return OfflineStatus::Ok;
}

// C1.1: the ACTUAL handle's main file must be the locked resource. Checked before any statement on the handle.
OfflineStatus CheckLockAndHandle(Database& db, const std::string& path, const deploy::FileDeployLock& lock)
{
    OfflineStatus c = CheckLock(path, lock);
    if (c != OfflineStatus::Ok) return c;
    sqlite3* h = db.Handle();
    const char* fn = h ? sqlite3_db_filename(h, "main") : nullptr;
    if (!fn || !*fn) return OfflineStatus::HandleMismatch;  // in-memory / temporary / unnamed database
    const std::string file(fn);
    if (file == ":memory:" || file.rfind("file:", 0) == 0) return OfflineStatus::HandleMismatch;
    std::string handleRes, pathRes, err;
    if (deploy::CanonicalLockPath(file, handleRes, err) != deploy::LockStatus::Acquired) return OfflineStatus::HandleMismatch;
    if (deploy::CanonicalLockPath(path, pathRes, err) != deploy::LockStatus::Acquired) return OfflineStatus::WrongLock;
    if (handleRes != pathRes || handleRes != lock.LockPath()) return OfflineStatus::HandleMismatch;
    return OfflineStatus::Ok;
}
}  // namespace

OfflineStatus OpenOffline(const std::string& path, const deploy::FileDeployLock& lock, std::unique_ptr<Database>& out)
{
    out.reset();
    OfflineStatus c = CheckLock(path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (!FileExists(path)) return OfflineStatus::Missing;
    sqlite3* raw = RawOpen(path, false);
    if (!raw) return OfflineStatus::Io;
    out = CapOpenAccess::Wrap(raw);
    return OfflineStatus::Ok;
}

static OfflineStatus OpenOfflineReadOnlyImpl(const std::string& path, const deploy::FileDeployLock& lock,
                                           std::unique_ptr<Database>& out, bool immutable)
{
    out.reset();
    OfflineStatus c = CheckLock(path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (!FileExists(path)) return OfflineStatus::Missing;
    // Build the URI from the canonical ABSOLUTE path the held lock was verified against (LockPath() minus the lock
    // suffix), never from `path` itself: a relative path prefixed with file:/// would resolve against the root.
    static const std::string kLockSuffix = ".deploy.lock";
    const std::string& lp = lock.LockPath();
    if (lp.size() <= kLockSuffix.size() || lp.compare(lp.size() - kLockSuffix.size(), kLockSuffix.size(), kLockSuffix) != 0)
        return OfflineStatus::WrongLock;
    std::string p = lp.substr(0, lp.size() - kLockSuffix.size());
    for (char& ch : p) if (ch == '\\') ch = '/';
    const bool absPosix = !p.empty() && p[0] == '/';
    const bool absDrive = p.size() >= 3 && std::isalpha(static_cast<unsigned char>(p[0])) && p[1] == ':' && p[2] == '/';
    if (!absPosix && !absDrive) return OfflineStatus::WrongLock;
    std::string uri = p.size() && p[0] == '/' ? "file://" : "file:///";
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char ch : p) {
        if (std::isalnum(ch) || ch == '/' || ch == '.' || ch == '_' || ch == '-' || ch == ':') uri += char(ch);
        else { uri += '%'; uri += hex[ch >> 4]; uri += hex[ch & 15]; }
    }
    uri += immutable ? "?mode=ro&immutable=1" : "?mode=ro";
    sqlite3* raw = RawOpenFlags(uri, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX);
    if (!raw) return OfflineStatus::Io;
    std::unique_ptr<Database> db = CapOpenAccess::Wrap(raw);
    // The handle must name the same canonical file the lock was verified against (path re-resolved now).
    c = CheckLockAndHandle(*db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    out = std::move(db);
    return OfflineStatus::Ok;
}

OfflineStatus OpenOfflineReadOnlyImmutable(const std::string& path, const deploy::FileDeployLock& lock,
                                           std::unique_ptr<Database>& out)
{
    return OpenOfflineReadOnlyImpl(path, lock, out, true);
}
namespace {
constexpr const char* kMaintenanceReadKey = "mmo.identity.maintenance.read-state";
struct WalReadState {
    bool present = false;
    std::uintmax_t bytes = 0;
    std::filesystem::file_time_type modified{};
};
struct MaintenanceReadGuard { std::string canonicalBase; WalReadState wal; };
void FreeMaintenanceReadGuard(void* pointer) { delete static_cast<MaintenanceReadGuard*>(pointer); }
bool SameWalState(const WalReadState& a, const WalReadState& b)
{
    return a.present == b.present && a.bytes == b.bytes && a.modified == b.modified;
}
bool SidecarStatus(const std::filesystem::path& path, bool& absent, std::filesystem::file_status& status)
{
    std::error_code error;
    status = std::filesystem::symlink_status(path, error);
    absent = status.type() == std::filesystem::file_type::not_found &&
             (!error || error == std::errc::no_such_file_or_directory);
    return absent || !error;
}
bool MaintenanceSidecars(const std::string& base, WalReadState& wal)
{
    wal = WalReadState{};
    bool absent = false;
    std::filesystem::file_status status;
    // A hot or even empty journal cannot safely be ignored by immutable reads.
    if (!SidecarStatus(std::filesystem::u8path(base + "-journal"), absent, status) || !absent) return false;
    const auto path = std::filesystem::u8path(base + "-wal");
    if (!SidecarStatus(path, absent, status)) return false;
    if (absent) return true;
    if (!std::filesystem::is_regular_file(status)) return false;  // symlinks/directories/devices fail closed
    std::error_code sizeError, timeError;
    wal.bytes = std::filesystem::file_size(path, sizeError);
    wal.modified = std::filesystem::last_write_time(path, timeError);
    if (sizeError || timeError) return false;
    wal.present = true;
    return true;
}
bool MaintenanceCanonicalBase(const deploy::FileDeployLock& lock, std::string& base)
{
    static const std::string suffix = ".deploy.lock";
    const auto& resource = lock.LockPath();
    if (resource.size() <= suffix.size() || resource.compare(resource.size() - suffix.size(), suffix.size(), suffix) != 0)
        return false;
    base = resource.substr(0, resource.size() - suffix.size());
    for (char& ch : base) if (ch == '\\') ch = '/';
    return !base.empty() && (base[0] == '/' || (base.size() >= 3 && std::isalpha(static_cast<unsigned char>(base[0])) && base[1] == ':' && base[2] == '/'));
}
}  // namespace

OfflineStatus OpenOfflineReadOnly(const std::string& path, const deploy::FileDeployLock& lock,
                                 std::unique_ptr<Database>& out)
{
    out.reset();
    const auto checked = CheckLock(path, lock);
    if (checked != OfflineStatus::Ok) return checked;
    if (!FileExists(path)) return OfflineStatus::Missing;
    std::string base;
    WalReadState before, after;
    if (!MaintenanceCanonicalBase(lock, base) || !MaintenanceSidecars(base, before)) return OfflineStatus::Io;
    // Plain read-only SQLite WAL open may still create an empty WAL. Only a verified clean main file uses
    // immutable=1; actual nonempty committed WAL is NEVER ignored. All uncooperative writers must be stopped.
    const bool clean = !before.present || before.bytes == 0;
    const auto opened = OpenOfflineReadOnlyImpl(path, lock, out, clean);
    if (opened != OfflineStatus::Ok) return opened;
    if (!MaintenanceSidecars(base, after) || !SameWalState(before, after)) { out.reset(); return OfflineStatus::Io; }
    if (sqlite3_get_clientdata(out->Handle(), kMaintenanceReadKey)) { out.reset(); return OfflineStatus::Io; }
    auto* guard = new MaintenanceReadGuard{base, before};
    // Vendored SQLite3.50.4 clientdata (available since3.44) consumes/destroys guard even on registration OOM.
    // It uses a separate key and never replaces the existing cap token or any other library's clientdata.
    if (sqlite3_set_clientdata(out->Handle(), kMaintenanceReadKey, guard, FreeMaintenanceReadGuard) != SQLITE_OK) {
        out.reset();
        return OfflineStatus::Io;
    }
    return OfflineStatus::Ok;
}

OfflineStatus VerifyOfflineReadOnlySnapshot(Database& db, const std::string& path,
                                          const deploy::FileDeployLock& lock)
{
    const auto checked = CheckLockAndHandle(db, path, lock);
    if (checked != OfflineStatus::Ok) return checked;
    const auto* guard = static_cast<MaintenanceReadGuard*>(sqlite3_get_clientdata(db.Handle(), kMaintenanceReadKey));
    if (!guard) return OfflineStatus::Ok;  // documented skip on a nonadaptive (e.g. writable maintenance) handle
    std::string base;
    WalReadState current;
    if (!MaintenanceCanonicalBase(lock, base) || base != guard->canonicalBase ||
        !MaintenanceSidecars(base, current) || !SameWalState(guard->wal, current)) return OfflineStatus::Io;
    return OfflineStatus::Ok;
}

OfflineStatus ReadState(Database& db, const std::string& path, const deploy::FileDeployLock& lock, DbState& out)
{
    out = DbState{};
    OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    sqlite3* h = db.Handle();
    if (!sqlite3_get_autocommit(h) || !Exec(h, "BEGIN")) return OfflineStatus::Io;
    GuardRead g;
    bool ok = ReadGuard(h, g);
    Exec(h, "ROLLBACK");
    if (!ok) return OfflineStatus::Io;
    out.version = g.version;
    out.identityTable = g.table;
    out.identityRow = g.rows > 0;
    if (out.identityRow) { out.identity = g.id; out.createdBy = g.createdBy; }
    return out.version > detail::LatestSchemaVersion() ? OfflineStatus::NewerThanBuild : OfflineStatus::Ok;
}

namespace {
// Quiescence gate shared by the offline upgrades (15 -> 16 and 16 -> 17). Read-only; the caller owns the IMMEDIATE
// transaction and calls this before any write. No outstanding authority may exist: an active character lease (DB-clock
// expiry still in the future, same clock expression as SqliteGameStore kDbNowSql) or a transfer ticket in flight
// (claimed and unfinalized, or issued and not yet expired). An expired lease / expired issued ticket is allowed. An
// exclusive deploy lock alone does NOT prove this: a lease written before the lock was taken is still authority.
// Returns Ok, Io, ActiveLeases or TransfersInFlight (detail set on a refusal).
OfflineStatus QuiescentInTx(sqlite3* h, std::string& detail)
{
    {
        Stmt ls(h, "SELECT count(*) FROM character_leases WHERE expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER)");
        if (ls.Step() != SQLITE_ROW) return OfflineStatus::Io;
        if (ls.Int(0) != 0) {
            detail = std::to_string(ls.Int(0)) + " active character lease(s) (DB clock); release them or wait for expiry";
            return OfflineStatus::ActiveLeases;
        }
    }
    {
        Stmt tk(h, "SELECT count(*) FROM transfer_tickets WHERE state = 1"
                   " OR (state = 0 AND expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER))");
        if (tk.Step() != SQLITE_ROW) return OfflineStatus::Io;
        if (tk.Int(0) != 0) {
            detail = std::to_string(tk.Int(0)) + " transfer ticket(s) in flight (issued and unexpired, or claimed)";
            return OfflineStatus::TransfersInFlight;
        }
    }
    return OfflineStatus::Ok;
}

// Only SELECT/PRAGMA reads; the caller owns the transaction and the maintenance lock/handle checks.
OfflineStatus VerifyExp16InTx(sqlite3* h)
{
    if (sqlite3_get_autocommit(h)) return OfflineStatus::Io;
    GuardRead g;
    bool profileOk = false;
    std::string actual, canonical;
    if (!ReadGuard(h, g) || !ReadProfileOk(h, profileOk) ||
        !detail::Exp16ContractDump(h, actual) || !detail::Exp16CanonicalContractDump(canonical)) return OfflineStatus::Io;
#if MMO_EXP16_CLI_MUTANT == 16
    actual = canonical;  // mutant: contract comparison skipped
#endif
    if (g.version != kV16Schema || !profileOk || actual != canonical) return OfflineStatus::WrongVersion;
    const auto domain = detail::ValidateExp16CharacterDomain(h);
    if (domain == detail::Exp16CharacterDomainStatus::Io) return OfflineStatus::Io;
#if MMO_EXP16_CLI_MUTANT == 17
    return OfflineStatus::Ok;  // mutant: characters-on-curve-16 check skipped
#endif
    return domain == detail::Exp16CharacterDomainStatus::Ok ? OfflineStatus::Ok : OfflineStatus::WrongVersion;
}
}  // namespace

OfflineStatus VerifyExp16(Database& db, const std::string& path, const deploy::FileDeployLock& lock)
{
    const OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    sqlite3* h = db.Handle();
    if (!sqlite3_get_autocommit(h) || !Exec(h, "BEGIN")) return OfflineStatus::Io;
    const OfflineStatus result = VerifyExp16InTx(h);
#if MMO_EXP16_CLI_MUTANT != 12  // mutant 12: read transaction left open (no ROLLBACK, autocommit not restored)
    if (!Exec(h, "ROLLBACK") || !sqlite3_get_autocommit(h)) return OfflineStatus::Io;
#endif
    return result;
}

namespace {
bool IdentityV15ContractDump(sqlite3* h, std::string& out)
{
    out.clear();
    Stmt rows(h, "SELECT type, name, tbl_name, sql FROM sqlite_schema WHERE tbl_name IN"
                 " ('mmo_db_identity','character_leases','transfer_tickets') AND sql IS NOT NULL ORDER BY type,name");
    int rc;
    while ((rc = rows.Step()) == SQLITE_ROW) {
        for (int c = 0; c < 4; ++c) { out += rows.Text(c); out += '\x1f'; }
        out += '\n';
    }
    return rc == SQLITE_DONE;
}
bool IdentityV15CanonicalContract(std::string& out)
{
    static const std::string cached = [] {
        std::string result;
        sqlite3* memory = RawOpenFlags(":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_MEMORY);
        if (!memory) return result;
        bool ok = Exec(memory, "BEGIN");
        for (int version = 0; ok && version < kV15Schema; ++version) {
            const char* sql = detail::MigrationSql(version);
            ok = sql && Exec(memory, sql);
        }
        if (!ok || !IdentityV15ContractDump(memory, result)) result.clear();
        Exec(memory, "ROLLBACK");
        sqlite3_close_v2(memory);
        return result;
    }();
    out = cached;
    return !out.empty();
}
}  // namespace

OfflineStatus ValidateIdentityV15InTx(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                                    const std::string& expectedId, IdentityV15Report* report)
{
    if (report) *report = IdentityV15Report{};
    const OfflineStatus checked = CheckLockAndHandle(db, path, lock);
    if (checked != OfflineStatus::Ok) return checked;
    if (!ValidDbInstanceId(expectedId)) return OfflineStatus::InvalidId;
    sqlite3* h = db.Handle();
    if (sqlite3_get_autocommit(h)) return OfflineStatus::Io;  // caller owns the snapshot
    GuardRead guard;
    if (!ReadGuard(h, guard)) return OfflineStatus::Io;
    if (report) {
        report->state.version = guard.version;
        report->state.identityTable = guard.table;
        report->state.identityRow = guard.rows > 0;
        report->state.identity = guard.id;
        report->state.createdBy = guard.createdBy;
    }
    if (guard.version != kV15Schema) return OfflineStatus::WrongVersion;
    std::string actual, canonical;
    if (!IdentityV15ContractDump(h, actual) || !IdentityV15CanonicalContract(canonical)) return OfflineStatus::Io;
    if (actual != canonical) return OfflineStatus::IdentityTargetMismatch;
    if (guard.rows > 1) return OfflineStatus::IdentityMismatch;
    if (guard.rows == 1) {
        Stmt row(h, "SELECT k,db_instance_id,created_by FROM mmo_db_identity");
        if (row.Step() != SQLITE_ROW) return OfflineStatus::Io;
        if (row.Type(0) != SQLITE_INTEGER || row.Int(0) != 1 || row.Type(1) != SQLITE_TEXT ||
            !ValidDbInstanceId(row.Text(1)) || row.Type(2) != SQLITE_TEXT || row.Text(2).empty() ||
            row.Text(1) != expectedId || row.Step() != SQLITE_DONE) return OfflineStatus::IdentityMismatch;
    }
    Stmt leases(h, "SELECT count(*) FROM character_leases WHERE expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER)");
    Stmt tickets(h, "SELECT count(*) FROM transfer_tickets WHERE state=1"
                    " OR (state=0 AND expires_db_ms > CAST(unixepoch('subsec') * 1000 AS INTEGER))");
    if (leases.Step() != SQLITE_ROW || leases.Type(0) != SQLITE_INTEGER || tickets.Step() != SQLITE_ROW ||
        tickets.Type(0) != SQLITE_INTEGER) return OfflineStatus::Io;
    const auto active = leases.Int(0), pending = tickets.Int(0);
    if (report) { report->activeLeases = active; report->transfersInFlight = pending; }
    if (active > 0) return OfflineStatus::ActiveLeases;
    if (pending > 0) return OfflineStatus::TransfersInFlight;
    return guard.rows == 1 ? OfflineStatus::AlreadyMigrated : OfflineStatus::Ok;
}

OfflineStatus WriteIdentity(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                            const std::string& id, const std::string& createdBy, IdentityWritePolicy policy)
{
    OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (!ValidDbInstanceId(id) || createdBy.empty()) return OfflineStatus::InvalidId;
    sqlite3* h = db.Handle();
    ImmediateTx t(h);
    if (!t.begun()) return OfflineStatus::Io;
    if (policy == IdentityWritePolicy::QuiescentExistingV15) {
        const auto status = ValidateIdentityV15InTx(db, path, lock, id);
        if (status != OfflineStatus::Ok) return status;
        // Canonical metadata already exists; strict policy inserts only, never repairs/creates DDL.
        if (!InsertIdentity(h, id, createdBy)) return OfflineStatus::Io;
    } else {
        GuardRead g;
        if (!ReadGuard(h, g)) return OfflineStatus::Io;
        if (g.version > detail::LatestSchemaVersion()) return OfflineStatus::NewerThanBuild;
        if (g.version != kV1SchemaCap && g.version != kV15Schema) return OfflineStatus::WrongVersion;
        if (g.rows > 0) return OfflineStatus::IdentityPresent;
        if (!Exec(h, detail::IdentityDdl()) || !InsertIdentity(h, id, createdBy)) return OfflineStatus::Io;
    }
    return t.Commit() ? OfflineStatus::Ok : OfflineStatus::Io;
}

OfflineStatus MigrateV14ToV15(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                              const std::string& id, const std::string& createdBy)
{
    OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (!ValidDbInstanceId(id) || createdBy.empty()) return OfflineStatus::InvalidId;
    sqlite3* h = db.Handle();
    {
        ImmediateTx t(h);
        if (!t.begun()) return OfflineStatus::Io;
        GuardRead g;
        if (!ReadGuard(h, g)) return OfflineStatus::Io;
        if (g.version > detail::LatestSchemaVersion()) return OfflineStatus::NewerThanBuild;
        if (g.version == kV15Schema) {
            if (g.rows == 1 && g.rowValid && g.id == id) return OfflineStatus::AlreadyMigrated;
            return g.rows == 0 ? OfflineStatus::WrongVersion : OfflineStatus::IdentityMismatch;
        }
        if (g.version != kV1SchemaCap) return OfflineStatus::WrongVersion;
        if (g.rows > 0 && !(g.rows == 1 && g.rowValid && g.id == id)) return OfflineStatus::IdentityMismatch;
        if (!MigrateInTx(h, kV1SchemaCap, kV15Schema)) return OfflineStatus::Io;
        if (g.rows == 0 && !InsertIdentity(h, id, createdBy)) return OfflineStatus::Io;
        if (!t.Commit()) return OfflineStatus::Io;
    }
    Exec(h, "PRAGMA wal_checkpoint(TRUNCATE)");  // best effort; the commit above is already durable
    return OfflineStatus::Ok;
}

OfflineStatus InitFresh(const std::string& path, const deploy::FileDeployLock& lock, int version,
                        const DbIdentity& identity, const std::string& createdBy, std::unique_ptr<Database>& out)
{
    out.reset();
    OfflineStatus c = CheckLock(path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (version != kV1SchemaCap && version != kV15Schema && version != kV16Schema) return OfflineStatus::WrongVersion;
    if (version >= kV15Schema && identity.legacy) return OfflineStatus::InvalidId;
    if (version == kV16Schema && (createdBy.empty() || createdBy.size() > 200)) return OfflineStatus::InvalidId;
    if (!identity.legacy && (!ValidDbInstanceId(identity.id) || createdBy.empty())) return OfflineStatus::InvalidId;
    if (FileExists(path)) return OfflineStatus::Exists;
    sqlite3* raw = RawOpen(path, true);
    if (!raw) return OfflineStatus::Io;
    std::unique_ptr<Database> db = CapOpenAccess::Wrap(raw);
    // v16: the characters rebuild of the v16 DDL needs foreign_keys OFF (connection setting, outside the transaction).
    if (version == kV16Schema && !SetForeignKeys(raw, false)) { db.reset(); RemoveDbFiles(path); return OfflineStatus::Io; }
    // A failed init removes the file it created (we hold the exclusive lock, so nobody else can be using it).
    struct Cleanup {
        std::unique_ptr<Database>& db;
        const std::string& path;
        bool armed = true;
        ~Cleanup()
        {
            if (!armed) return;
            db.reset();
            std::error_code ec;
            for (const char* sfx : {"", "-journal", "-wal", "-shm"}) {
#if defined(_WIN32)
                std::filesystem::remove(std::filesystem::u8path(path + sfx), ec);
#else
                std::filesystem::remove(std::filesystem::path(path + sfx), ec);
#endif
            }
        }
    } cleanup{db, path};
    {
        ImmediateTx t(raw);
        if (!t.begun()) return OfflineStatus::Io;
        GuardRead g;
        if (!ReadGuard(raw, g)) return OfflineStatus::Io;
        int64_t objects = -1;
        {
            Stmt n(raw, "SELECT count(*) FROM sqlite_master");  // finalized before any DDL (else "table is locked")
            if (n.Step() != SQLITE_ROW) return OfflineStatus::Io;
            objects = n.Int(0);
        }
        if (g.version != 0 || objects != 0) { cleanup.armed = false; return OfflineStatus::Exists; }  // not ours
        if (!MigrateInTx(raw, 0, version)) return OfflineStatus::Io;
        if (!identity.legacy) {
            if (!Exec(raw, detail::IdentityDdl()) || !InsertIdentity(raw, identity.id, createdBy)) return OfflineStatus::Io;
        }
        if (version == kV16Schema && (!InsertExpProfile(raw, createdBy, std::string()) || !ForeignKeyCheckEmpty(raw)))
            return OfflineStatus::Io;
        if (!t.Commit()) return OfflineStatus::Io;
    }
    if (version == kV16Schema && !SetForeignKeys(raw, true)) return OfflineStatus::Io;
    if (!SetWal(raw)) return OfflineStatus::Io;
    cleanup.armed = false;
    out = std::move(db);
    return OfflineStatus::Ok;
}

// ---------------- schema16 step B: 15 -> 16 ----------------

namespace exp16 {

namespace {
std::atomic<int> g_fault{0};
std::atomic<std::size_t> g_faultRows{0};

bool FaultFires(Fault f, std::size_t rowsDone = 0)
{
    if (g_fault.load() != int(f)) return false;
    if (f == Fault::AfterRows && rowsDone != g_faultRows.load()) return false;
    g_fault.store(int(Fault::None));
    return true;
}

std::string CurveSha256Hex(const ExperienceProgressionRules::Curve& c)
{
    std::vector<uint8_t> buf;
    buf.reserve(size_t(c.MaxLevel()) * 8);
    for (std::size_t l = 1; l <= c.MaxLevel(); ++l) {
        const uint64_t t = *c.ThresholdFor(l);
        for (int i = 7; i >= 0; --i) buf.push_back(uint8_t(t >> (8 * i)));
    }
    const crypto::Bytes d = crypto::Sha256(buf.data(), buf.size());
    return crypto::ToHex(d.data(), d.size());
}
}  // namespace

void SetFaultForTest(Fault f, std::size_t afterRows)
{
    g_faultRows.store(afterRows);
    g_fault.store(int(f));
}

bool ApprovedCurves(const ExperienceProgressionRules::Curve& oldCurve, const ExperienceProgressionRules::Curve& newCurve,
                    std::string& why)
{
    if (!oldCurve || oldCurve.MaxLevel() != Exp16Migration::LegacyMaxLevel || !oldCurve.HasCappedThresholds()) {
        why = "old curve is not the approved legacy capped curve (max level 100)";
        return false;
    }
    if (!newCurve || newCurve.MaxLevel() != ExperienceProgressionRules::ApprovedCubicMaxLevel || newCurve.HasCappedThresholds()) {
        why = "new curve is not the approved cubic curve (max level 1000)";
        return false;
    }
    for (std::size_t l = 1; l <= newCurve.MaxLevel(); ++l) {
        const uint64_t v = uint64_t(l);
        if (*newCurve.ThresholdFor(l) != 10 * v * v * v) { why = "cubic threshold differs from 10*L^3 at L=" + std::to_string(l); return false; }
    }
    try {
        if (CurveSha256Hex(oldCurve) != detail::Exp16LegacyCurveSha256()) { why = "legacy curve digest differs from the approved profile"; return false; }
        if (CurveSha256Hex(newCurve) != detail::Exp16CurveSha256()) { why = "cubic curve digest differs from the approved profile"; return false; }
    } catch (const crypto::CryptoError&) {
        why = "SHA-256 backend failure";
        return false;
    }
    return true;
}

UpgradePlan PlanUpgrade(const std::vector<ScannedRow>& rows, const ExperienceProgressionRules::Curve& oldCurve,
                        const ExperienceProgressionRules::Curve& newCurve)
{
    UpgradePlan out;
    if (!ApprovedCurves(oldCurve, newCurve, out.detail)) return out;
    std::set<int64_t> ids;
    std::vector<Exp16Migration::Row> in;
    in.reserve(rows.size());
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const ScannedRow& r = rows[i];
        if (!r.allInteger) { out.detail = "row " + std::to_string(i) + " (id " + std::to_string(r.id) + "): non-integer column"; return out; }
        if (!ids.insert(r.id).second) { out.detail = "duplicate character id " + std::to_string(r.id); return out; }
        if (r.dataVersion < 0) { out.detail = "character " + std::to_string(r.id) + ": negative data_version"; return out; }
        in.push_back(Exp16Migration::Row{r.id, r.level, r.exp});
    }
    Exp16Migration::PlanAllResult pa = Exp16Migration::PlanAll(in, oldCurve, newCurve);
    if (!pa) {
        out.planErrors = pa.errors;
        const auto& e = pa.errors.front();
        out.detail = std::to_string(pa.errors.size()) + " row(s) refused; first: character " + std::to_string(e.id) + " " +
                     Exp16Migration::StatusName(e.status);
        return out;
    }
    if (pa.plans.size() != rows.size()) { out.detail = "planner returned a partial plan"; return out; }
    for (std::size_t i = 0; i < pa.plans.size(); ++i) {
        const auto& pl = pa.plans[i];
        if (pl.id != rows[i].id || int64_t(pl.level) != rows[i].level || pl.oldExp != uint64_t(rows[i].exp) ||
            pl.newExp > uint64_t((std::numeric_limits<int64_t>::max)())) {
            out.detail = "planner output does not match the scanned row " + std::to_string(rows[i].id);
            return out;
        }
        if (rows[i].dataVersion == (std::numeric_limits<int64_t>::max)()) {  // every row is bumped
            out.detail = "character " + std::to_string(rows[i].id) + ": data_version overflow";
            return out;
        }
        if (pl.newExp != pl.oldExp) ++out.changed;
    }
    out.plans = std::move(pa.plans);
    out.oldDataVersion.reserve(rows.size());
    for (const auto& r : rows) out.oldDataVersion.push_back(r.dataVersion);
    out.ok = true;
    return out;
}

}  // namespace exp16

// ---------------- R-28 option (b): opt-in invalidation of expired claimed tickets ----------------
#ifndef MMO_R28_MUTANT
#define MMO_R28_MUTANT 0
#endif
namespace {
// Gathers claims::Input with ONE DB-clock reading. Read-only; the caller owns the transaction.
bool GatherClaimsInTx(sqlite3* h, claims::Input& in)
{
    in = claims::Input{};
    {
        Stmt n(h, "SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)");
        if (n.Step() != SQLITE_ROW || n.Type(0) != SQLITE_INTEGER) return false;
        in.nowDbMs = n.Int(0);
    }
    {
        Stmt l(h, "SELECT count(*) FROM character_leases WHERE expires_db_ms > ?1");
        if (!l.valid()) return false;
        l.Bind(1, in.nowDbMs);
        if (l.Step() != SQLITE_ROW) return false;
        in.liveLeases = l.Int(0);
    }
    {
        Stmt t(h, "SELECT count(*) FROM transfer_tickets WHERE state = 0 AND expires_db_ms > ?1");
        if (!t.valid()) return false;
        t.Bind(1, in.nowDbMs);
        if (t.Step() != SQLITE_ROW) return false;
        in.liveIssued = t.Int(0);
    }
    Stmt c(h, "SELECT lower(hex(t.transfer_id)), t.character_id, t.expires_db_ms, t.finalize_by_db_ms, t.claimed_db_ms,"
              " (t.claim_attempt IS NOT NULL AND typeof(t.claim_attempt) = 'blob' AND length(t.claim_attempt) = 16),"
              " t.claim_node, t.claim_boot, t.claim_epoch, l.character_id IS NOT NULL,"
              " coalesce(l.owner_node, 0), coalesce(l.owner_boot, 0), coalesce(l.epoch, 0), coalesce(l.expires_db_ms, 0)"
              " FROM transfer_tickets t LEFT JOIN character_leases l ON l.character_id = t.character_id"
              " WHERE t.state = 1 ORDER BY t.transfer_id");
    if (!c.valid()) return false;
    int rc;
    while ((rc = c.Step()) == SQLITE_ROW) {
        claims::ClaimedTicket t;
        t.transferIdHex = c.Text(0);
        t.characterId = c.Int(1);
        t.expiresDbMs = c.Int(2);
        t.finalizeByDbMs = c.Int(3);
        t.claimedDbMs = c.Int(4);
        t.attemptOk = c.Int(5) == 1;
        t.claimNode = c.Int(6);
        t.claimBoot = c.Int(7);
        t.claimEpoch = c.Int(8);
        t.leaseExists = c.Int(9) == 1;
        t.leaseNode = c.Int(10);
        t.leaseBoot = c.Int(11);
        t.leaseEpoch = c.Int(12);
        t.leaseExpiresDbMs = c.Int(13);
        in.claimed.push_back(std::move(t));
    }
    return rc == SQLITE_DONE;
}

// The migration gate. Without the opt-in: exactly the old QuiescentInTx. With it: see CappedOpen.h (R-28).
OfflineStatus ClaimAwareGateInTx(sqlite3* h, const claims::ExpiredClaimOptions& o, std::string& detail,
                                 std::vector<std::string>* invalidated)
{
    if (invalidated) invalidated->clear();
    if (!o.invalidateExpiredClaims) return QuiescentInTx(h, detail);
    if (sqlite3_get_autocommit(h)) return OfflineStatus::Io;  // must run inside the migration transaction
    claims::Input in;
    if (!GatherClaimsInTx(h, in)) { detail = "claimed-ticket scan failed"; return OfflineStatus::Io; }
    const claims::Plan plan = claims::Evaluate(in);
    detail = plan.Summary(in);
    switch (plan.verdict) {
    case claims::Verdict::Integrity: return OfflineStatus::ClaimIntegrity;
    case claims::Verdict::Blocked: return in.liveLeases > 0 ? OfflineStatus::ActiveLeases : OfflineStatus::TransfersInFlight;
    case claims::Verdict::Clean: break;
    case claims::Verdict::Eligible: {
        Stmt u(h, "UPDATE transfer_tickets SET state = 3, ended_db_ms = ?2 WHERE lower(hex(transfer_id)) = ?1 AND state = 1");
        if (!u.valid()) return OfflineStatus::Io;
        std::vector<std::string> done;
        for (std::size_t i : plan.eligible) {
            sqlite3_reset(u.get());
            u.Bind(1, in.claimed[i].transferIdHex);
            u.Bind(2, in.nowDbMs);
            if (u.Step() != SQLITE_DONE || sqlite3_changes(h) != 1) {
                detail = "invalidation of ticket " + in.claimed[i].transferIdHex + " did not change exactly one row";
                return OfflineStatus::Io;
            }
            done.push_back(in.claimed[i].transferIdHex);
        }
#if MMO_R28_MUTANT == 9  // mutant 9: the invalidation is committed on its own (atomicity with the migration broken)
        if (!Exec(h, "COMMIT") || !Exec(h, "BEGIN IMMEDIATE")) return OfflineStatus::Io;
#endif
        if (exp16::FaultFires(exp16::Fault::AfterClaimInvalidation)) {
            detail = "fault injected after the claimed-ticket invalidation";
            return OfflineStatus::Io;
        }
        if (invalidated) *invalidated = std::move(done);
        break;
    }
    }
    // Postcondition: the old gate must now pass in full (no claimed ticket, no live lease / issued ticket).
    std::string d2;
    const OfflineStatus q = QuiescentInTx(h, d2);
    if (q != OfflineStatus::Ok) {
        if (invalidated) invalidated->clear();
        detail += "\n    postcondition: " + d2;
        return q == OfflineStatus::Io ? q : OfflineStatus::Io;
    }
    return OfflineStatus::Ok;
}
}  // namespace

OfflineStatus InspectExpiredClaims(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                                   claims::Input& in, claims::Plan& plan)
{
    in = claims::Input{};
    plan = claims::Plan{};
    const OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    sqlite3* h = db.Handle();
    if (!sqlite3_get_autocommit(h) || !Exec(h, "BEGIN")) return OfflineStatus::Io;
    const bool ok = GatherClaimsInTx(h, in);
    if (!Exec(h, "ROLLBACK") || !sqlite3_get_autocommit(h) || !ok) return OfflineStatus::Io;
    plan = claims::Evaluate(in);
    return OfflineStatus::Ok;
}

OfflineStatus MigrateV15ToV16(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                              const std::string& migratedBy, const std::string& backupSha256, Exp16UpgradeReport* report,
                              const claims::ExpiredClaimOptions& claimOptions)
{
    Exp16UpgradeReport local;
    Exp16UpgradeReport& rep = report ? *report : local;
    rep = Exp16UpgradeReport{};
    OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (migratedBy.empty() || migratedBy.size() > 200) return OfflineStatus::InvalidId;
    if (backupSha256.size() != 64) return OfflineStatus::InvalidId;  // backup evidence is mandatory (header contract)
    for (char ch : backupSha256)
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return OfflineStatus::InvalidId;
    const auto oldCurve = Exp16Migration::BuildOldCurve();
    const auto newCurve = Exp16Migration::BuildNewCurve();
    if (!exp16::ApprovedCurves(oldCurve, newCurve, rep.detail)) return OfflineStatus::Exp16Refused;  // before any statement

    sqlite3* h = db.Handle();
    if (!sqlite3_get_autocommit(h)) return OfflineStatus::Io;
    // Restores foreign_keys = ON on every exit (the handle stays usable as an ordinary FK-enforcing connection).
    struct FkRestore {
        sqlite3* h;
        ~FkRestore() { if (sqlite3_get_autocommit(h)) Exec(h, "PRAGMA foreign_keys = ON"); }
    } fkRestore{h};
    if (!SetForeignKeys(h, false)) return OfflineStatus::Io;
    {
        ImmediateTx t(h);
        if (!t.begun()) return OfflineStatus::Io;
        GuardRead g;
        if (!ReadGuard(h, g)) return OfflineStatus::Io;
        if (g.version > detail::LatestSchemaVersion()) return OfflineStatus::NewerThanBuild;
        if (g.version == kV16Schema) {
#if MMO_EXP16_CLI_MUTANT == 11
            bool profileOk = false;  // mutant: the pre-fix tag + profile-row-only check on the direct API
            if (!ReadProfileOk(h, profileOk)) return OfflineStatus::Io;
            return profileOk ? OfflineStatus::AlreadyMigrated : OfflineStatus::WrongVersion;
#endif
            const OfflineStatus verified = VerifyExp16InTx(h);
            if (!t.Rollback()) return OfflineStatus::Io;
            return verified == OfflineStatus::Ok ? OfflineStatus::AlreadyMigrated : verified;
        }
        if (g.version != kV15Schema) return OfflineStatus::WrongVersion;
        if (g.rows != 1 || !g.rowValid || !ValidDbInstanceId(g.id)) return OfflineStatus::IdentityMismatch;
        // (0) No map transfer in flight: a claimed (unfinalized) ticket, or an issued one not yet expired by the DB
        //     clock, carries the pre-upgrade result_data_version and old-curve state. ClaimTransferTicket would refuse
        //     it after the bump anyway (data_version != issued result version), but that strands the player until
        //     a normal login; refusing here makes the operator drain transfers first.
        //     Active character leases are refused too (Codex 039): a lease whose DB-clock expiry is still in the
        //     future (same clock expression as SqliteGameStore kDbNowSql). A valid lease is never modified here; the
        //     operator releases it or waits for it to expire.
        {
            const OfflineStatus q = ClaimAwareGateInTx(h, claimOptions, rep.detail, &rep.invalidatedClaims);
            if (claimOptions.invalidateExpiredClaims) rep.claimSummary = rep.detail;
            if (q == OfflineStatus::ActiveLeases || q == OfflineStatus::TransfersInFlight) return OfflineStatus::Exp16Refused;
            if (q != OfflineStatus::Ok) return q;
        }

        // (1) DDL.
        const char* ddl = detail::MigrationSql(kV15Schema);
        if (!ddl || !Exec(h, ddl)) { rep.detail = std::string("v16 DDL failed: ") + sqlite3_errmsg(h); return OfflineStatus::Io; }
        if (exp16::FaultFires(exp16::Fault::AfterDdl)) { rep.detail = "fault injected after DDL"; return OfflineStatus::Io; }

        // (2) Fresh scan inside the transaction.
        std::vector<exp16::ScannedRow> rows;
        {
            Stmt s(h, "SELECT id, level, exp, data_version, typeof(id) = 'integer' AND typeof(level) = 'integer'"
                      " AND typeof(exp) = 'integer' AND typeof(data_version) = 'integer' FROM characters ORDER BY id");
            if (!s.valid()) return OfflineStatus::Io;
            int rc;
            while ((rc = s.Step()) == SQLITE_ROW)
                rows.push_back(exp16::ScannedRow{s.Int(0), s.Int(1), s.Int(2), s.Int(3), s.Int(4) == 1});
            if (rc != SQLITE_DONE) return OfflineStatus::Io;
        }
        rep.rows = rows.size();
        exp16::UpgradePlan plan = exp16::PlanUpgrade(rows, oldCurve, newCurve);
        if (!plan.ok) {
            rep.planErrors = plan.planErrors;
            rep.detail = plan.detail;
            return OfflineStatus::Exp16Refused;
        }

        // (3) EVERY row: guarded UPDATE with data_version + 1 (overflow already refused by PlanUpgrade; the SQL
        //     guard repeats it so SQLite's integer overflow -> REAL can never happen).
        {
            Stmt u(h, "UPDATE characters SET exp = ?2, data_version = data_version + 1"
                      " WHERE id = ?1 AND level = ?3 AND exp = ?4 AND data_version = ?5 AND data_version < 9223372036854775807");
            if (!u.valid()) return OfflineStatus::Io;
            std::size_t done = 0;
            for (std::size_t i = 0; i < plan.plans.size(); ++i) {
                const auto& pl = plan.plans[i];
                sqlite3_reset(u.get());
                u.Bind(1, pl.id);
                u.Bind(2, int64_t(pl.newExp));
                u.Bind(3, int64_t(pl.level));
                u.Bind(4, int64_t(pl.oldExp));
                u.Bind(5, plan.oldDataVersion[i]);
                if (u.Step() != SQLITE_DONE || sqlite3_changes(h) != 1) {
                    rep.detail = "guarded UPDATE of character " + std::to_string(pl.id) + " did not change exactly one row";
                    return OfflineStatus::Exp16Refused;
                }
                ++done;
                if (exp16::FaultFires(exp16::Fault::AfterRows, done)) { rep.detail = "fault injected after rows"; return OfflineStatus::Io; }
            }
            rep.changed = plan.changed;
            if (done != plan.plans.size()) return OfflineStatus::Io;
        }

        // (4) Audit rows + profile row; FK check (the rebuild ran with foreign_keys OFF).
        {
            Stmt a(h, "INSERT INTO mmo_exp16_migration(character_id, level, old_exp, new_exp, old_threshold, new_threshold,"
                      " remainder, at_full, old_data_version, new_data_version) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)");
            if (!a.valid()) return OfflineStatus::Io;
            for (std::size_t i = 0; i < plan.plans.size(); ++i) {
                const auto& pl = plan.plans[i];
                const int64_t dv = plan.oldDataVersion[i];
                sqlite3_reset(a.get());
                a.Bind(1, pl.id);
                a.Bind(2, int64_t(pl.level));
                a.Bind(3, int64_t(pl.oldExp));
                a.Bind(4, int64_t(pl.newExp));
                a.Bind(5, int64_t(pl.oldT));
                a.Bind(6, int64_t(pl.newT));
                a.Bind(7, int64_t(pl.remainder));
                a.Bind(8, int64_t(pl.atFull ? 1 : 0));
                a.Bind(9, dv);
                a.Bind(10, dv + 1);
                if (a.Step() != SQLITE_DONE || sqlite3_changes(h) != 1) {
                    rep.detail = std::string("audit insert failed: ") + sqlite3_errmsg(h);
                    return OfflineStatus::Io;
                }
            }
        }
        if (!InsertExpProfile(h, migratedBy, backupSha256)) { rep.detail = std::string("profile insert failed: ") + sqlite3_errmsg(h); return OfflineStatus::Io; }
        if (!ForeignKeyCheckEmpty(h)) { rep.detail = "foreign_key_check not empty after the rebuild"; return OfflineStatus::Io; }

        // (5) Version bump, then commit.
        if (!Exec(h, "PRAGMA user_version = 16")) return OfflineStatus::Io;
        if (exp16::FaultFires(exp16::Fault::BeforeCommit)) { rep.detail = "fault injected before commit"; return OfflineStatus::Io; }
        if (!t.Commit()) return OfflineStatus::Io;
    }
    // Committed: from here a failure must NOT look like a rolled-back refusal.
    if (exp16::FaultFires(exp16::Fault::AfterCommitCleanup) || !SetForeignKeys(h, true)) {
        rep.detail = "upgrade committed (schema 16) but foreign_keys could not be restored; discard this connection";
        return OfflineStatus::CommittedCleanupFailed;
    }
    Exec(h, "PRAGMA wal_checkpoint(TRUNCATE)");  // best effort; the commit above is already durable
    return OfflineStatus::Ok;
}

// ---------------- schema17 (party award): additive 16 -> 17 ----------------
namespace {
// Genuine v17: identity row, approved exp profile, canonical v16 contract, characters on curve 16, marker row and the
// canonical party17 contract. Caller holds a transaction. Ok / WrongVersion / Io.
OfflineStatus VerifyParty17InTx(sqlite3* h)
{
    if (sqlite3_get_autocommit(h)) return OfflineStatus::Io;
    GuardRead g;
    bool profileOk = false, markerOk = false;
    std::string a16, c16, a17, c17;
    if (!ReadGuard(h, g) || !ReadProfileOk(h, profileOk) || !detail::Party17MarkerOk(h, markerOk) ||
        !detail::Exp16ContractDump(h, a16) || !detail::Exp16CanonicalContractDump(c16) ||
        !detail::Party17ContractDump(h, a17) || !detail::Party17CanonicalContractDump(c17))
        return OfflineStatus::Io;
    if (g.version != kV17Schema || g.rows != 1 || !g.rowValid || !ValidDbInstanceId(g.id) || !profileOk || !markerOk ||
        a16 != c16 || a17 != c17)
        return OfflineStatus::WrongVersion;
    const auto domain = detail::ValidateExp16CharacterDomain(h);
    if (domain == detail::Exp16CharacterDomainStatus::Io) return OfflineStatus::Io;
    return domain == detail::Exp16CharacterDomainStatus::Ok ? OfflineStatus::Ok : OfflineStatus::WrongVersion;
}
bool LowerHex64(const std::string& v)
{
    if (v.size() != 64) return false;
    for (char ch : v)
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
    return true;
}
}  // namespace

OfflineStatus VerifyParty17(Database& db, const std::string& path, const deploy::FileDeployLock& lock)
{
    const OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    sqlite3* h = db.Handle();
    if (!sqlite3_get_autocommit(h) || !Exec(h, "BEGIN")) return OfflineStatus::Io;
    const OfflineStatus result = VerifyParty17InTx(h);
    if (!Exec(h, "ROLLBACK") || !sqlite3_get_autocommit(h)) return OfflineStatus::Io;
    return result;
}

OfflineStatus MigrateV16ToV17(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                              const std::string& migratedBy, const std::string& backupSha256, std::string* detailOut,
                              const claims::ExpiredClaimOptions& claimOptions, std::vector<std::string>* invalidatedClaims)
{
    if (invalidatedClaims) invalidatedClaims->clear();
    std::string localDetail;
    std::string& why = detailOut ? *detailOut : localDetail;
    why.clear();
    const OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (migratedBy.empty() || migratedBy.size() > 200 || !LowerHex64(backupSha256)) return OfflineStatus::InvalidId;
    sqlite3* h = db.Handle();
    if (!sqlite3_get_autocommit(h)) return OfflineStatus::Io;
    {
        ImmediateTx t(h);
        if (!t.begun()) return OfflineStatus::Io;
        GuardRead g;
        if (!ReadGuard(h, g)) return OfflineStatus::Io;
        if (g.version == kV17Schema) {  // rerun: read-only genuine-v17 verdict, nothing written
            const OfflineStatus verified = VerifyParty17InTx(h);
            if (!t.Rollback()) return OfflineStatus::Io;
            if (verified != OfflineStatus::Ok) why = "schema 17 tag without the genuine v17 contract";
            return verified == OfflineStatus::Ok ? OfflineStatus::AlreadyMigrated : verified;
        }
        if (g.version > kV17Schema) return OfflineStatus::NewerThanBuild;
        if (g.version != kV16Schema) { why = "schema " + std::to_string(g.version) + " is not 16"; return OfflineStatus::WrongVersion; }
        if (g.rows != 1 || !g.rowValid || !ValidDbInstanceId(g.id)) return OfflineStatus::IdentityMismatch;
        const OfflineStatus v16 = VerifyExp16InTx(h);  // genuine v16 only (profile, contract, curve-16 domain)
        if (v16 != OfflineStatus::Ok) { why = "not a genuine v16 database"; return v16; }
        // Quiescence (Codex party-live-readiness Medium): same gate as 15 -> 16, same transaction, before any write.
        // Refused ActiveLeases / TransfersInFlight; the IMMEDIATE transaction rolls back, nothing was written.
#if MMO_PARTY17_MUTANT != 1  // mutant 1: the 16 -> 17 quiescence gate removed
        {
            const OfflineStatus q = ClaimAwareGateInTx(h, claimOptions, why, invalidatedClaims);
            if (q != OfflineStatus::Ok) { if (invalidatedClaims) invalidatedClaims->clear(); return q; }
        }
#endif
        if (!Exec(h, detail::Party17Ddl())) { why = std::string("v17 DDL failed: ") + sqlite3_errmsg(h); return OfflineStatus::Io; }
        {
            Stmt ins(h, "INSERT INTO mmo_party17(k, schema_version, backup_sha256, migrated_by, migrated_db_ms)"
                        " VALUES (1, 17, ?1, ?2, CAST(unixepoch('subsec') * 1000 AS INTEGER))");
            if (!ins.valid()) return OfflineStatus::Io;
            ins.Bind(1, backupSha256);
            ins.Bind(2, migratedBy);
            if (ins.Step() != SQLITE_DONE) { why = std::string("marker insert failed: ") + sqlite3_errmsg(h); return OfflineStatus::Io; }
        }
        if (!Exec(h, "PRAGMA user_version = 17")) return OfflineStatus::Io;
        // Same transaction: the result must already be a genuine v17 before COMMIT.
        if (VerifyParty17InTx(h) != OfflineStatus::Ok) { why = "post-DDL v17 verification failed"; return OfflineStatus::Io; }
        if (!t.Commit()) return OfflineStatus::Io;
    }
    Exec(h, "PRAGMA wal_checkpoint(TRUNCATE)");  // best effort; the commit above is already durable
    return OfflineStatus::Ok;
}

}  // namespace offline

}  // namespace mmo::persist
