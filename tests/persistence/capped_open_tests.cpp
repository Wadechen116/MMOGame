// v15 phase 3 C1 tests (plan .claude/proposals/v15-phase3-opencapped-plan-R2.md §5/§7/§8 + R1 §3/§7), SQLite only.
// Usage: capped_open_tests <work dir>. Every case owns fresh DB files under <work dir>/capped_open_<pid>/ and removes
// them when the run passes. Each test prints "PASS: <id>" / "FAIL: <id>" / "NOT TESTED: <id> (<reason>)".
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "IWorldStore.h"
#include "PartyAuthorityStore.h"
#include "Persistence.h"
#include "WorldStore.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>
#include <tuple>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
using deploy::FileDeployLock;
using deploy::LockStatus;
using offline::OfflineStatus;

// Fixture setup must fail the test, never feed an invalid fixture to negative cases.
struct FixtureFailure {};

static int g_fail = 0, g_pass = 0, g_nt = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}
static void NotTested(const std::string& name, const std::string& why)
{
    ++g_nt;
    std::printf("NOT TESTED: %s (%s)\n", name.c_str(), why.c_str());
}

static std::string g_dir;
static int g_seq = 0;
static std::string NewPath(const std::string& tag) { return g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db"; }

static bool Exists(const std::string& p) { std::error_code ec; return fs::exists(fs::u8path(p), ec); }
static std::string Bytes(const std::string& p)
{
    std::ifstream in(fs::u8path(p), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
// Main file bytes + side-file existence (the WAL/-shm/-journal files SQLite may create on a read are accounted for).
static std::string Snapshot(const std::string& p)
{
    std::string s = Bytes(p);
    for (const char* sfx : {"-wal", "-shm", "-journal"}) s += Exists(p + sfx) ? std::string("|1") + sfx : std::string("|0") + sfx;
    return s;
}

// Raw out-of-band SQL connection (the "owner" / an attacker / a non-cooperative writer).
struct Raw {
    sqlite3* h = nullptr;
    explicit Raw(const std::string& p) { sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr); sqlite3_busy_timeout(h, 5000); }
    ~Raw() { sqlite3_close_v2(h); }
    std::string Exec(const std::string& sql)  // "" on success, else the error message
    {
        char* err = nullptr;
        int rc = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err);
        std::string m = rc == SQLITE_OK ? "" : (err ? err : "error");
        sqlite3_free(err);
        return m;
    }
    std::string Text(const std::string& sql)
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
};

static std::unique_ptr<FileDeployLock> Lock(const std::string& db, deploy::LockMode m)
{
    LockStatus st;
    std::string e;
    auto l = FileDeployLock::Acquire(db, m, st, e);
    if (!l) {
        Check(false, "fixture/lock-required", db + " " + deploy::ToString(st) + " " + e);
        throw FixtureFailure{};
    }
    return l;
}
static std::unique_ptr<FileDeployLock> Shared(const std::string& db) { return Lock(db, deploy::LockMode::Shared); }
static std::unique_ptr<FileDeployLock> Excl(const std::string& db) { return Lock(db, deploy::LockMode::Exclusive); }

// Cache only closed canonical setup images. Cases never receive a template path/handle.
struct FixtureTemplate { std::string path, sha256; };
using FixtureKey = std::tuple<int, bool, std::string>;
static std::map<FixtureKey, FixtureTemplate> g_templates;
static void FixtureRequire(bool ok, const std::string& name, const std::string& detail = "")
{
    if (!ok) { Check(false, "fixture/" + name, detail); throw FixtureFailure{}; }
}
static std::string FixtureHash(const std::string& path)
{
    std::ifstream file(fs::u8path(path), std::ios::binary);
    FixtureRequire(file.is_open(), "hash-open", path);
    std::ostringstream bytes; bytes << file.rdbuf();
    const std::string data = bytes.str();
    std::error_code error;
    const auto size = fs::file_size(fs::u8path(path), error);
    FixtureRequire(!file.bad() && !bytes.fail() && !error && !data.empty() && data.size() == size,
                   "hash-read", path);
    try {
        const auto hash = crypto::Sha256(reinterpret_cast<const uint8_t*>(data.data()), data.size());
        return crypto::ToHex(hash.data(), hash.size());
    } catch (const crypto::CryptoError& error) {
        FixtureRequire(false, "hash-backend", error.what());
        return {};  // FixtureRequire always throws on false.
    }
}
static void NoPendingFixtureWal(const std::string& path)
{
    std::error_code error;
    const bool journal = fs::exists(fs::u8path(path + "-journal"), error);
    FixtureRequire(!error && !journal, "pending-journal", path);
    const bool wal = fs::exists(fs::u8path(path + "-wal"), error);
    FixtureRequire(!error, "wal-stat", path);
    if (wal) {
        const auto bytes = fs::file_size(fs::u8path(path + "-wal"), error);
        FixtureRequire(!error && bytes == 0, "pending-wal", path);
    }
}
// Reject every existing destination entry, including dangling symlinks and stat errors.
// The caller holds the destination deployment lock before this preflight.
struct FixtureDestinationConflict {};
static bool FixtureDestinationEmpty(const std::string& path)
{
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        std::error_code error;
        const auto status = fs::symlink_status(fs::u8path(path + suffix), error);
        if (status.type() != fs::file_type::not_found ||
            (error && error != std::errc::no_such_file_or_directory)) return false;
    }
    return true;
}
static const FixtureTemplate& TemplateFor(int version, bool identified, const std::string& id)
{
    const FixtureKey key{version, identified, id};
    const auto found = g_templates.find(key);
    if (found != g_templates.end()) return found->second;
    const std::string folder = g_dir + "/templates";
    std::error_code error;
    fs::create_directories(fs::u8path(folder), error);
    FixtureRequire(!error, "template-directory", error.message());
    const std::string path = folder + "/canonical_" + std::to_string(g_templates.size()) + ".db";
    std::string sealedHash;
    {
        auto lock = Excl(path);
        FixtureRequire(FixtureDestinationEmpty(path), "template-create-new", path);
        std::unique_ptr<Database> db;
        if (identified) {
            const auto status = offline::InitFresh(path, *lock, version, DbIdentity::Exact(id), "capped_open_tests", db);
            FixtureRequire(status == OfflineStatus::Ok && db, "init-fresh", offline::ToString(status));
        } else {
            // InitFresh deliberately refuses13 and legacy15. Keep the original genuine migration opener.
            auto opened = Database::OpenAtVersionForTest(path, version);
            FixtureRequire(opened.ok(), "open-at-version", std::to_string(version));
            db = std::move(opened.value());
        }
        FixtureRequire(db && db->SchemaVersion() == version && sqlite3_get_autocommit(db->Handle()),
                       "template-state", path);
        int frames = -1, completed = -1;
        FixtureRequire(sqlite3_wal_checkpoint_v2(db->Handle(), nullptr, SQLITE_CHECKPOINT_TRUNCATE,
                                               &frames, &completed) == SQLITE_OK,
                       "template-checkpoint", path);
        db.reset();
        NoPendingFixtureWal(path);
        sealedHash = FixtureHash(path);
    }  // No cached Database or lock survives template setup.
    return g_templates.emplace(key, FixtureTemplate{path, sealedHash}).first->second;
}
static std::string CloneFixtureTo(const std::string& path, int version, bool identified, const std::string& id)
{
    const auto& source = TemplateFor(version, identified, id);
    {
        auto sourceLock = Excl(source.path);
        auto destinationLock = Excl(path);
        if (!FixtureDestinationEmpty(path)) throw FixtureDestinationConflict{};
        NoPendingFixtureWal(source.path);
        FixtureRequire(FixtureHash(source.path) == source.sha256, "template-source-changed", source.path);
        std::error_code error;
        const bool copied = fs::copy_file(fs::u8path(source.path), fs::u8path(path), fs::copy_options::none, error);
        FixtureRequire(copied && !error, "clone-create-new", error.message());
        FixtureRequire(FixtureHash(path) == source.sha256, "clone-hash", path);
        std::unique_ptr<Database> db;
        const auto opened = offline::OpenOfflineReadOnlyImmutable(path, *destinationLock, db);
        FixtureRequire(opened == OfflineStatus::Ok && db, "clone-open", offline::ToString(opened));
        offline::DbState state;
        FixtureRequire(offline::ReadState(*db, path, *destinationLock, state) == OfflineStatus::Ok &&
                           state.version == version && state.identityRow == identified && (!identified || state.identity == id),
                       "clone-actual-state", path);
        db.reset();
        NoPendingFixtureWal(path);
        FixtureRequire(FixtureHash(source.path) == source.sha256, "template-changed-during-clone", source.path);
    }  // Each case receives only its own closed, independently locked/verified file.
    return path;
}
static std::string CloneFixture(const std::string& tag, int version, bool identified, const std::string& id)
{
    const std::string path = NewPath(tag);
    try { return CloneFixtureTo(path, version, identified, id); }
    catch (const FixtureDestinationConflict&) {
        FixtureRequire(false, "clone-destination-not-empty", path);
        return {};  // FixtureRequire always throws on false.
    }
}
static std::string MakeAt(const std::string& tag, int version) { return CloneFixture(tag, version, false, ""); }
static const std::string kId = "test_db_instance_0001";
static const std::string kId2 = "test_db_instance_0002";
static std::string MakeIdentified(const std::string& tag, int version, const std::string& id = kId)
{
    return CloneFixture(tag, version, true, id);
}

struct OpenOut {
    std::unique_ptr<FileDeployLock> lock;
    std::unique_ptr<Database> db;
    OpenRefusal why = OpenRefusal::Io;
    std::string detail;
};
static OpenOut Capped(const std::string& p, CapPolicy pol)
{
    OpenOut o;
    o.db = OpenCappedAcquire(p, pol, o.lock, o.why, o.detail);
    return o;
}
static CapPolicy V1(DbIdentity id = DbIdentity::Legacy()) { return CapPolicy{DbMode::V1, std::move(id), false}; }
static CapPolicy V15(DbIdentity id = DbIdentity::Exact(kId)) { return CapPolicy{DbMode::V15, std::move(id), false}; }

// A refused open must leave the file bit-identical (T-nomut) and report the expected refusal.
static void ExpectRefused(const std::string& id, const std::string& p, const CapPolicy& pol, OpenRefusal want)
{
    const std::string before = Snapshot(p);
    OpenOut o = Capped(p, pol);
    const std::string after = Snapshot(p);
    Check(!o.db && o.why == want, id, std::string("got ") + ToString(o.why) + " want " + ToString(want) + " " + o.detail);
    Check(before == after, id + "/nomut", "file bytes or side files changed on refusal");
}

// ---------------------------------------------------------------- DDL / version

static void TestDdl()
{
    Check(sqlite3_libversion_number() >= 3037000, "T-strict-version",
          std::string("SQLite ") + sqlite3_libversion() + " < 3.37");
    std::string p15 = MakeAt("ddl15", 15), p14 = MakeAt("ddl14", 14);
    Raw r15(p15), r14(p14);
    Check(r15.Text("SELECT strict FROM pragma_table_list WHERE name = 'mmo_db_identity'") == "1", "T-strict-table");
    Check(r15.Text("SELECT count(*) FROM mmo_db_identity") == "0", "T-mig-15-empty", "14->15 migration must create the table EMPTY");
    Check(r15.Text("SELECT count(*) FROM sqlite_master WHERE type = 'trigger' AND name LIKE 'mmo_db_identity_no_%'") == "3",
          "T-mig-15-triggers");
    Check(r14.Text("SELECT count(*) FROM sqlite_master WHERE name = 'mmo_db_identity'") == "0", "T-mig-14-no-identity");
}

// ---------------------------------------------------------------- identity immutability (R2 §5, OC1-03)

static void TestImmutability()
{
    const std::string p = MakeIdentified("imm", 15);
    Raw r(p);
    auto row = [&] { return r.Text("SELECT k || ':' || db_instance_id || ':' || created_by FROM mmo_db_identity"); };
    const std::string orig = row();
    auto immutable = [](const std::string& e) { return e.find("identity immutable") != std::string::npos; };

    std::string e1 = r.Exec("UPDATE mmo_db_identity SET db_instance_id = '" + kId2 + "'");
    std::string e2 = r.Exec("UPDATE OR REPLACE mmo_db_identity SET db_instance_id = '" + kId2 + "'");
    Check(immutable(e1) && immutable(e2) && row() == orig, "T-id-imm-update", e1 + " / " + e2);

    std::string e3 = r.Exec("DELETE FROM mmo_db_identity");
    Check(immutable(e3) && row() == orig, "T-id-imm-delete", e3);

    std::string e4 = r.Exec("INSERT INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x')");
    std::string e5 = r.Exec("INSERT INTO mmo_db_identity VALUES(2, '" + kId2 + "', 'x')");
    Check(immutable(e4) && !e5.empty() && row() == orig && r.Text("SELECT count(*) FROM mmo_db_identity") == "1",
          "T-id-imm-second-insert", e4 + " / " + e5);

    std::string e6 = r.Exec("INSERT OR REPLACE INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x')");
    std::string e7 = r.Exec("REPLACE INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x')");
    Check(immutable(e6) && immutable(e7) && row() == orig, "T-id-imm-replace", e6 + " / " + e7);

    std::string e8 = r.Exec("INSERT INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x') "
                            "ON CONFLICT(k) DO UPDATE SET db_instance_id = excluded.db_instance_id");
    std::string e9 = r.Exec("INSERT OR IGNORE INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x')");
    std::string e10 = r.Exec("INSERT INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x') ON CONFLICT DO NOTHING");
    Check(immutable(e8) && immutable(e9) && immutable(e10) && row() == orig, "T-id-imm-upsert", e8 + " / " + e9 + " / " + e10);

    // Negative control for -replace: same fixture WITHOUT no_insert (only UPDATE/DELETE triggers). REPLACE succeeds
    // and the id changes: the REPLACE-internal delete does not fire no_delete, so no_insert is what blocks it.
    {
        const std::string c = MakeIdentified("imm_ctl", 15);
        Raw rc(c);
        std::string d = rc.Exec("DROP TRIGGER mmo_db_identity_no_insert");
        std::string e = rc.Exec("REPLACE INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'x')");
        Check(d.empty() && e.empty() && rc.Text("SELECT db_instance_id FROM mmo_db_identity") == kId2 &&
                  rc.Text("SELECT count(*) FROM sqlite_master WHERE name = 'mmo_db_identity_no_delete'") == "1",
              "T-id-imm-replace/control-without-insert-trigger", d + " / " + e);
    }
    // T-id-imm-first-insert: control, an insert into the EMPTY table (the migrator path) succeeds.
    {
        const std::string c = MakeAt("imm_first", 15);
        Raw rc(c);
        std::string e = rc.Exec("INSERT INTO mmo_db_identity VALUES(1, '" + kId + "', 'x')");
        Check(e.empty() && rc.Text("SELECT db_instance_id FROM mmo_db_identity") == kId, "T-id-imm-first-insert", e);
    }
}

// ---------------------------------------------------------------- OpenCapped refusals / accepts

static void TestOpenCapped()
{
    // AboveCap: an already-15 DB under V1 (cap 14). Negative control: OpenAtVersionForTest(14) ACCEPTS it.
    {
        const std::string p = MakeIdentified("above", 15);
        ExpectRefused("T-cap-v1-15/AboveCap", p, V1(DbIdentity::Exact(kId)), OpenRefusal::AboveCap);
        ExpectRefused("T-cap-v1-15/AboveCap-legacy", p, V1(), OpenRefusal::AboveCap);
        auto r = Database::OpenAtVersionForTest(p, 14);
        Check(r.ok() && r.value()->SchemaVersion() == 15, "T-oavt-not-cap", "OpenAtVersionForTest(14) should accept a 15 DB");
    }
    // NewerThanBuild: user_version = latest + 1.
    {
        const std::string p = MakeAt("future", 15);
        { Raw r(p); r.Exec("PRAGMA user_version = 17"); }  // schema16 step B: the build latest is now 16
        ExpectRefused("T-cap-future/V1", p, V1(), OpenRefusal::NewerThanBuild);
        ExpectRefused("T-cap-future/V15", p, V15(), OpenRefusal::NewerThanBuild);
        { Raw r(p); r.Exec("PRAGMA user_version = 16"); }  // known to the build, but above both caps
        ExpectRefused("T-cap-16/V1", p, V1(), OpenRefusal::AboveCap);
        ExpectRefused("T-cap-16/V15", p, V15(), OpenRefusal::AboveCap);
    }
    // BelowRequired + no auto-upgrade.
    {
        const std::string p = MakeAt("below", 14);
        ExpectRefused("T-cap-v15-14/BelowRequired", p, V15(), OpenRefusal::BelowRequired);
        Raw r(p);
        Check(r.Text("PRAGMA user_version") == "14", "T-id-no-autoupgrade");
    }
    // IdentityMissing: exact id configured, DB without a row (v15 empty table; v14 legacy without table).
    {
        const std::string p15 = MakeAt("missing15", 15);
        ExpectRefused("T-id-missing/v15-empty-table", p15, V15(), OpenRefusal::IdentityMissing);
        const std::string p14 = MakeAt("missing14", 14);
        ExpectRefused("T-id-legacy-v1/id-on-legacy-14", p14, V1(DbIdentity::Exact(kId)), OpenRefusal::IdentityMissing);
    }
    // IdentityMismatch (one char different) with an equal-id control on the same fixture.
    {
        const std::string p = MakeIdentified("mismatch", 15);
        std::string near = kId;
        near.back() = '9';
        ExpectRefused("T-id-mismatch", p, V15(DbIdentity::Exact(near)), OpenRefusal::IdentityMismatch);
        OpenOut ok = Capped(p, V15());
        Check(ok.db != nullptr && ok.why == OpenRefusal::None, "T-id-mismatch/control-equal-opens", ok.detail);
    }
    // Q-I1: V1 legacy (option omitted == default CapPolicy) on a legacy 14 DB opens; on an identified DB refuses.
    {
        const std::string p = MakeAt("legacy14", 14);
        OpenOut o = Capped(p, CapPolicy{});
        Check(o.db && o.why == OpenRefusal::None && o.db->SchemaVersion() == 14, "T-id-default-legacy/legacy-14-ok", o.detail);
        const std::string q = MakeIdentified("ident14", 14);
        ExpectRefused("T-id-default-legacy/legacy-on-identified-refused", q, CapPolicy{}, OpenRefusal::IdentityMismatch);
        OpenOut e = Capped(q, V1(DbIdentity::Exact(kId)));
        Check(e.db && e.why == OpenRefusal::None, "T-id-default-legacy/identified-14-exact-ok", e.detail);
    }
    // V15 + legacy is a config error; malformed id is a config error; neither touches the DB.
    {
        const std::string p = MakeIdentified("cfg", 15);
        ExpectRefused("T-id-v15-requires/legacy-config", p, V15(DbIdentity::Legacy()), OpenRefusal::Config);
        ExpectRefused("T-id-malformed/config", p, V15(DbIdentity::Exact("bad id!")), OpenRefusal::Config);
        OpenOut o = Capped(p, V15());
        Check(o.db && o.why == OpenRefusal::None && o.db->SchemaVersion() == 15, "T-id-v15-requires/exact-opens", o.detail);
    }
    // Malformed stored id (row written with the triggers/check bypassed is impossible via CHECK; simulate by a table
    // rebuilt without the CHECK): refused as IdentityMismatch even when the configured id equals it textually.
    {
        const std::string p = MakeAt("malformed", 15);
        { Raw r(p);
          r.Exec("DROP TABLE mmo_db_identity");
          r.Exec("CREATE TABLE mmo_db_identity(k INTEGER PRIMARY KEY, db_instance_id TEXT, created_by TEXT)");
          r.Exec("INSERT INTO mmo_db_identity VALUES(1, 'short', 'x')"); }
        ExpectRefused("T-id-malformed/stored", p, V15(DbIdentity::Exact(kId)), OpenRefusal::IdentityMismatch);
    }
    // V1 on 13 migrates to 14 only.
    {
        const std::string p = MakeAt("v13", 13);
        OpenOut o = Capped(p, V1());
        Check(o.db && o.db->SchemaVersion() == 14, "T-cap-v1-13-to-14", o.detail);
    }
    // Missing file: not created. Control: allowCreate (V1 + legacy) creates at 14.
    {
        const std::string p = NewPath("nofile");
        OpenOut o = Capped(p, V1());
        bool none = !Exists(p) && !Exists(p + "-wal") && !Exists(p + "-shm") && !Exists(p + "-journal");
        Check(!o.db && o.why == OpenRefusal::IdentityMissing && none, "T-nomut/missing-not-created",
              std::string(ToString(o.why)) + " " + o.detail);
        OpenOut v15 = Capped(p, V15());
        Check(!v15.db && !Exists(p), "T-nomut/missing-not-created-v15", ToString(v15.why));
        CapPolicy create = V1();
        create.allowCreate = true;
        OpenOut c = Capped(p, create);
        Check(c.db && Exists(p) && c.db->SchemaVersion() == 14, "T-nomut/missing-control-allowCreate", c.detail);
        CapPolicy bad = V15();
        bad.allowCreate = true;
        const std::string q = NewPath("nofile_cfg");
        OpenOut b = Capped(q, bad);
        Check(!b.db && b.why == OpenRefusal::Config && !Exists(q), "T-allowcreate-only-v1-legacy", ToString(b.why));
    }
    // Lock for another DB -> Config.
    {
        const std::string a = MakeAt("lock_a", 14), b = MakeAt("lock_b", 14);
        auto lb = Shared(b);
        OpenRefusal why;
        std::string d;
        auto db = OpenCapped(a, V1(), *lb, why, d);
        Check(!db && why == OpenRefusal::Config, "T-lock-wrong-db", ToString(why));
        auto la = Shared(a);
        auto ok = OpenCapped(a, V1(), *la, why, d);
        Check(ok && why == OpenRefusal::None, "T-lock-wrong-db/control", d);
    }
    // LockBusy while the exclusive deploy lock is held; control after release; refused open does not leak the lock.
    {
        const std::string p = MakeAt("busy", 14);
        {
            auto x = Excl(p);
            const std::string before = Snapshot(p);
            OpenOut o = Capped(p, V1());
            Check(!o.db && o.why == OpenRefusal::LockBusy && !o.lock, "T-lock-busy", ToString(o.why));
            Check(before == Snapshot(p), "T-lock-busy/nomut");
        }
        OpenOut o = Capped(p, V1());
        Check(o.db && o.why == OpenRefusal::None, "T-lock-busy/control-after-release", o.detail);
        // shared holders coexist (two servers); a migrator is then Busy
        OpenOut o2 = Capped(p, V1());
        LockStatus st;
        std::string e;
        auto mig = deploy::AcquireExclusive(p, st, e);
        Check(o2.db && !mig && st == LockStatus::Busy, "T-two-servers+T-lock-order/migrator-busy");
        const std::string q = MakeIdentified("noleak", 15);
        OpenOut refused = Capped(q, V1());
        auto after = deploy::AcquireExclusive(q, st, e);
        Check(!refused.db && after != nullptr, "T-open-fail-no-leak", deploy::ToString(st));
    }
}

// ---------------------------------------------------------------- per-transaction recheck (R1 §3.1)

static void TestTxRecheck()
{
    // Version bump behind a capped V1 handle: persist repos, WorldStore, PartyAuthorityStore all report OwnershipLost.
    {
        const std::string p = MakeAt("tx_ver", 14);
        OpenOut o = Capped(p, V1());
        if (!o.db) { Check(false, "T-tx-recheck/setup", o.detail); return; }
        CharacterRepo chars(*o.db);
        GuildRepo guilds(*o.db);
        AccountRepo accts(*o.db, 1000);
        store::WorldStore world(*o.db, mmo::persist::kRawHandleForTest);
        store::PartyAuthorityStore party(*o.db, mmo::persist::kRawHandleForTest);
        auto acct = accts.Create("capuser", "password1");
        auto ch = acct ? chars.Create(acct.value(), "Capper", 1) : Result<CharacterId>(Error::Io);
        // controls before the swap: domain refusal stays domain, the flag stays clear, writes commit
        Check(chars.Load(999999).error() == Error::NotFound && !o.db->OwnershipLost(), "T-ownership-vs-domain/domain-NotFound");
        auto lease = world.Acquire({1, 1, 1}, {7, 7}, 10000);
        Check(std::holds_alternative<store::Lease>(lease), "T-tx-recheck/control-world-write-commits");
        Check(party.PartyOf(1).status == store::StoreStatus::Ok, "T-tx-recheck/control-party-read-ok");
        Check(ch.ok(), "T-tx-recheck/control-character");

        { Raw r(p); r.Exec("PRAGMA user_version = 15"); }
        Raw r(p);
        const std::string regions = r.Text("SELECT count(*) FROM world_regions");
        auto g = guilds.Create(ch.ok() ? ch.value() : 1, "CapGuild");
        Check(g.error() == Error::OwnershipLost && r.Text("SELECT count(*) FROM guilds") == "0", "T-tx-recheck/version-persist",
              ToString(g.error()));
        auto w = world.Acquire({1, 1, 2}, {7, 7}, 10000);
        Check(std::holds_alternative<store::WErr>(w) && std::get<store::WErr>(w) == store::WErr::OwnershipLost &&
                  r.Text("SELECT count(*) FROM world_regions") == regions,
              "T-tx-recheck/version-world-no-write");
        auto rs = world.LoadRegion({1, 1, 1});
        Check(std::holds_alternative<store::WErr>(rs) && std::get<store::WErr>(rs) == store::WErr::OwnershipLost,
              "T-tx-recheck/version-world-read");
        Check(party.PartyOf(1).status == store::StoreStatus::OwnershipLost, "T-tx-recheck/version-party-BeginTx");
        // sticky: even after the version is restored, the handle stays lost
        r.Exec("PRAGMA user_version = 14");
        Check(o.db->OwnershipLost() && chars.Load(ch.ok() ? ch.value() : 1).error() == Error::OwnershipLost,
              "T-tx-recheck/sticky");
    }
    // Identity swap behind an identified capped handle (owner drops the triggers, deletes, reinserts another id).
    {
        const std::string p = MakeIdentified("tx_reinsert", 15);
        OpenOut o = Capped(p, V15());
        if (!o.db) { Check(false, "T-id-imm-reinsert/setup", o.detail); return; }
        store::PartyAuthorityStore party(*o.db, mmo::persist::kRawHandleForTest);
        Check(party.PartyOf(1).status == store::StoreStatus::Ok, "T-id-imm-reinsert/control-before");
        Raw r(p);
        std::string del = r.Exec("DELETE FROM mmo_db_identity");
        std::string sw = r.Exec("DROP TRIGGER mmo_db_identity_no_delete; DELETE FROM mmo_db_identity; "
                                "INSERT INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'attacker');");
        Check(!del.empty() && sw.empty() && r.Text("SELECT db_instance_id FROM mmo_db_identity") == kId2,
              "T-id-imm-reinsert/sql", del + " / " + sw);
        Check(party.PartyOf(1).status == store::StoreStatus::OwnershipLost && o.db->OwnershipLost(),
              "T-id-imm-reinsert/next-txn-OwnershipLost");
    }
    // DROP TABLE out of band -> IdentityMissing at the guard -> OwnershipLost.
    {
        const std::string p = MakeIdentified("tx_drop", 15);
        OpenOut o = Capped(p, V15());
        if (!o.db) { Check(false, "T-id-imm-drop-detected/setup", o.detail); return; }
        CharacterRepo chars(*o.db);
        Check(chars.Load(1).error() == Error::NotFound, "T-id-imm-drop-detected/control-before");
        { Raw r(p); r.Exec("DROP TABLE mmo_db_identity"); }
        Check(chars.Load(1).error() == Error::OwnershipLost, "T-id-imm-drop-detected");
    }
    // Legacy handle: an identity row appearing behind it is a mismatch too.
    {
        const std::string p = MakeAt("tx_legacy", 14);
        OpenOut o = Capped(p, V1());
        if (!o.db) { Check(false, "T-tx-recheck/legacy-setup", o.detail); return; }
        CharacterRepo chars(*o.db);
        Check(chars.Load(1).error() == Error::NotFound, "T-tx-recheck/legacy-control");
        { Raw r(p); r.Exec(std::string("CREATE TABLE mmo_db_identity(k INTEGER PRIMARY KEY, db_instance_id TEXT, created_by TEXT);"
                                       "INSERT INTO mmo_db_identity VALUES(1, '") + kId + "', 'x');"); }
        Check(chars.Load(1).error() == Error::OwnershipLost, "T-tx-recheck/legacy-identity-appears");
    }
    // An uncapped handle (Database::Open, tests only) is never guarded.
    {
        const std::string p = MakeAt("tx_uncapped", 14);
        auto db = Database::OpenAtVersionForTest(p, 14);
        CharacterRepo chars(*db.value());
        { Raw r(p); r.Exec("PRAGMA user_version = 15"); }
        Check(chars.Load(1).error() == Error::NotFound && !db.value()->OwnershipLost(), "T-tx-recheck/uncapped-unguarded");
    }
}

// ---------------------------------------------------------------- offline seam (reviewer C5 API)

// C1.1: the offline entry points verify the ACTUAL handle's main file (sqlite3_db_filename) before any statement.
static void TestOfflineHandle()
{
    const std::string a = MakeAt("off_h_a", 14), b = MakeAt("off_h_b", 14);
    std::unique_ptr<Database> dbB;
    { auto xb = Excl(b); offline::OpenOffline(b, *xb, dbB); }
    const std::string sa = Snapshot(a), sb = Bytes(b);  // b is open: compare its main file bytes
    auto xa = Excl(a);
    offline::DbState st;
    Check(dbB && offline::ReadState(*dbB, a, *xa, st) == OfflineStatus::HandleMismatch && st.version == -1,
          "T-off-handle/readstate-other-file-refused");
    Check(dbB && offline::WriteIdentity(*dbB, a, *xa, kId, "t") == OfflineStatus::HandleMismatch,
          "T-off-handle/writeidentity-other-file-refused");
    Check(dbB && offline::MigrateV14ToV15(*dbB, a, *xa, kId, "t") == OfflineStatus::HandleMismatch,
          "T-off-handle/migrate-other-file-refused");
    dbB.reset();
    Check(Snapshot(a) == sa && Bytes(b) == sb, "T-off-handle/both-files-unchanged");
    {
        auto memR = Database::OpenAtVersionForTest(":memory:", 14);
        Database* mem = memR ? memR.value().get() : nullptr;
        Check(mem && offline::ReadState(*mem, a, *xa, st) == OfflineStatus::HandleMismatch &&
                  offline::MigrateV14ToV15(*mem, a, *xa, kId, "t") == OfflineStatus::HandleMismatch &&
                  offline::WriteIdentity(*mem, a, *xa, kId, "t") == OfflineStatus::HandleMismatch,
              "T-off-handle/in-memory-refused");
    }
    Check(Snapshot(a) == sa, "T-off-handle/in-memory-a-unchanged");
    // Positive control: the exact handle still works.
    std::unique_ptr<Database> dbA;
    Check(offline::OpenOffline(a, *xa, dbA) == OfflineStatus::Ok && dbA &&
              offline::ReadState(*dbA, a, *xa, st) == OfflineStatus::Ok && st.version == 14,
          "T-off-handle/exact-handle-readstate-ok");
    Check(offline::MigrateV14ToV15(*dbA, a, *xa, kId, "t") == OfflineStatus::Ok &&
              offline::ReadState(*dbA, a, *xa, st) == OfflineStatus::Ok && st.version == 15 && st.identity == kId,
          "T-off-handle/exact-handle-migrate-ok");
}

static void TestOffline()
{
    // OpenOffline
    {
        const std::string p = MakeAt("off_open", 14), other = MakeAt("off_other", 14);
        std::unique_ptr<Database> db;
        { auto s = Shared(p);
          Check(offline::OpenOffline(p, *s, db) == OfflineStatus::NotExclusive && !db, "T-off-open/shared-refused"); }
        { auto xo = Excl(other);
          Check(offline::OpenOffline(p, *xo, db) == OfflineStatus::WrongLock && !db, "T-off-open/wrong-lock"); }
        const std::string miss = NewPath("off_missing");
        { auto xm = Excl(miss);
          Check(offline::OpenOffline(miss, *xm, db) == OfflineStatus::Missing && !Exists(miss), "T-off-open/missing-not-created"); }
        const std::string before = Bytes(p);
        auto x = Excl(p);
        Check(offline::OpenOffline(p, *x, db) == OfflineStatus::Ok && db && db->SchemaVersion() == 14, "T-off-open/ok-no-migrate");
        offline::DbState st;
        Check(offline::ReadState(*db, p, *x, st) == OfflineStatus::Ok && st.version == 14 && !st.identityTable && !st.identityRow,
              "T-off-readstate/legacy14");
        db.reset();
        Check(before == Bytes(p), "T-off-open/no-mutation");
        std::unique_ptr<Database> raw2;
        { auto x2 = Excl(other); offline::OpenOffline(other, *x2, raw2);
          Check(offline::ReadState(*raw2, other, *x, st) == OfflineStatus::WrongLock, "T-off-readstate/wrong-lock"); }
    }
    // ReadState with a shared lock on the same DB -> NotExclusive.
    {
        const std::string p = MakeIdentified("off_rs", 15);
        std::unique_ptr<Database> db;
        { auto x = Excl(p); offline::OpenOffline(p, *x, db);
          offline::DbState st;
          Check(offline::ReadState(*db, p, *x, st) == OfflineStatus::Ok && st.version == 15 && st.identityRow && st.identity == kId,
                "T-off-readstate/identified15"); }
        auto s = Shared(p);
        offline::DbState st;
        Check(offline::ReadState(*db, p, *s, st) == OfflineStatus::NotExclusive, "T-off-readstate/shared-refused");
    }
    // MigrateV14ToV15
    {
        const std::string p = MakeAt("off_mig", 14);
        std::unique_ptr<Database> db;
        { auto x = Excl(p); offline::OpenOffline(p, *x, db); }
        { auto s = Shared(p);
          Check(offline::MigrateV14ToV15(*db, p, *s, kId, "t") == OfflineStatus::NotExclusive && db->SchemaVersion() == 14,
                "T-off-migrate/shared-refused"); }
        auto x = Excl(p);
        Check(offline::MigrateV14ToV15(*db, p, *x, "bad", "t") == OfflineStatus::InvalidId && db->SchemaVersion() == 14,
              "T-off-migrate/invalid-id");
        Check(offline::MigrateV14ToV15(*db, p, *x, kId, "t") == OfflineStatus::Ok && db->SchemaVersion() == 15,
              "T-off-migrate/ok");
        offline::DbState st;
        offline::ReadState(*db, p, *x, st);
        Check(st.identityRow && st.identity == kId && st.createdBy == "t", "T-off-migrate/identity-same-tx");
        Check(offline::MigrateV14ToV15(*db, p, *x, kId, "t") == OfflineStatus::AlreadyMigrated, "T-off-migrate/rerun-already");
        Check(offline::MigrateV14ToV15(*db, p, *x, kId2, "t") == OfflineStatus::IdentityMismatch, "T-off-migrate/rerun-other-id");
        db.reset();
        x.reset();
        OpenOut o = Capped(p, V15());
        Check(o.db && o.why == OpenRefusal::None, "T-off-migrate/verify-opencapped-v15", o.detail);
    }
    // Atomicity: an object that makes the 14->15 DDL fail -> Io, still 14, no identity table.
    {
        const std::string p = MakeAt("off_atomic", 14);
        { Raw r(p); r.Exec("CREATE TABLE party_auth_presence_v15(x)"); }
        std::unique_ptr<Database> db;
        auto x = Excl(p);
        offline::OpenOffline(p, *x, db);
        OfflineStatus s = offline::MigrateV14ToV15(*db, p, *x, kId, "t");
        offline::DbState st;
        offline::ReadState(*db, p, *x, st);
        Check(s == OfflineStatus::Io && st.version == 14 && !st.identityTable, "T-migrate-atomic", offline::ToString(s));
    }
    // Wrong version: 13 -> WrongVersion.
    {
        const std::string p = MakeAt("off_v13", 13);
        std::unique_ptr<Database> db;
        auto x = Excl(p);
        offline::OpenOffline(p, *x, db);
        Check(offline::MigrateV14ToV15(*db, p, *x, kId, "t") == OfflineStatus::WrongVersion && db->SchemaVersion() == 13,
              "T-off-migrate/wrong-version");
    }
    // local-init identity on a 14 DB, then migrate with the same id keeps it.
    {
        const std::string p = MakeAt("off_wi", 14);
        std::unique_ptr<Database> db;
        auto x = Excl(p);
        offline::OpenOffline(p, *x, db);
        { auto other = MakeAt("off_wi_other", 14); auto xo = Excl(other);
          Check(offline::WriteIdentity(*db, p, *xo, kId, "t") == OfflineStatus::WrongLock, "T-off-writeid/wrong-lock"); }
        Check(offline::WriteIdentity(*db, p, *x, kId, "t") == OfflineStatus::Ok, "T-off-writeid/ok");
        Check(offline::WriteIdentity(*db, p, *x, kId, "t") == OfflineStatus::IdentityPresent, "T-off-writeid/second-refused");
        Check(offline::MigrateV14ToV15(*db, p, *x, kId2, "t") == OfflineStatus::IdentityMismatch && db->SchemaVersion() == 14,
              "T-off-migrate/local-init-other-id");
        Check(offline::MigrateV14ToV15(*db, p, *x, kId, "t") == OfflineStatus::Ok && db->SchemaVersion() == 15,
              "T-off-migrate/local-init-same-id");
    }
    {
        const std::string p = MakeAt("off_wi_sh", 14);
        std::unique_ptr<Database> db;
        { auto x = Excl(p); offline::OpenOffline(p, *x, db); }
        auto s = Shared(p);
        Check(offline::WriteIdentity(*db, p, *s, kId, "t") == OfflineStatus::NotExclusive, "T-off-writeid/shared-refused");
    }
    // InitFresh
    {
        std::unique_ptr<Database> db;
        const std::string a = NewPath("init_sh");
        { auto s = Shared(a);
          Check(offline::InitFresh(a, *s, 15, DbIdentity::Exact(kId), "t", db) == OfflineStatus::NotExclusive && !Exists(a),
                "T-off-init/shared-refused"); }
        const std::string b = NewPath("init15");
        { auto x = Excl(b);
          Check(offline::InitFresh(b, *x, 15, DbIdentity::Legacy(), "t", db) == OfflineStatus::InvalidId && !Exists(b),
                "T-off-init/15-requires-id");
          Check(offline::InitFresh(b, *x, 15, DbIdentity::Exact(kId), "t", db) == OfflineStatus::Ok && db->SchemaVersion() == 15,
                "T-off-init/15-ok");
          offline::DbState st;
          offline::ReadState(*db, b, *x, st);
          Check(st.identityRow && st.identity == kId, "T-off-init/15-identity");
          db.reset();
          Check(offline::InitFresh(b, *x, 15, DbIdentity::Exact(kId), "t", db) == OfflineStatus::Exists, "T-off-init/exists"); }
        Check(Capped(b, V15()).db != nullptr, "T-local-init/15-opens-v15");
        const std::string c = NewPath("init14id");
        { auto x = Excl(c);
          Check(offline::InitFresh(c, *x, 14, DbIdentity::Exact(kId), "t", db) == OfflineStatus::Ok && db->SchemaVersion() == 14,
                "T-off-init/14-exact"); db.reset(); }
        Check(Capped(c, V1(DbIdentity::Exact(kId))).db != nullptr && !Capped(c, V1()).db, "T-local-init/14-opens-v1-with-id");
        const std::string d = NewPath("init14legacy");
        { auto x = Excl(d);
          Check(offline::InitFresh(d, *x, 14, DbIdentity::Legacy(), "t", db) == OfflineStatus::Ok && db->SchemaVersion() == 14,
                "T-off-init/14-legacy"); db.reset(); }
        Check(Capped(d, V1()).db != nullptr, "T-off-init/14-legacy-opens-v1");
        const std::string e = NewPath("init13");
        { auto x = Excl(e);
          Check(offline::InitFresh(e, *x, 13, DbIdentity::Legacy(), "t", db) == OfflineStatus::WrongVersion && !Exists(e),
                "T-off-init/bad-version"); }
    }
}

// ---------------------------------------------------------------- source inventory (T-inv)

#ifdef MMO_SOURCE_ROOT
struct Hit { std::string file; std::string pattern; };
static const char* kOpenerPatterns[] = {"Database::Open(", "OpenAtVersionForTest(", "sqlite3_open", "SqliteGameStore::OpenUncappedForTest(",
                                        "SqliteSocialStore::OpenUncappedForTest("};
// Comments are stripped (// to end of line, /* ... */) so prose mentioning an opener is not a call site.
static std::string StripComments(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    bool str = false;
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (str) {
            out += c;
            if (c == '\\' && i + 1 < in.size()) out += in[++i];
            else if (c == '"') str = false;
            continue;
        }
        if (c == '"') { str = true; out += c; continue; }
        if (c == '\'') {  // char literal ('"', '\\'', '/'): copied verbatim, never opens a string or comment
            size_t e = i + 1;
            while (e < in.size() && in[e] != '\'' && in[e] != '\n') e += in[e] == '\\' ? 2 : 1;
            out.append(in, i, e - i + 1);
            i = e;
            continue;
        }
        if (c == '/' && i + 1 < in.size() && in[i + 1] == '/') { while (i < in.size() && in[i] != '\n') ++i; out += '\n'; continue; }
        if (c == '/' && i + 1 < in.size() && in[i + 1] == '*') {
            size_t e = in.find("*/", i + 2);
            i = e == std::string::npos ? in.size() : e + 1;
            continue;
        }
        out += c;
    }
    return out;
}
static std::map<std::string, int> Scan(const std::string& rel, const std::string& raw)
{
    const std::string text = StripComments(raw);
    std::map<std::string, int> m;
    for (const char* pat : kOpenerPatterns)
        for (size_t p = text.find(pat); p != std::string::npos; p = text.find(pat, p + 1)) ++m[rel + " " + pat];
    return m;
}
static void TestInventory()
{
    const fs::path root = fs::u8path(MMO_SOURCE_ROOT);
    std::map<std::string, int> found;
    for (const char* dir : {"Server", "Shared", "tools", "Client"}) {
        std::error_code ec;
        if (!fs::exists(root / dir, ec)) continue;
        for (auto it = fs::recursive_directory_iterator(root / dir, ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) break;
            const auto ext = it->path().extension().string();
            if (ext != ".cpp" && ext != ".h" && ext != ".hpp" && ext != ".cc") continue;
            std::string rel = fs::relative(it->path(), root, ec).generic_string();
            for (auto& kv : Scan(rel, Bytes(it->path().u8string()))) found[kv.first] += kv.second;
        }
    }
    // Allowed production references at C1. Definitions: Persistence.cpp/.h, CappedOpen.cpp (the capped opener itself).
    // LEGACY openers (plan R1 §1.1 O1/O3/O5/O7/O9/O10; demoted to ForTest and routed through OpenCapped in C3): listed
    // with exact counts, so ANY new production opener call fails this test.
    const std::map<std::string, int> allowed = {
        {"Server/Persistence/Persistence.cpp Database::Open(", 1},             // definition
        {"Server/Persistence/Persistence.cpp OpenAtVersionForTest(", 1},       // definition (test-only API)
        {"Server/Persistence/Persistence.h OpenAtVersionForTest(", 1},         // declaration (test-only API)
        {"Server/Persistence/Persistence.cpp sqlite3_open", 1},                // OpenImpl
        {"Server/Persistence/CappedOpen.cpp sqlite3_open", 1},                 // RawOpen (OpenCapped + offline seam)
        {"Server/Persistence/SqliteGameStore.cpp Database::Open(", 1},         // O5 legacy (C3)
        {"Server/Persistence/SqliteGameStore.cpp SqliteGameStore::OpenUncappedForTest(", 1},  // definition
        {"Server/Persistence/SqliteSocialStore.cpp Database::Open(", 1},       // O7 legacy (C3)
        {"Server/Persistence/SqliteSocialStore.cpp SqliteSocialStore::OpenUncappedForTest(", 1},  // definition
        {"Server/Persistence/StoreFactory.cpp Database::Open(", 2},            // O1, O3 legacy (C3)
        {"Server/Persistence/StoreFactory.cpp SqliteGameStore::OpenUncappedForTest(", 1},     // O5 legacy (C3)
        {"Server/Persistence/StoreFactory.cpp SqliteSocialStore::OpenUncappedForTest(", 1},   // O7 legacy (C3)
        {"Server/Persistence/PersistenceService.cpp SqliteGameStore::OpenUncappedForTest(", 1},  // O9 legacy (C3)
        {"Server/Services/RegistryBackendFactory.cpp Database::Open(", 1},     // O10 legacy (C3)
        {"tools/gmctl.cpp sqlite3_open", 1},  // gmctl show: SQLITE_OPEN_READONLY + mode=ro&immutable=1, never creates/migrates
    };
    bool ok = true;
    std::string diff;
    for (auto& kv : found) {
        std::printf("  inventory: %s x%d%s\n", kv.first.c_str(), kv.second, allowed.count(kv.first) ? "" : "  <-- NOT ALLOWED");
        auto a = allowed.find(kv.first);
        if (a == allowed.end() || a->second != kv.second) { ok = false; diff += kv.first + "; "; }
    }
    for (auto& kv : allowed)
        if (!found.count(kv.first)) std::printf("  inventory: allowed entry no longer present (fine, C3 removes them): %s\n", kv.first.c_str());
    for (auto& kv : found)
        if (kv.first.find("OpenAtVersionForTest(") != std::string::npos && kv.first.rfind("Server/Persistence/Persistence.", 0) != 0) {
            ok = false;
            diff += "production OpenAtVersionForTest: " + kv.first + "; ";
        }
    Check(ok, "T-inv", diff);
    // Test-only openers (informational: tests/ may use Database::Open / OpenAtVersionForTest freely).
    int testFiles = 0;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root / "tests", ec); it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (it->path().extension() != ".cpp" && it->path().extension() != ".h") continue;
        const std::string t = Bytes(it->path().u8string());
        if (t.find("OpenAtVersionForTest(") != std::string::npos || t.find("Database::Open(") != std::string::npos) ++testFiles;
    }
    std::printf("  inventory: %d test files use the test-only openers (allowed)\n", testFiles);
    // Discriminating control: a planted production call is detected by the same scanner.
    auto planted = Scan("Server/Core/Planted.cpp", "// Database::Open( in a comment\nvoid f(){ auto d = persist::Database::Open(\"x.db\"); }");
    Check(planted.count("Server/Core/Planted.cpp Database::Open(") == 1 && planted["Server/Core/Planted.cpp Database::Open("] == 1 &&
              !allowed.count("Server/Core/Planted.cpp Database::Open("),
          "T-inv/control-planted-call-detected");
}
#endif

// One mutable clone is deliberately changed; its sibling and all sources must stay pristine.
static void TestFixtureIsolation()
{
    const auto a = MakeAt("clone_control", 14), b = MakeAt("clone_sibling", 14);
    const std::string sibling = Bytes(b);
    auto lockA = Excl(a), lockB = Excl(b);
    {
        Raw raw(a);
        FixtureRequire(raw.Exec("CREATE TABLE fixture_clone_probe(v INTEGER); INSERT INTO fixture_clone_probe VALUES(7)").empty(),
                       "isolation-mutation");
        Check(raw.Text("SELECT v FROM fixture_clone_probe") == "7", "fixture/clone-mutation-positive-control");
    }
    {
        Raw raw(b);
        Check(raw.Text("SELECT count(*) FROM sqlite_schema WHERE name='fixture_clone_probe'") == "0" && Bytes(b) == sibling,
              "fixture/mutable-clone-isolated-from-sibling");
    }
    // Attempt the actual clone operation against occupied destinations. Every refusal
    // must preserve the entry bytes and must not create a DB beside stale sidecars.
    for (const char* suffix : {"", "-wal", "-shm", "-journal"}) {
        const std::string destination = NewPath("clone_occupied_control");
        const std::string occupied = destination + suffix;
        const std::string marker = "existing destination marker";
        {
            std::ofstream file(fs::u8path(occupied), std::ios::binary);
            file << marker;
            FixtureRequire(file.good(), "occupied-control-write", occupied);
        }
        bool refused = false;
        try { (void)CloneFixtureTo(destination, 14, false, ""); }
        catch (const FixtureDestinationConflict&) { refused = true; }
        Check(refused && Bytes(occupied) == marker && (*suffix == '\0' || !Exists(destination)),
              std::string("fixture/clone-refuses-existing-destination") + (*suffix ? suffix : "-main"));
    }
    bool pristine = true;
    for (const auto& entry : g_templates) {
        auto lock = Excl(entry.second.path);
        NoPendingFixtureWal(entry.second.path);
        pristine = pristine && FixtureHash(entry.second.path) == entry.second.sha256;
    }
    Check(pristine, "fixture/all-template-source-sha256-unchanged-after-cases");
}

int main(int argc, char** argv)
{
    const std::string base = argc > 1 ? argv[1] : ".";
    g_dir = base + "/capped_open_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::create_directories(fs::u8path(g_dir), ec);
    const struct TestCase { const char* name; void (*run)(); } cases[] = {
        {"TestDdl", TestDdl},
        {"TestImmutability", TestImmutability},
        {"TestOpenCapped", TestOpenCapped},
        {"TestTxRecheck", TestTxRecheck},
        {"TestOffline", TestOffline},
        {"TestOfflineHandle", TestOfflineHandle},
#ifdef MMO_SOURCE_ROOT
        {"TestInventory", TestInventory},
#endif
        {"TestFixtureIsolation", TestFixtureIsolation},
    };
    size_t current = 0;
    const size_t count = sizeof(cases) / sizeof(cases[0]);
    try {
        for (; current < count; ++current) cases[current].run();
#ifndef MMO_SOURCE_ROOT
        NotTested("T-inv", "MMO_SOURCE_ROOT not defined");
#endif
        NotTested("T-cap-actual-handle", "no advisory Probe exists until C3; OpenCapped reads on its own handle (covered by T-cap-*)");
    } catch (const FixtureFailure&) {
        // Setup already recorded FAIL. Do not count unexecuted dependent cases as passes or skips.
        std::printf("ABORTED: %s (required fixture failed)\n", cases[current].name);
        for (size_t next = current + 1; next < count; ++next)
            std::printf("NOT EXECUTED: %s (suite aborted)\n", cases[next].name);
        std::printf("NOT EXECUTED: T-cap-actual-handle (suite aborted)\n");
    }
    std::printf("capped_open_tests: %d passed, %d failed, %d not tested\n", g_pass, g_fail, g_nt);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    else std::printf("kept fixtures in %s\n", g_dir.c_str());
    return g_fail == 0 ? 0 : 1;
}
