// v15 phase 3 C1: SQLite capped opener, per-transaction cap guard, offline migrator/init seam. See CappedOpen.h.
#include "CappedOpen.h"
#include <cctype>
#include "OwnershipLatch.h"

#include "sqlite3.h"

#include <filesystem>

namespace mmo::persist {

namespace detail {
const char* MigrationSql(int fromVersion);  // Persistence.cpp
int LatestSchemaVersion();
const char* IdentityDdl();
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

private:
    sqlite3_stmt* s_ = nullptr;
};

// Rolls back unless committed; top level only.
class ImmediateTx {
public:
    explicit ImmediateTx(sqlite3* db) : db_(db), active_(sqlite3_get_autocommit(db) && Exec(db, "BEGIN IMMEDIATE")) {}
    ~ImmediateTx() { if (active_) Exec(db_, "ROLLBACK"); }
    bool begun() const { return active_; }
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
    if (v > detail::LatestSchemaVersion()) return OpenRefusal::NewerThanBuild;
    if (mode == DbMode::V1 && v > kV1SchemaCap) return OpenRefusal::AboveCap;
    if (mode == DbMode::V15 && v > kV15Schema) return OpenRefusal::AboveCap;
    if (mode == DbMode::V15 && v < kV15Schema) return OpenRefusal::BelowRequired;
    return OpenRefusal::None;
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

bool CapOwnershipLost(sqlite3* h)
{
    auto* st = static_cast<CapState*>(sqlite3_get_clientdata(h, kCapKey));
    return st && st->lost;
}

}  // namespace detail

bool Database::OwnershipLost() const { return db_ && detail::CapOwnershipLost(db_); }

// ---------------- OpenCapped ----------------

std::unique_ptr<Database> OpenCapped(const std::string& path, const CapPolicy& policy,
                                     const deploy::FileDeployLock& lock, OpenRefusal& why, std::string& detailMsg)
{
    why = OpenRefusal::Config;
    detailMsg.clear();
    if (sqlite3_libversion_number() < kStrictMinVersion) { detailMsg = "SQLite < 3.37 (STRICT)"; return nullptr; }
    if (path.empty() || path == ":memory:" || path.rfind("file:", 0) == 0) { detailMsg = "invalid path"; return nullptr; }
    if (policy.mode == DbMode::V15 && policy.expected.legacy) { detailMsg = "V15 requires an exact db_instance_id"; return nullptr; }
    if (!policy.expected.legacy && !ValidDbInstanceId(policy.expected.id)) { detailMsg = "malformed db_instance_id"; return nullptr; }
    if (policy.allowCreate && (policy.mode != DbMode::V1 || !policy.expected.legacy)) {
        detailMsg = "allowCreate only for V1 + legacy";
        return nullptr;
    }
    if (!LockFor(path, lock, detailMsg)) return nullptr;

    const bool exists = FileExists(path);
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
        OpenRefusal r = VersionVerdict(policy.mode, g.version);
        if (r == OpenRefusal::None) r = IdentityVerdict(policy.expected, g);
        if (r != OpenRefusal::None) {
            why = r;
            detailMsg = "schema " + std::to_string(g.version) + ": " + ToString(r);
            return nullptr;  // ~ImmediateTx rolls back; nothing was written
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

OfflineStatus OpenOfflineReadOnlyImmutable(const std::string& path, const deploy::FileDeployLock& lock,
                                           std::unique_ptr<Database>& out)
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
    uri += "?mode=ro&immutable=1";
    sqlite3* raw = RawOpenFlags(uri, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_FULLMUTEX);
    if (!raw) return OfflineStatus::Io;
    std::unique_ptr<Database> db = CapOpenAccess::Wrap(raw);
    // The handle must name the same canonical file the lock was verified against (path re-resolved now).
    c = CheckLockAndHandle(*db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    out = std::move(db);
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

OfflineStatus WriteIdentity(Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                            const std::string& id, const std::string& createdBy)
{
    OfflineStatus c = CheckLockAndHandle(db, path, lock);
    if (c != OfflineStatus::Ok) return c;
    if (!ValidDbInstanceId(id) || createdBy.empty()) return OfflineStatus::InvalidId;
    sqlite3* h = db.Handle();
    ImmediateTx t(h);
    if (!t.begun()) return OfflineStatus::Io;
    GuardRead g;
    if (!ReadGuard(h, g)) return OfflineStatus::Io;
    if (g.version > detail::LatestSchemaVersion()) return OfflineStatus::NewerThanBuild;
    if (g.version != kV1SchemaCap && g.version != kV15Schema) return OfflineStatus::WrongVersion;
    if (g.rows > 0) return OfflineStatus::IdentityPresent;
    if (!Exec(h, detail::IdentityDdl()) || !InsertIdentity(h, id, createdBy)) return OfflineStatus::Io;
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
    if (version != kV1SchemaCap && version != kV15Schema) return OfflineStatus::WrongVersion;
    if (version == kV15Schema && identity.legacy) return OfflineStatus::InvalidId;
    if (!identity.legacy && (!ValidDbInstanceId(identity.id) || createdBy.empty())) return OfflineStatus::InvalidId;
    if (FileExists(path)) return OfflineStatus::Exists;
    sqlite3* raw = RawOpen(path, true);
    if (!raw) return OfflineStatus::Io;
    std::unique_ptr<Database> db = CapOpenAccess::Wrap(raw);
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
        if (!t.Commit()) return OfflineStatus::Io;
    }
    if (!SetWal(raw)) return OfflineStatus::Io;
    cleanup.armed = false;
    out = std::move(db);
    return OfflineStatus::Ok;
}

}  // namespace offline

}  // namespace mmo::persist
