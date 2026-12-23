// gmctl: GM extension provisioning and GM grants (owner: Claude lane). Trusted local operator CLI, not a network API.
//
//   gmctl provision --db URL [--db-instance-id ID] --offline
//   gmctl grant <account_id> <1|2> --db URL [--db-instance-id ID] --offline
//   gmctl revoke <account_id> --db URL [--db-instance-id ID] --offline
//   gmctl show <account_id> --db URL
//
// URL: the game server's --db value (a SQLite path / sqlite:<path>, or postgres:<conninfo without password>;
// libpq takes the password from PGPASSWORD / PGPASSFILE, never argv).
// The gm_accounts / gm_extension tables (extension version persist::kGmExtensionVersion) exist ONLY after
// `provision`; no server ever creates them. Writes (provision / grant / revoke) must run while every map server on
// this database is stopped. For SQLite this is PROVEN: writes take the exclusive deployment lock (DeployLock.h),
// which every --gm-commands server holds shared; Busy -> refused. PostgreSQL: --offline is the operator's statement
// (no server holds the PG deployment lock on main yet; see .claude/proposals/gm-commands-impl.md).
// --db-instance-id ID (R-32, SQLite writes only; trusted operator config, same rule as MMOGameServer --db-instance-id):
// omitted -> capped Legacy15 (schema exactly 15, no identity row); valid -> capped V15 + exact identity (an identified
// v15 after --upgrade-schema; never created); malformed, with postgres:, or with show -> usage error (exit 2).
// Either way the EXCLUSIVE deployment lock is taken first and kept until exit.
// A grant takes effect at the account's next login (gm_level is read once per login).
// `show` is GENUINELY read-only and never goes through OpenGameStore (which initializes / migrates the core schema):
//   SQLite: requires the server to be stopped: takes the EXCLUSIVE deployment lock (non-blocking; any holder, e.g. a
//   running --gm-commands server holding SHARED -> "Busy: a server is using this database; stop it first", exit 1),
//   refuses a missing file (never created), a 0-byte file (never initialized) and any
//   -wal/-shm/-journal sidecar (a read-only open could create -shm or need recovery), then opens with
//   SQLITE_OPEN_READONLY + "mode=ro&immutable=1" (a plain read-only open of a WAL database creates -wal/-shm),
//   runs one SELECT in a read transaction, and touches no other file
//   than the <db>.deploy.lock lock file.
//   PostgreSQL: plain connection, BEGIN ... READ ONLY, to_regclass checks, SELECT, ROLLBACK. No DDL, no
//   ApplyPgSchema.
//   gm_extension / gm_accounts absent -> "not provisioned" (exit 1); other extension version -> refused (exit 1).
// Exit: 0 ok, 1 store refused / failed, 2 usage.
#include "CappedOpen.h"
#include "DeployLock.h"
#include "SqliteGameStore.h"
#include "GameStore.h"
#include "StoreFactory.h"

#include <sqlite3.h>
#ifdef MMO_HAVE_POSTGRES
#include "GmctlPgShow.h"
#endif

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

namespace {

bool ParseId(const char* s, int64_t& out)
{
    if (!s || !*s || std::strlen(s) > 18) return false;
    int64_t v = 0;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (*p - '0');
    }
    if (v <= 0) return false;
    out = v;
    return true;
}

// Read-only show on SQLite. Returns the exit code; prints the level on success.
int ShowSqlite(const std::string& path, int64_t account)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(path, ec) || ec) { std::fprintf(stderr, "gmctl: database file not found\n"); return 1; }
    // EXCLUSIVE deployment lock, non-blocking (like provision/grant/revoke). immutable=1 disables SQLite locking and
    // change detection, so the main file must not change during the read: every --gm-commands server holds SHARED
    // for its lifetime, so a running GM server -> Busy -> refused. A non-GM server or an external writer does not
    // take this lock: "all writers stopped" stays the operator's offline precondition (until C3d).
    mmo::deploy::LockStatus ls = mmo::deploy::LockStatus::Error;
    std::string lerr;
    auto lock = mmo::deploy::AcquireExclusive(path, ls, lerr);
    if (!lock) {
        if (ls == mmo::deploy::LockStatus::Busy) {
            std::fprintf(stderr, "Busy: a server is using this database; stop it first\n");
            return 1;
        }
        std::fprintf(stderr, "gmctl: refusing to read: deployment lock %s%s\n", mmo::deploy::ToString(ls),
                     lerr.empty() ? "" : (": " + lerr).c_str());
        return 1;
    }
    const auto size = fs::file_size(path, ec);
    if (ec || !fs::is_regular_file(path, ec)) { std::fprintf(stderr, "gmctl: cannot stat the database file\n"); return 1; }
    if (size == 0) { std::fprintf(stderr, "gmctl: empty file: not a GM database (never initialized by show)\n"); return 1; }
    for (const char* sfx : { "-wal", "-shm", "-journal" }) {
        if (fs::exists(path + sfx, ec) || ec) {
            std::fprintf(stderr, "gmctl: refusing to read: %s sidecar present (database in use or needs recovery)\n", sfx);
            return 1;
        }
    }
    // A WAL database opened plainly read-only still CREATES -wal/-shm (measured). With no sidecar present (checked
    // above: no live connection, no pending WAL / hot journal) "mode=ro&immutable=1" reads the main file only and
    // creates nothing; no SQLITE_OPEN_CREATE: never creates, writes or migrates. Sidecars are re-checked after the
    // read: if a writer appeared meanwhile the result is discarded (refused).
    std::string uri = "file:";
    if (path.size() >= 2 && path[1] == ':') uri += '/';  // Windows drive path -> file:/C:/...
    for (char c : path) {
        if (c == '%' || c == '?' || c == '#') { char b[4]; std::snprintf(b, sizeof(b), "%%%02X", (unsigned)(unsigned char)c); uri += b; }
        else if (c == '\\') uri += '/';
        else uri += c;
    }
    uri += "?mode=ro&immutable=1";
    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    struct Closer { sqlite3* d; ~Closer() { if (d) sqlite3_close(d); } } closer{db};  // also on a failed open
    if (rc != SQLITE_OK) { std::fprintf(stderr, "gmctl: cannot open the database read-only\n"); return 1; }
    sqlite3_busy_timeout(db, 2000);
    auto one = [&](const char* sql, int64_t bind, int64_t& out) -> int {  // 1 row, 0 none, -1 error
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK) return -1;
        if (bind) sqlite3_bind_int64(st, 1, bind);
        const int r = sqlite3_step(st);
        int res = -1;
        if (r == SQLITE_ROW) { out = sqlite3_column_int64(st, 0); res = 1; }
        else if (r == SQLITE_DONE) res = 0;
        sqlite3_finalize(st);
        return res;
    };
    if (sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) { std::fprintf(stderr, "gmctl: read failed\n"); return 1; }
    int64_t n = 0;
    if (one("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name IN ('gm_extension', 'gm_accounts')", 0, n) != 1) {
        std::fprintf(stderr, "gmctl: not a readable SQLite game database\n");
        return 1;
    }
    if (n != 2) { std::fprintf(stderr, "gmctl: GM extension not provisioned (run gmctl provision)\n"); return 1; }
    int64_t ver = 0;
    if (one("SELECT version FROM gm_extension WHERE id = 1", 0, ver) != 1 || ver != mmo::persist::kGmExtensionVersion) {
        std::fprintf(stderr, "gmctl: unsupported GM extension version\n");
        return 1;
    }
    int64_t level = 0;
    const int r = one("SELECT gm_level FROM gm_accounts WHERE account_id = ?1", account, level);
    sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
    if (r < 0) { std::fprintf(stderr, "gmctl: read failed\n"); return 1; }
    for (const char* sfx : { "-wal", "-shm", "-journal" }) {
        if (fs::exists(path + sfx, ec) || ec) {
            std::fprintf(stderr, "gmctl: refusing: %s sidecar appeared during the read (database in use)\n", sfx);
            return 1;
        }
    }
    if (r == 0 || level < 1 || level > mmo::persist::kMaxGmLevel) level = 0;
    std::printf("account %lld gm_level %d\n", (long long)account, (int)level);
    return 0;
}

#ifdef MMO_HAVE_POSTGRES
int ShowPg(const std::string& target, int64_t account)
{
    if (mmo::store::ConninfoHasPassword(target)) {
        std::fprintf(stderr, "gmctl: postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)\n");
        return 2;
    }
    std::string bounded, error;
    if (!mmo::pg::PrepareBoundedConninfo(target, bounded, error)) { std::fprintf(stderr, "gmctl: %s\n", error.c_str()); return 2; }
    int level = 0;
    const auto st = mmo::gmctl::ReadGmLevelPgReadOnly(bounded, account, level, error);
    if (st != mmo::gmctl::ShowStatus::Ok) { std::fprintf(stderr, "gmctl: %s\n", error.c_str()); return 1; }
    std::printf("account %lld gm_level %d\n", (long long)account, level);
    return 0;
}
#endif

int Usage()
{
    std::fprintf(stderr,
        "usage: gmctl provision --db URL [--db-instance-id ID] --offline\n"
        "       gmctl grant <account_id> <1|2> --db URL [--db-instance-id ID] --offline\n"
        "       gmctl revoke <account_id> --db URL [--db-instance-id ID] --offline\n"
        "       gmctl show <account_id> --db URL   (SQLite: the server must be stopped)\n"
        "  --db-instance-id ID: exact db_instance_id of an identified schema-15 SQLite database (8..64 of\n"
        "  [A-Za-z0-9_-], as printed by MMOGameServer --upgrade-schema). Omitted: the database must have no identity row.\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) return Usage();
    const std::string op = argv[1];
    int positional = 0;
    if (op == "provision") positional = 0;
    else if (op == "grant") positional = 2;
    else if (op == "revoke" || op == "show") positional = 1;
    else return Usage();
    if (argc < 2 + positional) return Usage();
    int64_t account = 0;
    int level = 0;
    if (positional >= 1 && !ParseId(argv[2], account)) return Usage();
    if (op == "grant") {
        if (!std::strcmp(argv[3], "1")) level = 1;
        else if (!std::strcmp(argv[3], "2")) level = 2;
        else return Usage();
    }
    std::string db;
    bool offline = false, haveId = false;
    std::string dbInstanceId;
    for (int i = 2 + positional; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--db") && i + 1 < argc && db.empty() && argv[i + 1][0]) db = argv[++i];
        else if (!std::strcmp(argv[i], "--db-instance-id") && i + 1 < argc && !haveId &&
                 mmo::persist::ValidDbInstanceId(argv[i + 1])) { dbInstanceId = argv[++i]; haveId = true; }
        else if (!std::strcmp(argv[i], "--offline") && !offline) offline = true;
        else return Usage();
    }
    if (db.empty()) return Usage();
    const bool write = op != "show";
    if (write && !offline) {
        std::fprintf(stderr, "gmctl: %s writes the database; stop every map server on it (or hold the deployment "
                             "barrier) and pass --offline\n", op.c_str());
        return 2;
    }
    const auto url = mmo::store::ParseBackendUrl(db);
    if (url.kind == mmo::store::BackendKind::Invalid) { std::fprintf(stderr, "gmctl: unsupported --db\n"); return 2; }
    if (haveId && (!write || url.kind != mmo::store::BackendKind::Sqlite)) {
        std::fprintf(stderr, "gmctl: --db-instance-id is only for SQLite write commands\n");
        return 2;
    }
    if (op == "show") {
        if (url.kind == mmo::store::BackendKind::Sqlite) return ShowSqlite(url.target, account);
#ifdef MMO_HAVE_POSTGRES
        return ShowPg(url.target, account);
#else
        std::fprintf(stderr, "gmctl: built without PostgreSQL support\n");
        return 2;
#endif
    }
    if (url.kind == mmo::store::BackendKind::Sqlite) {
        std::error_code ec;
        if (!std::filesystem::exists(url.target, ec)) {  // never create an empty game database by accident
            std::fprintf(stderr, "gmctl: database file not found\n");
            return 1;
        }
    }
    // Offline proof (SQLite): writes take the EXCLUSIVE deployment lock before opening the store and keep it until
    // exit. Every --gm-commands server holds the SHARED lock for its lifetime, so Busy means a GM-enabled server
    // (or another offline tool) uses this database: refuse. Unsupported / Error also refuse (fail closed).
    std::unique_ptr<mmo::deploy::FileDeployLock> lock;
    if (url.kind == mmo::store::BackendKind::Sqlite) {
        mmo::deploy::LockStatus ls = mmo::deploy::LockStatus::Error;
        std::string lerr;
        lock = mmo::deploy::AcquireExclusive(url.target, ls, lerr);
        if (!lock) {
            std::fprintf(stderr, "gmctl: refusing to write: deployment lock %s%s%s\n", mmo::deploy::ToString(ls),
                         ls == mmo::deploy::LockStatus::Busy ? " (a server or tool holds this database; stop it)" : "",
                         lerr.empty() ? "" : (": " + lerr).c_str());
            return 1;
        }
    }
    std::string error;
    std::unique_ptr<mmo::persist::IGameStore> store;
    if (url.kind == mmo::store::BackendKind::Sqlite) {
        // R-07 L2: the capped Legacy15 open under the EXCLUSIVE lock held above (OpenCapped accepts any held lock of
        // this database; the factory route would take a second, SHARED lock and be Busy against our own exclusive).
        // Same contract as the server default: schema exactly 15, no identity row, an empty (0-byte) file created at
        // 15 (a missing file was refused above). The lock outlives the store (declared before it).
        mmo::persist::OpenRefusal why = mmo::persist::OpenRefusal::None;
        std::string detail;
        // R-32: a trusted exact id (validated at parse) selects capped V15 + Exact under the SAME exclusive lock
        // (no create; schema exactly 15 and the identity row checked, re-checked per transaction).
        const mmo::persist::CapPolicy policy = haveId
            ? mmo::persist::CapPolicy{mmo::persist::DbMode::V15, mmo::persist::DbIdentity::Exact(dbInstanceId), false}
            : mmo::persist::CapPolicy{mmo::persist::DbMode::Legacy15, mmo::persist::DbIdentity::Legacy(), true};
        auto handle = mmo::persist::OpenCapped(url.target, policy, *lock, why, detail);
        if (handle) store = mmo::persist::SqliteGameStore::FromCapped(std::move(handle), 1000);
        if (!store) error = std::string(haveId ? "capped V15 exact-id open: " : "capped Legacy15 open: ") + mmo::persist::ToString(why) + (detail.empty() ? "" : ": " + detail);
    } else {
        store = mmo::store::OpenGameStore(db, 1000, error);  // kdf unused: gmctl never hashes passwords
    }
    if (!store) { std::fprintf(stderr, "gmctl: cannot open the game store: %s\n", error.c_str()); return 1; }

    using mmo::persist::Error;
    if (op == "provision") {
        auto r = store->ProvisionGmExtension();
        if (!r) { std::fprintf(stderr, "gmctl: provision failed: %s\n", mmo::persist::ToString(r.error())); return 1; }
        std::printf("gm extension version %d provisioned\n", mmo::persist::kGmExtensionVersion);
        return 0;
    }
    auto r = store->SetGmLevel(account, op == "grant" ? level : 0);
    if (!r) {
        const Error e = r.error();
        std::fprintf(stderr, "gmctl: %s failed: %s%s\n", op.c_str(), mmo::persist::ToString(e),
                     e == Error::NotFound ? " (run gmctl provision first)" : e == Error::ForeignKey ? " (no such account)" : "");
        return 1;
    }
    std::printf("account %lld gm_level %d\n", (long long)account, op == "grant" ? level : 0);
    return 0;
}
