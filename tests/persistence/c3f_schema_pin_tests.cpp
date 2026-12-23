// C3f (R-09) option (c) regression: production schema 15; a default open refuses an existing pre-v15 database
// BEFORE any write; the only upgrade path is the explicit, backed-up `MMOGameServer --upgrade-schema`.
//   - fresh (absent / 0 bytes) -> created at 15; a v15 database opens;
//   - refusals (each: whole file bytes identical, no new -wal/-shm/-journal, existing sidecars byte-identical):
//     closed v14, v14 committed only in an un-checkpointed WAL, v0 with tables, corrupt header, short file;
//   - upgrade through the REAL MMOGameServer process: happy path, non-private dir, symlink/junction dir, missing dir,
//     existing backup name, injected failure after the backup (source stays byte-identical v14, backup kept);
//   - a server on a v14 file exits non-zero with the file unchanged, and starts after the upgrade;
//   - pending-WAL sources (reviewer fixture: header 0, v14 + data only in the -wal; -shm present / absent) through the
//     default open AND the real CLI; invalid / large / sparse -wal; backup-directory swap (test seam);
//   - PostgreSQL (MMO_PG_CONNINFO): v14 refused with the catalog unchanged; the real MMOGameServer --upgrade-schema
//     process refuses without --confirm-pg-backup-taken and reaches 15 with it. Schemas mmo_test_c3f_* only, dropped afterwards.
// Schema gate only: this is NOT the ownership gate (C3d / C4 remain open).
// Usage: c3f_schema_pin_tests <work dir>
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "Persistence.h"
#include "SchemaUpgrade.h"
#include "SqliteGameStore.h"
#include "StoreFactory.h"
#include "sqlite3.h"
#ifdef MMO_C3F_PG
#include "PgConn.h"
#include "PgGameStore.h"
#include "PgWorldStore.h"
#endif

#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#include <sddl.h>
#define MMO_GETPID _getpid
#else
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;

namespace mmo { namespace persist { namespace detail { int LatestSchemaVersion(); } } }  // defined in Persistence.cpp
static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}

static std::string g_dir;
static std::string P(const std::string& n) { return (fs::path(g_dir) / n).string(); }

static std::string ReadAll(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static void WriteAll(const std::string& p, const std::string& b) { std::ofstream(p, std::ios::binary) << b; }
// FNV-1a 64 over the full file (printable); equality is also checked on the full bytes.
static std::string Digest(const std::string& bytes)
{
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : bytes) { h ^= c; h *= 1099511628211ull; }
    char b[32];
    std::snprintf(b, sizeof(b), "%016llx", (unsigned long long)h);
    return b;
}
// Full-file digest, streamed in 1 MiB chunks: size + FNV-1a 64 + SHA-free (byte identity = equal size and digest
// of every byte; the fixtures are not adversarial).
static std::string FileDigest(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    if (!f) return "absent";
    std::vector<char> buf(1 << 20);
    uint64_t h = 1469598103934665603ull, n = 0;
    while (f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        const std::streamsize got = f.gcount();
        for (std::streamsize i = 0; i < got; ++i) { h ^= (unsigned char)buf[size_t(i)]; h *= 1099511628211ull; }
        n += uint64_t(got);
    }
    char b[64];
    std::snprintf(b, sizeof(b), "%llu:%016llx", (unsigned long long)n, (unsigned long long)h);
    return b;
}
static bool Exists(const std::string& p) { std::error_code ec; return fs::exists(fs::symlink_status(p, ec)); }

// Full snapshot of a database file and its sidecars ("" content + absent flag for missing ones).
struct Snapshot {
    std::map<std::string, std::pair<bool, std::string>> files;
    static Snapshot Of(const std::string& p)
    {
        Snapshot s;
        for (const char* suf : {"", "-wal", "-shm", "-journal"}) s.files[suf] = {Exists(p + suf), FileDigest(p + suf)};
        return s;
    }
    bool operator==(const Snapshot& o) const { return files == o.files; }
    std::string Describe() const
    {
        std::string d;
        for (auto& kv : files) d += std::string(kv.first.empty() ? "main" : kv.first) + "=" + (kv.second.first ? kv.second.second : "absent") + " ";
        return d;
    }
};

static int RawUserVersion(const std::string& p)
{
    sqlite3* h = nullptr;
    int v = -1;
    if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, "PRAGMA user_version", -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
            v = sqlite3_column_int(s, 0);
        sqlite3_finalize(s);
    }
    sqlite3_close_v2(h);
    return v;
}
static bool RawExec(sqlite3* h, const char* sql) { return sqlite3_exec(h, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

// A closed, checkpointed SQLite file at exactly `version` (explicit-target test API), with one account row.
static bool MakeSqliteAt(const std::string& p, int version)
{
    auto db = Database::OpenAtVersionForTest(p, version);
    if (!db || db.value()->SchemaVersion() != version) return false;
    if (version >= 1) {
        AccountRepo acc(*db.value(), 1000);
        if (!acc.Create("c3f_user", "password1")) return false;
    }
    return true;
}

// Every default-open entry point refuses `p` with `want`; nothing on disk changes.
static void ExpectRefused(const std::string& p, Error want, const std::string& label)
{
    const Snapshot before = Snapshot::Of(p);
    {
        auto db = Database::Open(p);
        Check(!db.ok() && db.error() == want, label + ": Database::Open -> " + ToString(want), db.ok() ? "opened" : ToString(db.error()));
        auto g = SqliteGameStore::OpenUncappedForTest(p, 1000);
        Check(!g.ok() && g.error() == want, label + ": SqliteGameStore::Open -> " + ToString(want));
        std::string err;
        auto st = store::OpenGameStore("sqlite:" + p, 1000, err);
        Check(!st && err.find(ToString(want)) != std::string::npos, label + ": factory OpenGameStore refused", err);
        err.clear();
        auto w = store::OpenWorldStore("sqlite:" + p, err);
        Check(!w && err.find(ToString(want)) != std::string::npos, label + ": factory OpenWorldStore refused", err);
        err.clear();
        auto pr = store::OpenReadyProofPublisher("sqlite:" + p, err);
        Check(!pr && err.find(ToString(want)) != std::string::npos, label + ": factory OpenReadyProofPublisher refused", err);
    }
    const Snapshot after = Snapshot::Of(p);
    Check(after == before, label + ": file + sidecars byte-identical, no new sidecar", before.Describe() + "-> " + after.Describe());
}

// Reviewer fixture shape (C3F-P01): main file header user_version 0, the whole v14 schema + committed data only in an
// un-checkpointed -wal (creator "dies": no checkpoint on close). keepShm=false removes the -shm afterwards.
static bool MakePendingWalV14(const std::string& p, bool keepShm)
{
    const std::string src = p + ".src";
    if (!MakeSqliteAt(src, 14)) return false;
    sqlite3* from = nullptr;
    sqlite3* to = nullptr;
    bool ok = sqlite3_open_v2(src.c_str(), &from, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK &&
              sqlite3_open_v2(p.c_str(), &to, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK &&
              RawExec(to, "PRAGMA journal_mode=WAL") && RawExec(to, "PRAGMA wal_autocheckpoint=0") &&
              sqlite3_db_config(to, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_backup* b = sqlite3_backup_init(to, "main", from, "main");
        ok = b && sqlite3_backup_step(b, -1) == SQLITE_DONE;
        ok = sqlite3_backup_finish(b) == SQLITE_OK && ok;
    }
    sqlite3_close_v2(from);
    sqlite3_close_v2(to);
    std::error_code ec;
    fs::remove(src, ec);
    if (!keepShm) fs::remove(p + "-shm", ec);
    const std::string m = ReadAll(p);
    return ok && m.size() >= 64 && m[60] == 0 && m[61] == 0 && m[62] == 0 && m[63] == 0 && Exists(p + "-wal") &&
           ReadAll(p + "-wal").size() > 32 && Exists(p + "-shm") == keepShm;
}

static void SqliteCases()
{
    // fresh: absent and 0-byte files are created at 15.
    {
        const std::string p = P("fresh.db");
        { auto db = Database::Open(p); Check(db.ok() && db.value()->SchemaVersion() == 15, "fresh (absent) -> created at 15"); }
        Check(RawUserVersion(p) == 15, "fresh file user_version 15 on disk");
        const std::string z = P("zero.db");
        WriteAll(z, "");
        { std::string err; auto st = store::OpenGameStore(z, 1000, err); Check(st && st->SchemaVersion() == 15, "fresh (0 bytes) factory open -> 15", err); }
    }
    // v15 opens (default path) and stays 15.
    {
        const std::string p = P("v15.db");
        Check(MakeSqliteAt(p, 15), "v15 fixture built");
        { auto db = Database::Open(p); Check(db.ok() && db.value()->SchemaVersion() == 15, "v15 opens on the default path"); }
        { std::string err; auto w = store::OpenWorldStore("sqlite:" + p, err); Check(w != nullptr, "v15 factory OpenWorldStore opens", err); }
    }
    // closed v14.
    {
        const std::string p = P("v14.db");
        Check(MakeSqliteAt(p, 14), "v14 fixture built");
        Check(!Exists(p + "-wal") && !Exists(p + "-shm"), "v14 fixture closed (no sidecars)");
        ExpectRefused(p, Error::SchemaUpgradeRequired, "closed v14");
        Check(RawUserVersion(p) == 14, "closed v14 still 14");
    }
    // v14 committed only in an un-checkpointed WAL (main header still says 0).
    {
        const std::string p = P("walonly.db");
        sqlite3* h = nullptr;
        bool ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK &&
                  RawExec(h, "PRAGMA journal_mode=WAL") && RawExec(h, "PRAGMA wal_autocheckpoint=0") &&
                  sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK &&
                  RawExec(h, "CREATE TABLE t(x); INSERT INTO t VALUES(1); PRAGMA user_version=14");
        sqlite3_close_v2(h);
        const std::string mainBytes = ReadAll(p);
        const unsigned hdr = mainBytes.size() >= 64 ? (unsigned char)mainBytes[63] : 255u;
        Check(ok && Exists(p + "-wal") && hdr == 0, "WAL-only fixture: main header user_version 0, v14 in the -wal",
              "hdr=" + std::to_string(hdr));
        ExpectRefused(p, Error::SchemaUpgradeRequired, "v14 only in WAL");
        // Positive control: the same construction at 15 opens (the effective version is read from the WAL).
        const std::string q = P("walonly15.db");
        h = nullptr;
        ok = sqlite3_open_v2(q.c_str(), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK &&
             RawExec(h, "PRAGMA journal_mode=WAL") && RawExec(h, "PRAGMA wal_autocheckpoint=0") &&
             sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK;
        sqlite3_close_v2(h);
        {
            auto db = Database::OpenAtVersionForTest(q, 15);  // header -> 15 through the WAL only (no checkpoint below)
            ok = ok && db.ok();
            if (ok) {
                RawExec(db.value()->Handle(), "PRAGMA wal_autocheckpoint=0");
                sqlite3_db_config(db.value()->Handle(), SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr);
            }
        }
        const std::string qb = ReadAll(q);
        Check(ok && Exists(q + "-wal") && qb.size() >= 64 && qb[63] == 0, "WAL-only v15 fixture: main header 0, v15 in the -wal");
        { auto db = Database::Open(q); Check(db.ok() && db.value()->SchemaVersion() == 15, "v15 only in WAL opens (WAL parsed)"); }
    }
    // v0 with tables (not fresh): refused, never initialized over.
    {
        const std::string p = P("v0tables.db");
        sqlite3* h = nullptr;
        const bool ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK &&
                        RawExec(h, "CREATE TABLE foreign_app(x); INSERT INTO foreign_app VALUES(7)");
        sqlite3_close_v2(h);
        Check(ok && RawUserVersion(p) == 0, "v0-with-tables fixture built");
        ExpectRefused(p, Error::Io, "v0 with tables");
    }
    // corrupt header (full page of garbage) and a non-zero file shorter than a header.
    {
        const std::string p = P("corrupt.db");
        WriteAll(p, std::string(4096, '\x5a'));
        ExpectRefused(p, Error::Io, "corrupt header");
        const std::string s = P("short.db");
        WriteAll(s, std::string("SQLite format 3\0", 16) + std::string(20, '\0'));
        ExpectRefused(s, Error::Io, "short non-zero file");
    }
    // reviewer fixture shape: v14 + data only in a pending WAL, -shm present and absent.
    for (bool keepShm : {true, false}) {
        const std::string p = P(keepShm ? "pend_shm.db" : "pend_noshm.db");
        Check(MakePendingWalV14(p, keepShm), std::string("pending-WAL v14 fixture (shm ") + (keepShm ? "present)" : "absent)"));
        ExpectRefused(p, Error::SchemaUpgradeRequired, std::string("pending-WAL v14, shm ") + (keepShm ? "present" : "absent"));
    }
    // Invalid-WAL policy (documented in Persistence.cpp): a -wal whose header is invalid is ignored exactly as SQLite
    // ignores it; the main header decides. v14 + garbage -wal: still refused, nothing changes.
    {
        const std::string p = P("badwal14.db");
        Check(MakeSqliteAt(p, 14), "bad-WAL v14 fixture");
        WriteAll(p + "-wal", std::string(4096 + 32, '\x33'));
        ExpectRefused(p, Error::SchemaUpgradeRequired, "v14 + invalid -wal");
        const std::string q = P("badwal15.db");
        Check(MakeSqliteAt(q, 15), "bad-WAL v15 fixture");
        WriteAll(q + "-wal", std::string(4096 + 32, '\x33'));
        { auto db = Database::Open(q); Check(db.ok() && db.value()->SchemaVersion() == 15, "v15 + invalid -wal opens (WAL ignored, as SQLite)"); }
    }
    // C3f follow-up: main header AT 15 with a committed WAL whose page 1 says 16 (newer schema). The WAL is always
    // scanned, so this is refused before any open; -shm present and absent; main + sidecars byte/existence identical.
    // Control: main 15 + committed WAL page 1 at 15 opens.
    for (bool keepShm : {true, false}) {
        const std::string tag = keepShm ? "main15_wal16_shm" : "main15_wal16_noshm";
        const std::string p = P(tag + ".db");
        Check(MakeSqliteAt(p, 15) && !Exists(p + "-wal"), tag + ": closed v15 base");
        sqlite3* h = nullptr;
        bool ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
                  RawExec(h, "PRAGMA journal_mode=WAL") && RawExec(h, "PRAGMA wal_autocheckpoint=0") &&
                  sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK &&
                  RawExec(h, "PRAGMA user_version=16");
        sqlite3_close_v2(h);
        std::error_code ec;
        if (!keepShm) fs::remove(p + "-shm", ec);
        const std::string m = ReadAll(p);
        Check(ok && m.size() >= 64 && (unsigned char)m[63] == 15 && Exists(p + "-wal") && Exists(p + "-shm") == keepShm,
              tag + ": main header 15, user_version 16 committed only in the -wal");
        const Error want = 16 > detail::LatestSchemaVersion() ? Error::Io : Error::SchemaTooNew;
        ExpectRefused(p, want, tag);
    }
    {
        const std::string p = P("main15_wal15.db");
        Check(MakeSqliteAt(p, 15), "main15_wal15: closed v15 base");
        sqlite3* h = nullptr;
        bool ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK &&
                  RawExec(h, "PRAGMA journal_mode=WAL") && RawExec(h, "PRAGMA wal_autocheckpoint=0") &&
                  sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK &&
                  RawExec(h, "PRAGMA user_version=15; CREATE TABLE ctl(x); INSERT INTO ctl VALUES(1)");
        sqlite3_close_v2(h);
        Check(ok && Exists(p + "-wal"), "main15_wal15: committed WAL page 1 at 15");
        auto db = Database::Open(p);
        Check(db.ok() && db.value()->SchemaVersion() == 15, "main 15 + committed WAL page 1 at 15 opens");
    }
    // Large and sparse WALs are streamed frame by frame (bounded memory).
    {
        const std::string p = P("bigwal.db");
        Check(MakePendingWalV14(p, true), "large-WAL fixture base");
        sqlite3* h = nullptr;
        bool ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK && RawExec(h, "PRAGMA wal_autocheckpoint=0") &&
                  sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK &&
                  RawExec(h, "CREATE TABLE big(b); INSERT INTO big SELECT randomblob(1000) FROM generate_series(1, 40000)");
        sqlite3_close_v2(h);
        if (!ok) {  // generate_series may be absent: recursive CTE instead
            h = nullptr;
            ok = sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK && RawExec(h, "PRAGMA wal_autocheckpoint=0") &&
                 sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK &&
                 RawExec(h, "CREATE TABLE IF NOT EXISTS big(b); WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 40000)"
                            " INSERT INTO big SELECT randomblob(1000) FROM c");
            sqlite3_close_v2(h);
        }
        std::error_code ec;
        const auto ws = fs::file_size(p + "-wal", ec);
        Check(ok && ws > 40u * 1000u * 1000u, "large pending WAL built (> 40 MB)", std::to_string(ws));
        ExpectRefused(p, Error::SchemaUpgradeRequired, "large pending WAL");
        // Main 15 + > 40 MB committed WAL (page 1 at 15): opens; time of the always-on WAL scan (probe only).
        const std::string r = P("bigwal15.db");
        Check(MakeSqliteAt(r, 15), "large-WAL v15 fixture base");
        h = nullptr;
        ok = sqlite3_open_v2(r.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK && RawExec(h, "PRAGMA journal_mode=WAL") &&
             RawExec(h, "PRAGMA wal_autocheckpoint=0") && sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) == SQLITE_OK &&
             RawExec(h, "CREATE TABLE big(b); WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 40000)"
                        " INSERT INTO big SELECT randomblob(1000) FROM c");
        sqlite3_close_v2(h);
        const auto ws15 = fs::file_size(r + "-wal", ec);
        Check(ok && ws15 > 40u * 1000u * 1000u, "large committed WAL on main 15 built (> 40 MB)", std::to_string(ws15));
        {
            const auto s0 = std::chrono::steady_clock::now();
            auto db = Database::Open(r);
            const auto ms15 = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - s0).count();
            std::printf("TIMING: main15 + %llu-byte WAL: Database::Open (incl. full WAL scan) %lld ms\n",
                        (unsigned long long)ws15, (long long)ms15);
            Check(db.ok() && db.value()->SchemaVersion() == 15, "main 15 + large committed WAL opens");
        }
        const std::string q = P("sparsewal.db");
        Check(MakeSqliteAt(q, 14), "sparse-WAL fixture");
        { std::ofstream(q + "-wal", std::ios::binary); }
        fs::resize_file(q + "-wal", uintmax_t(256) << 20, ec);  // 256 MiB of zeros (sparse where supported)
        Check(!ec, "sparse 256 MiB -wal created");
        const auto t0 = std::chrono::steady_clock::now();
        { auto db = Database::Open(q); Check(!db.ok() && db.error() == Error::SchemaUpgradeRequired, "v14 + sparse 256 MiB -wal refused"); }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        Check(ms < 2000, "sparse -wal is not read past its invalid header (probe time)", std::to_string(ms) + " ms");
        Check(fs::file_size(q + "-wal", ec) == (uintmax_t(256) << 20) && !Exists(q + "-shm") && RawUserVersion(q) == 14,
              "sparse -wal case: nothing changed");
        fs::remove(q + "-wal", ec);
        fs::remove(q + "-shm", ec);
    }
}

// ---------------- processes ----------------
static std::string FindServer()
{
#ifdef _WIN32
    const char* exe = "MMOGameServer.exe";
#else
    const char* exe = "MMOGameServer";
#endif
    for (const char* sub : {"", "Debug", "Release", "RelWithDebInfo", "MinSizeRel"}) {
        fs::path c = fs::path(MMO_BINARY_ROOT) / sub / exe;
        if (Exists(c.string())) return c.string();
    }
    return "";
}
static int RunCmd(const std::string& cmd)
{
#ifdef _WIN32
    return std::system(("\"" + cmd + "\"").c_str());
#else
    int rc = std::system(cmd.c_str());
    if (rc != -1 && WIFEXITED(rc)) rc = WEXITSTATUS(rc);
    return rc;
#endif
}
static int RunServer(const std::string& exe, const std::string& db, const std::string& extra, const std::string& log)
{
    return RunCmd("\"" + exe + "\" --db \"" + db + "\" --port 39517 --kdf-iterations 1000 " + extra + " > \"" + log + "\" 2>&1");
}
static void SetEnv(const char* k, const std::string& v)
{
#ifdef _WIN32
    _putenv_s(k, v.c_str());
#else
    if (v.empty()) unsetenv(k); else setenv(k, v.c_str(), 1);
#endif
}
static int RunUpgrade(const std::string& exe, const std::string& db, const std::string& dir, const std::string& name,
                      const std::string& log, bool injectFailure = false, const std::string& swapAt = "")
{
    SetEnv("MMO_TEST_UPGRADE_FAIL_AFTER_BACKUP", injectFailure ? "1" : "");
    SetEnv("MMO_TEST_UPGRADE_SWAP_DIR", swapAt);
    const int rc = RunCmd("\"" + exe + "\" --upgrade-schema \"" + db + "\" --backup-dir \"" + dir + "\"" +
                          (name.empty() ? std::string() : " --backup-name " + name) + " > \"" + log + "\" 2>&1");
    SetEnv("MMO_TEST_UPGRADE_FAIL_AFTER_BACKUP", "");
    SetEnv("MMO_TEST_UPGRADE_SWAP_DIR", "");
    return rc;
}

static bool MakePrivateDir(const std::string& d)
{
    std::string why;
    return upgrade::CreatePrivateDirectory(d, why);
}
// A directory that is NOT private: POSIX mode 0755; Windows protected DACL that also grants Everyone full access.
static bool MakeOpenDir(const std::string& d)
{
#ifdef _WIN32
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;OICI;FA;;;OW)(A;OICI;FA;;;WD)", SDDL_REVISION_1, &sd, nullptr))
        return false;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    const BOOL ok = CreateDirectoryW(fs::path(d).wstring().c_str(), &sa);
    LocalFree(sd);
    return ok != 0;
#else
    return mkdir(d.c_str(), 0700) == 0 && chmod(d.c_str(), 0755) == 0;
#endif
}
// A link to a private directory: POSIX symlink; Windows junction (mklink /J, no privilege needed).
static bool MakeLinkDir(const std::string& link, const std::string& target)
{
#ifdef _WIN32
    return RunCmd("cmd /c mklink /J \"" + link + "\" \"" + target + "\" > NUL 2>&1") == 0 && Exists(link);
#else
    return symlink(target.c_str(), link.c_str()) == 0;
#endif
}

static void UpgradeFailureCase(const std::string& exe, const std::string& label, const std::string& dir, const std::string& name,
                               bool inject, bool expectBackupKept)
{
    const std::string db = P("up_" + label + ".db");
    Check(MakeSqliteAt(db, 14), "upgrade/" + label + ": v14 fixture");
    const Snapshot before = Snapshot::Of(db);
    const std::string log = P("up_" + label + ".log");
    const int rc = RunUpgrade(exe, db, dir, name, log, inject);
    const std::string out = ReadAll(log);
    Check(rc != 0 && out.find("[UPGRADE] FAILED") != std::string::npos, "upgrade/" + label + ": exit non-zero", "rc=" + std::to_string(rc) + " " + out);
    const Snapshot after = Snapshot::Of(db);
    Check(after == before, "upgrade/" + label + ": source + sidecars byte-identical", before.Describe() + "-> " + after.Describe());
    Check(RawUserVersion(db) == 14, "upgrade/" + label + ": source still v14");
    if (expectBackupKept) {
        const std::string b = (fs::path(dir) / name).string();
        Check(Exists(b) && RawUserVersion(b) == 14, "upgrade/" + label + ": partial backup kept (v14)");
    }
}

static void ProcessCases()
{
    const std::string exe = FindServer();
    if (exe.empty()) { Check(false, "MMOGameServer binary found next to the build"); return; }
    // happy path
    {
        const std::string db = P("up_ok.db"), dir = P("bk_ok");
        Check(MakeSqliteAt(db, 14) && MakePrivateDir(dir), "upgrade/ok: fixtures");
        const std::string log = P("up_ok.log");
        const int rc = RunUpgrade(exe, db, dir, "b.db", log);
        const std::string out = ReadAll(log);
        const std::string b = (fs::path(dir) / "b.db").string();
        Check(rc == 0, "upgrade/ok: exit 0", out);
        Check(out.find(b) != std::string::npos && out.find("logical_sha256=") != std::string::npos, "upgrade/ok: prints backup path + digest");
        Check(RawUserVersion(db) == 15, "upgrade/ok: source now 15");
        Check(RawUserVersion(b) == 14, "upgrade/ok: backup is v14");
        { auto d = Database::Open(db); Check(d.ok() && d.value()->SchemaVersion() == 15, "upgrade/ok: default open works after upgrade"); }
        {
            auto d = Database::Open(db);
            bool login = false;
            if (d.ok()) { AccountRepo a(*d.value(), 1000); login = a.VerifyLogin("c3f_user", "password1").ok(); }
            Check(login, "upgrade/ok: data survived (login)");
        }
        // the same name again is refused (never overwritten)
        const std::string b2 = ReadAll(b);
        const std::string db2 = P("up_exists.db");
        Check(MakeSqliteAt(db2, 14), "upgrade/exists: v14 fixture");
        const Snapshot before = Snapshot::Of(db2);
        const int rc2 = RunUpgrade(exe, db2, dir, "b.db", P("up_exists.log"));
        Check(rc2 != 0 && Snapshot::Of(db2) == before && RawUserVersion(db2) == 14, "upgrade/existing backup name: refused, source identical");
        Check(ReadAll(b) == b2, "upgrade/existing backup name: existing file untouched");
    }
    {
        const std::string open = P("bk_open");
        Check(MakeOpenDir(open), "upgrade/non-private: dir built");
        UpgradeFailureCase(exe, "nonprivate", open, "b.db", false, false);
        Check(!Exists((fs::path(open) / "b.db").string()), "upgrade/non-private: no backup created");
    }
    {
        const std::string target = P("bk_target"), link = P("bk_link");
        Check(MakePrivateDir(target) && MakeLinkDir(link, target), "upgrade/link: symlink/junction built");
        UpgradeFailureCase(exe, "linkdir", link, "b.db", false, false);
#ifdef _WIN32
        RunCmd("cmd /c rmdir \"" + link + "\"");
#endif
    }
    UpgradeFailureCase(exe, "missingdir", P("bk_missing"), "b.db", false, false);
    {
        const std::string dir = P("bk_inject");
        Check(MakePrivateDir(dir), "upgrade/injected: dir built");
        UpgradeFailureCase(exe, "injected", dir, "b.db", true, true);
    }
    // C3F-P01: pending-WAL sources through the REAL CLI, -shm present and absent: refused before any sqlite open;
    // main + every sidecar byte- and existence-identical.
    for (bool keepShm : {true, false}) {
        const std::string tag = keepShm ? "pend_shm" : "pend_noshm";
        const std::string db = P("up_" + tag + ".db"), dir = P("bk_" + tag);
        Check(MakePendingWalV14(db, keepShm) && MakePrivateDir(dir), "upgrade/" + tag + ": fixtures");
        const Snapshot before = Snapshot::Of(db);
        const std::string log = P("up_" + tag + ".log");
        const int rc = RunUpgrade(exe, db, dir, "b.db", log);
        const Snapshot after = Snapshot::Of(db);
        Check(rc != 0, "upgrade/" + tag + ": exit non-zero", ReadAll(log));
        Check(after == before, "upgrade/" + tag + ": main + sidecars byte/existence identical", before.Describe() + "-> " + after.Describe());
        Check(!Exists((fs::path(dir) / "b.db").string()), "upgrade/" + tag + ": no backup created");
    }
    // C3f follow-up: RELATIVE database path and backup dir (process cwd = test dir). The read-only verification
    // must open the cwd-relative backup, not a root-anchored one.
    {
        const std::string dir = P("bk_rel"), dirInj = P("bk_rel_inj");
        Check(MakeSqliteAt(P("up_rel.db"), 14) && MakeSqliteAt(P("up_rel_inj.db"), 14) && MakePrivateDir(dir) && MakePrivateDir(dirInj),
              "upgrade/relative: fixtures");
#ifdef _WIN32
        const std::string cd = "cd /d \"" + g_dir + "\" && ";
#else
        const std::string cd = "cd \"" + g_dir + "\" && ";
#endif
        const int rc = RunCmd(cd + "\"" + exe + "\" --upgrade-schema up_rel.db --backup-dir bk_rel --backup-name b.db > up_rel.log 2>&1");
        const std::string out = ReadAll(P("up_rel.log"));
        const std::string b = (fs::path(dir) / "b.db").string();
        Check(rc == 0 && out.find("[UPGRADE] OK") != std::string::npos, "upgrade/relative: exit 0", out);
        Check(RawUserVersion(P("up_rel.db")) == 15 && RawUserVersion(b) == 14, "upgrade/relative: source 15, backup v14 in the cwd-relative dir");
        const Snapshot before = Snapshot::Of(P("up_rel_inj.db"));
        SetEnv("MMO_TEST_UPGRADE_FAIL_AFTER_BACKUP", "1");
        const int rc2 = RunCmd(cd + "\"" + exe + "\" --upgrade-schema up_rel_inj.db --backup-dir bk_rel_inj --backup-name b.db > up_rel_inj.log 2>&1");
        SetEnv("MMO_TEST_UPGRADE_FAIL_AFTER_BACKUP", "");
        const std::string out2 = ReadAll(P("up_rel_inj.log"));
        Check(rc2 != 0 && out2.find("backup verified") != std::string::npos && out2.find("injected test failure") != std::string::npos,
              "upgrade/relative refusal: backup verified read-only, then refused", out2);
        Check(Snapshot::Of(P("up_rel_inj.db")) == before && RawUserVersion(P("up_rel_inj.db")) == 14,
              "upgrade/relative refusal: source + sidecars byte-identical, still v14");
        Check(RawUserVersion((fs::path(dirInj) / "b.db").string()) == 14, "upgrade/relative refusal: backup kept (v14)");
    }
    // C3F-P02: the backup directory is swapped by an attacker (test seam) before the create / during the backup.
    for (const char* at : {"before_create", "during_backup"}) {
        const std::string tag = std::string("swap_") + at;
        const std::string db = P("up_" + tag + ".db"), dir = P("bk_" + tag);
        Check(MakeSqliteAt(db, 14) && MakePrivateDir(dir), "upgrade/" + tag + ": fixtures");
        const Snapshot before = Snapshot::Of(db);
        const std::string log = P("up_" + tag + ".log");
        const int rc = RunUpgrade(exe, db, dir, "b.db", log, false, at);
        const std::string out = ReadAll(log);
#ifdef _WIN32
        // The held directory handle has no FILE_SHARE_DELETE: the rename itself is refused by the OS.
        Check(out.find("test swap blocked") != std::string::npos && !Exists(dir + ".swapped"),
              "upgrade/" + tag + ": swap of the held directory blocked by the OS", out);
        Check(rc == 0 && RawUserVersion(db) == 15, "upgrade/" + tag + ": upgrade proceeds in the held directory", out);
#else
        Check(out.find("test swap done") != std::string::npos, "upgrade/" + tag + ": directory swapped", out);
        Check(rc != 0 && out.find("no longer names the checked directory") != std::string::npos,
              "upgrade/" + tag + ": refused (directory identity changed)", out);
        Check(Snapshot::Of(db) == before && RawUserVersion(db) == 14, "upgrade/" + tag + ": source byte-identical v14");
#endif
    }
    // server on a v14 file: refused, unchanged; after the upgrade it starts (then exits 2 on the unknown fixture item,
    // which is validated right after "[PERSIST] ready").
    {
        const std::string db = P("srv_v14.db"), dir = P("bk_srv");
        Check(MakeSqliteAt(db, 14) && MakePrivateDir(dir), "server: fixtures");
        const Snapshot before = Snapshot::Of(db);
        const std::string log = P("srv_v14.log");
        const int rc = RunServer(exe, db, "", log);
        const std::string out = ReadAll(log);
        Check(rc != 0, "server: v14 -> non-zero exit", "rc=" + std::to_string(rc));
        Check(out.find("SchemaUpgradeRequired") != std::string::npos && out.find("--upgrade-schema") != std::string::npos,
              "server: message names the upgrade command", out);
        Check(Snapshot::Of(db) == before, "server: v14 file + sidecars byte-identical");
        Check(RunUpgrade(exe, db, dir, "", P("srv_up.log")) == 0, "server: upgrade (default backup name) exit 0", ReadAll(P("srv_up.log")));
        // R-07 L2: the upgrade writes the identity row and prints db_instance_id; the default Legacy route is capped
        // (Legacy15 refuses an identity row), so the upgraded file is started with its trusted id (capped V15 Exact).
        const std::string upOut = ReadAll(P("srv_up.log"));
        const size_t at = upOut.find("db_instance_id=");
        std::string upId;
        if (at != std::string::npos)
            for (size_t i = at + 15; i < upOut.size() && (std::isalnum((unsigned char)upOut[i]) || upOut[i] == '-' || upOut[i] == '_'); ++i)
                upId += upOut[i];
        Check(!upId.empty(), "server: upgrade printed db_instance_id", upOut);
        const std::string logNoId = P("srv_v15_noid.log");
        RunServer(exe, db, "--fixture-drop-item 4000000000", logNoId);
        Check(ReadAll(logNoId).find("[PERSIST] ready") == std::string::npos,
              "server: upgraded (identified) db without --db-instance-id refused", ReadAll(logNoId));
        const std::string log2 = P("srv_v15.log");
        RunServer(exe, db, "--db-instance-id " + upId + " --fixture-drop-item 4000000000", log2);
        const std::string out2 = ReadAll(log2);
        Check(out2.find("[PERSIST] ready") != std::string::npos && out2.find("schema=15") != std::string::npos,
              "server: starts on the upgraded db at schema 15", out2);
    }
}

// ---------------- PostgreSQL ----------------
#ifdef MMO_C3F_PG
struct PgState {
    std::string rels;
    int64_t version = -1;
    std::string xmin;
    bool operator==(const PgState& o) const { return rels == o.rels && version == o.version && xmin == o.xmin; }
};
static PgState Snap(pg::Conn& a, const std::string& schema)
{
    PgState s;
    auto r = a.Exec("SELECT coalesce(string_agg(c.relname||':'||c.relkind||':'||c.relnatts, ',' ORDER BY c.relname), '') FROM pg_class c "
                    "JOIN pg_namespace n ON n.oid=c.relnamespace WHERE n.nspname=$1", {pg::Param::T(schema)});
    if (r.Ok() && r.Rows() == 1) s.rels = r.Text(0, 0);
    auto v = a.Exec("SELECT max(version), string_agg(xmin::text, ',') FROM " + schema + ".mmo_schema_version");
    if (v.Ok() && v.Rows() == 1 && !v.IsNull(0, 0)) { s.version = v.I(0, 0); s.xmin = v.Text(0, 1); }
    return s;
}

static void PgCases()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) { std::printf("NOT TESTED: PostgreSQL cases (MMO_PG_CONNINFO not set)\n"); return; }
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { Check(false, "pg: admin connect", err); return; }
    std::mt19937_64 rng(uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()) ^ uint64_t(MMO_GETPID()));
    const std::string tag = std::to_string(MMO_GETPID()) + "_" + std::to_string(rng() % 1000000);
    auto info = [&](const std::string& s) { return std::string(base) + " options='-csearch_path=" + s + "'"; };
    const std::string s14 = "mmo_test_c3f_v14_" + tag, sFresh = "mmo_test_c3f_fresh_" + tag;
    if (admin->Run("CREATE SCHEMA " + s14)) {
        { auto c = pg::Conn::Open(info(s14), err); Check(c && store::ApplyPgSchemaUpTo(*c, 14, err), "pg: v14 fixture built", err); }
        const PgState before = Snap(*admin, s14);
        Check(before.version == 14, "pg: fixture at 14");
        err.clear();
        { auto g = store::PgGameStore::Open(info(s14), 1000, err); Check(!g && err.find("SchemaUpgradeRequired") == 0, "pg: PgGameStore::Open(v14) refused", err); }
        err.clear();
        { auto w = store::OpenWorldStore("postgres:" + info(s14), err); Check(!w && err.find("SchemaUpgradeRequired") != std::string::npos, "pg: factory OpenWorldStore(v14) refused", err); }
        err.clear();
        { auto c = pg::Conn::Open(info(s14), err); Check(c && !store::ApplyPgSchema(*c, err) && err.find("SchemaUpgradeRequired") == 0, "pg: ApplyPgSchema(v14) refused", err); }
        Check(Snap(*admin, s14) == before, "pg: v14 refusal left the catalog + version row (xmin) unchanged");
        // The REAL MMOGameServer --upgrade-schema process (password only via PGPASSWORD / PGPASSFILE in the env).
        const std::string exe = FindServer();
        const std::string url = "postgres:" + info(s14);
        const int rcNo = RunCmd("\"" + exe + "\" --upgrade-schema \"" + url + "\" > \"" + P("pg_noflag.log") + "\" 2>&1");
        Check(!exe.empty() && rcNo != 0, "pg process: upgrade refused without --confirm-pg-backup-taken", ReadAll(P("pg_noflag.log")));
        Check(Snap(*admin, s14) == before, "pg process: refused upgrade changed nothing");
        const int rcYes = RunCmd("\"" + exe + "\" --upgrade-schema \"" + url + "\" --confirm-pg-backup-taken > \"" + P("pg_flag.log") + "\" 2>&1");
        Check(rcYes == 0, "pg process: upgrade with the flag exits 0", ReadAll(P("pg_flag.log")));
        Check(Snap(*admin, s14).version == 15, "pg: schema now 15");
        { auto g = store::PgGameStore::Open(info(s14), 1000, err); Check(g && g->SchemaVersion() == 15, "pg: default open works after upgrade", err); }
    } else Check(false, "pg: create v14 schema", admin->LastError());
    if (admin->Run("CREATE SCHEMA " + sFresh)) {
        { auto g = store::PgGameStore::Open(info(sFresh), 1000, err); Check(g && g->SchemaVersion() == 15, "pg: fresh default open creates 15", err); }
    } else Check(false, "pg: create fresh schema", admin->LastError());
    for (const std::string& s : {s14, sFresh}) admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE");
}
#endif

int main(int argc, char** argv)
{
    const std::string root = argc > 1 ? argv[1] : ".";
    g_dir = (fs::path(root) / ("c3f_schema_pin_" + std::to_string(MMO_GETPID()))).string();
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);
    Check(kProductionSchemaVersion == 15, "production schema constant is 15");
    SqliteCases();
    ProcessCases();
#ifdef MMO_C3F_PG
    PgCases();
#else
    std::printf("NOT TESTED: PostgreSQL cases (built without libpq)\n");
#endif
    std::printf("c3f_schema_pin_tests: %d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(g_dir, ec);
    return g_fail == 0 ? 0 : 1;
}
