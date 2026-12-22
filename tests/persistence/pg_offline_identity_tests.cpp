// OfflineCanonical15IdentitySession (Server/Persistence/PgOfflineIdentity.h) against a PRIVATE PostgreSQL cluster.
// Needs MMO_PG_CONNINFO (strict key=value: host port dbname user; superuser on a private test cluster) and
// MMO_PGID_WORKDIR (absolute Windows directory for backup artifacts); pg_dump/psql on PATH. Otherwise exit 77.
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "PgOfflineIdentity.h"
#include "PgWorldStore.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define MMO_GETPID _getpid
#define MMO_POPEN _popen
#define MMO_PCLOSE _pclose
#else
#include <unistd.h>
#define MMO_GETPID getpid
#define MMO_POPEN popen
#define MMO_PCLOSE pclose
#endif

using namespace mmo;
using namespace mmo::persist;
using namespace mmo::persist::offline_identity;

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& info = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("[%s] %s %s\n", ok ? "PASS" : "FAIL", name.c_str(), info.c_str());
    std::fflush(stdout);
}

static std::string g_host, g_port, g_user, g_admDb, g_work;
static std::string g_targetDb, g_targetDb2, g_refDb, g_restoreDb;
static std::unique_ptr<pg::Conn> g_admin;  // admin on target db
static std::vector<std::string> g_refDbs;
static std::string g_curDb;  // db used by Fixture/OpenS/DumpAndRestore
static int g_seq = 0;

static std::string Kv(const std::string& ci, const std::string& key)
{
    std::istringstream in(ci);
    std::string tok;
    while (in >> tok)
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
    return "";
}
static std::string Ci(const std::string& db, const std::string& schema = "")
{
    std::string s = "host=" + g_host + " port=" + g_port + " dbname=" + db + " user=" + g_user;
    if (!schema.empty()) s += " options='-csearch_path=" + schema + "'";
    return s;
}
static std::string Spec(const std::string& db, const std::string& schema)
{
    return "host=" + g_host + " port=" + g_port + " dbname=" + db + " user=" + g_user + " schema=" + schema;
}
static std::unique_ptr<pg::Conn> Raw(const std::string& db, const std::string& schema = "")
{
    std::string e;
    return pg::Conn::Open(Ci(db, schema), e);
}
static std::string Q1(pg::Conn& c, const std::string& sql)
{
    auto r = c.Exec(sql);
    return r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0) ? r.Text(0, 0) : "<err>";
}
static std::string Id(const std::string& tag) { return "pgid_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(++g_seq) + "_" + tag; }

enum class Shape { NoTable, EmptyTable, RowOf, Tampered };
// Canonical official-15 schema with some population; optional identity table shape.
static std::string Fixture(const std::string& tag, Shape shape, const std::string& rowId = "")
{
    std::string s = "pgid_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(++g_seq) + "_" + tag;
    if (s.size() > 63) s.resize(63);
    { auto a = Raw(g_curDb); a->Run("CREATE SCHEMA " + s); }
    auto c = Raw(g_curDb, s);
    std::string e;
    if (!c || !store::ApplyPgSchemaUpTo(*c, 15, e)) { std::printf("  fixture build failed: %s\n", e.c_str()); return ""; }
    for (int i = 0; i < 3; ++i) {
        auto a = c->Exec("INSERT INTO accounts(username, password_hash) VALUES($1,'x') RETURNING id", {pg::Param::T(s + "_a" + std::to_string(i))});
        c->Exec("INSERT INTO characters(account_id, name, class_id, level, exp, gold) VALUES($1,$2,1,2,5,77)",
                {pg::Param::T(a.Text(0, 0)), pg::Param::T("c" + std::to_string(i))});
    }
    const std::string def = kCanonicalIdentityDefinition15;
    if (shape == Shape::EmptyTable || shape == Shape::RowOf) c->Run("CREATE TABLE mmo_db_identity " + def);
    if (shape == Shape::RowOf) c->Exec("INSERT INTO mmo_db_identity VALUES (1,$1,'fixture')", {pg::Param::T(rowId)});
    if (shape == Shape::Tampered)  // missing the CHECK (k = 1)
        c->Run("CREATE TABLE mmo_db_identity (k INTEGER PRIMARY KEY, db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
    return s;
}

static std::unique_ptr<OfflineCanonical15IdentitySession> OpenS(const std::string& s, const std::string& id, Outcome& o, std::string& d)
{
    // Every session builds its official references in its OWN new empty private reference database.
    const std::string ref = g_refDb + "_" + std::to_string(++g_seq);
    g_refDbs.push_back(ref);
    { auto a = Raw(g_admDb); a->Run("CREATE DATABASE " + ref); }
    return OfflineCanonical15IdentitySession::Open(Spec(g_curDb, s), id, Spec(ref, s), o, d);
}

// pg_dump the exported snapshot into the session's custody artifact, then restore that sealed file with psql.
static bool DumpAndRestore(OfflineCanonical15IdentitySession& ss, const ExportToken& tok, const std::string& s,
                           const std::string& artifactPath, BackupArtifact** outA = nullptr)
{
    std::string d;
    BackupArtifact* a = ss.CreateArtifact(tok, artifactPath, d);
    if (!a) { std::printf("  CreateArtifact: %s\n", d.c_str()); return false; }
    if (outA) *outA = a;
    std::string cmd = "pg_dump -h " + g_host + " -p " + g_port + " -U " + g_user + " -d " + g_curDb + " -n " + s +
                      " --snapshot=" + tok.Snapshot() + " -Fp";
    FILE* p = MMO_POPEN(cmd.c_str(), "rb");
    if (!p) return false;
    char buf[65536];
    std::size_t n;
    bool ok = true;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) ok = a->Append(buf, n) && ok;
    const int rc = MMO_PCLOSE(p);
    if (!ok || rc != 0) { std::printf("  pg_dump rc=%d\n", rc); return false; }
    if (!a->Seal(d)) { std::printf("  Seal: %s\n", d.c_str()); return false; }
    std::string rcmd = "psql -X -q -v ON_ERROR_STOP=1 -h " + g_host + " -p " + g_port + " -U " + g_user + " -d " + g_restoreDb +
                       " -f \"" + artifactPath + "\" > \"" + artifactPath + ".restore.log\" 2>&1";
    const int r2 = std::system(rcmd.c_str());
    if (r2 != 0) std::printf("  psql restore rc=%d\n", r2);
    return r2 == 0;
}
static std::string Art(const std::string& tag) { return g_work + "\\" + Id(tag) + ".sql"; }

static std::string IdentityRow(const std::string& s)
{
    if (Q1(*g_admin, "SELECT to_regclass('" + s + ".mmo_db_identity') IS NULL") == "t") return "<absent>";
    return Q1(*g_admin, "SELECT coalesce(string_agg(db_instance_id||'/'||created_by, ','), '<empty>') FROM " + s + ".mmo_db_identity");
}

// Full flow to a verified backup. Returns the verified evidence (or null).
struct Flow {
    std::unique_ptr<OfflineCanonical15IdentitySession> ss;
    std::unique_ptr<ExportToken> tok;
    std::unique_ptr<VerifiedBackup> ev;
    Outcome probe = Outcome::Io, verify = Outcome::Io;
    std::string detail;
    std::string artPath;
};
static Flow ToVerified(const std::string& s, const std::string& id, const std::string& tag)
{
    Flow f;
    Outcome o;
    f.ss = OpenS(s, id, o, f.detail);
    if (!f.ss) return f;
    f.probe = f.ss->ProbeAndExport(f.tok, f.detail);
    if (f.probe != Outcome::Proceed) return f;
    f.artPath = Art(tag);
    if (!DumpAndRestore(*f.ss, *f.tok, s, f.artPath)) return f;
    f.verify = f.ss->VerifyBackup(*f.tok, Spec(g_restoreDb, s), f.ev, f.detail);
    return f;
}

static std::string CatalogOf(pg::Conn& c, const std::string& s)
{
    std::vector<std::string> rows;
    std::string e;
    c.Run("BEGIN");
    testing::ReadCatalogInTx(c, s, rows, e);
    c.Run("ROLLBACK");
    std::string out;
    for (auto& r : rows) out += r + "\n";
    return out;
}

static void TestPositiveAbsentTable()
{
    const std::string s = Fixture("absent", Shape::NoTable), id = Id("A");
    Flow f = ToVerified(s, id, "absent");
    Check(f.probe == Outcome::Proceed && f.ss && f.ss->TableWasAbsent(), "absent/probe-proceed", f.detail);
    Check(f.verify == Outcome::Proceed && f.ev, "absent/verify-backup", f.detail);
    if (!f.ev) return;
    const int pid = f.ss->BackendPid();
    std::string d;
    const Outcome c = f.ss->CommitIdentity(*f.ev, d);
    Check(c == Outcome::Committed, "absent/commit-0", std::string(ToString(c)) + " " + d);
    Check(f.ss->BackendPid() == pid && pid != 0, "absent/same-backend-pid");
    Check(IdentityRow(s) == id + "/" + kIdentityCreatedBy, "absent/row-written", IdentityRow(s));
    // Reuse of consumed evidence refused.
    Check(f.ss->CommitIdentity(*f.ev, d) == Outcome::Refused, "absent/evidence-once", d);
    f.ev.reset(); f.tok.reset(); f.ss.reset();  // release the serializer before building another fixture
    // Resulting structure equals a schema whose table came from the canonical definition (fixture EmptyTable).
    const std::string ref = Fixture("absent_cmp", Shape::EmptyTable);
    auto c1 = Raw(g_targetDb, s);
    auto c2 = Raw(g_targetDb, ref);
    // Compare catalog rows modulo the schema-specific owner/namespace name (same owner; only names differ).
    std::string a = CatalogOf(*c1, s), b = CatalogOf(*c2, ref);
    for (std::size_t p = 0; (p = a.find(s, p)) != std::string::npos; p += ref.size()) a.replace(p, s.size(), ref);
    Check(!a.empty() && a.find("mmo_db_identity") != std::string::npos && a == b, "absent/created-table-canonical-shape");

    // Same id -> 10, without creating any backup.
    Outcome o;
    auto s2 = OpenS(s, id, o, d);
    std::unique_ptr<ExportToken> t2;
    const Outcome p2 = s2 ? s2->ProbeAndExport(t2, d) : o;
    Check(p2 == Outcome::Already && !t2, "same-id/already-10", d);
    Check(s2 && t2 == nullptr, "same-id/no-backup-token");
}

static void TestPositiveEmptyTable()
{
    const std::string s = Fixture("empty", Shape::EmptyTable), id = Id("E");
    Flow f = ToVerified(s, id, "empty");
    Check(f.probe == Outcome::Proceed && f.ss && !f.ss->TableWasAbsent(), "empty/probe-proceed", f.detail);
    std::string d;
    const Outcome c = f.ev ? f.ss->CommitIdentity(*f.ev, d) : Outcome::Io;
    Check(c == Outcome::Committed && IdentityRow(s) == id + "/" + kIdentityCreatedBy, "empty/commit-0", d);
}

static void TestDifferentId()
{
    const std::string other = Id("X"), s = Fixture("diff", Shape::RowOf, other);
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("Y"), o, d);
    std::unique_ptr<ExportToken> t;
    const Outcome p = ss ? ss->ProbeAndExport(t, d) : o;
    Check(p == Outcome::Refused && !t, "different-id/refused-50", d);
    Check(IdentityRow(s) == other + "/fixture", "different-id/unchanged");
}

static void TestActiveLease()
{
    const std::string s = Fixture("lease", Shape::NoTable);
    g_admin->Run("INSERT INTO " + s + ".character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) "
                 "SELECT min(id), 1, 1, 0, 9000000000000 FROM " + s + ".characters");
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("L"), o, d);
    std::unique_ptr<ExportToken> t;
    const Outcome p = ss ? ss->ProbeAndExport(t, d) : o;
    Check(p == Outcome::Refused && d.find("lease") != std::string::npos, "active-lease/refused-50", d);
    Check(IdentityRow(s) == "<absent>", "active-lease/no-write");
}

static void TestTampered()
{
    const std::string s = Fixture("tamper", Shape::Tampered);
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("T"), o, d);
    std::unique_ptr<ExportToken> t;
    const Outcome p = ss ? ss->ProbeAndExport(t, d) : o;
    Check(p == Outcome::Refused && d.find("canonical") != std::string::npos, "tampered-table/refused-50", d);
    Check(IdentityRow(s) == "<empty>", "tampered-table/no-write");
}

static void TestForgedReceipt()
{
    const std::string sa = Fixture("forga", Shape::NoTable);
    const std::string ida = Id("FA"), idb = Id("FB");
    Flow a = ToVerified(sa, ida, "forgeA");
    g_curDb = g_targetDb2;  // the serializer/deploy keys are per database: session B lives in another database
    const std::string sb = Fixture("forgb", Shape::NoTable);
    Flow b = ToVerified(sb, idb, "forgeB");
    g_curDb = g_targetDb;
    Check(a.ev && b.ev, "forged/both-verified", a.detail + " | " + b.detail);
    if (!a.ev || !b.ev) return;
    std::string d;
    Check(a.ss->CommitIdentity(*b.ev, d) == Outcome::Refused, "forged/foreign-receipt-refused-50", d);
    Check(IdentityRow(sa) == "<absent>", "forged/no-write");
    // Foreign export token is refused too.
    std::unique_ptr<VerifiedBackup> x;
    Check(a.ss->VerifyBackup(*b.tok, Spec(g_restoreDb, sa), x, d) == Outcome::Refused && !x, "forged/foreign-token-refused");
    Check(a.ss->CommitIdentity(*a.ev, d) == Outcome::Committed, "forged/own-receipt-still-commits", d);
    Check(b.ss->CommitIdentity(*b.ev, d) == Outcome::Committed, "forged/other-session-commits", d);
    auto b2 = Raw(g_targetDb2);
    Check(Q1(*b2, "SELECT db_instance_id FROM " + sb + ".mmo_db_identity") == idb, "forged/other-session-row");
}

// Isolates the owner/tag check: session B's custody artifact holds byte-identical content to A's (same sha/length),
// B's own restore is verified from a separate dump of B's source, so A.CommitIdentity(B's receipt) passes every
// sha/length/state test and may be refused ONLY by the owner/tag binding.
static void TestForgedSameDigest()
{
    const std::string sa = Fixture("sdiga", Shape::NoTable);
    Flow a = ToVerified(sa, Id("SA"), "sdiga");
    Check(a.ev != nullptr, "same-digest/a-verified", a.detail);
    if (!a.ev) return;
    g_curDb = g_targetDb2;
    const std::string sb = Fixture("sdigb", Shape::NoTable);
    Outcome o;
    std::string d;
    auto bs = OpenS(sb, Id("SB"), o, d);
    std::unique_ptr<ExportToken> bt;
    std::unique_ptr<VerifiedBackup> bev;
    bool setup = bs && bs->ProbeAndExport(bt, d) == Outcome::Proceed;
    if (setup) {
        // A's sealed bytes (readers are allowed by the custody sharing mode).
        std::string bytes;
        FILE* f = std::fopen(a.artPath.c_str(), "rb");
        if (f) { char buf[65536]; std::size_t n; while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n); std::fclose(f); }
        BackupArtifact* ba = bs->CreateArtifact(*bt, Art("sdigb"), d);
        setup = !bytes.empty() && ba && ba->Append(bytes.data(), bytes.size()) && ba->Seal(d);
        // Restore B's real source (separate plain dump of B's exported snapshot) so B's verification is genuine.
        const std::string plain = g_work + "\\" + Id("sdigb_plain") + ".sql";
        std::string cmd = "pg_dump -h " + g_host + " -p " + g_port + " -U " + g_user + " -d " + g_curDb + " -n " + sb +
                          " --snapshot=" + bt->Snapshot() + " -Fp -f \"" + plain + "\" && psql -X -q -v ON_ERROR_STOP=1 -h " +
                          g_host + " -p " + g_port + " -U " + g_user + " -d " + g_restoreDb + " -f \"" + plain + "\" > \"" + plain + ".log\" 2>&1";
        setup = setup && std::system(cmd.c_str()) == 0 &&
                bs->VerifyBackup(*bt, Spec(g_restoreDb, sb), bev, d) == Outcome::Proceed && bev;
    }
    g_curDb = g_targetDb;
    Check(setup && bev->Sha256Hex() == a.ev->Sha256Hex() && bev->Length() == a.ev->Length(),
          "same-digest/b-verified-identical-sha-and-length", d);
    if (!setup) return;
    Check(a.ss->CommitIdentity(*bev, d) == Outcome::Refused, "same-digest/foreign-receipt-refused-50-by-owner-tag", d);
    Check(IdentityRow(sa) == "<absent>", "same-digest/no-write");
    Check(a.ss->CommitIdentity(*a.ev, d) == Outcome::Committed, "same-digest/own-receipt-commits", d);
}

static void TestLockHolder()
{
    const std::string s = Fixture("lockheld", Shape::NoTable);
    auto holder = Raw(g_targetDb);
    holder->Exec("SELECT pg_advisory_lock_shared($1::bigint)", {pg::Param::I(deploy::PgDeployLockKey("legacy"))});
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("H"), o, d);
    Check(!ss && o == Outcome::Refused, "lock-holder/legacy-shared-refused-50", d);
    holder.reset();
    auto serial = Raw(g_targetDb);
    serial->Exec("SELECT pg_advisory_lock($1::bigint)", {pg::Param::I(pg::kSchemaSerializerKey)});
    auto s2 = OpenS(s, Id("H2"), o, d);
    Check(!s2 && o == Outcome::Refused, "lock-holder/serializer-refused-50", d);
}

static void TestSourceChanged()
{
    const std::string s = Fixture("srcchg", Shape::NoTable);
    Flow f = ToVerified(s, Id("C"), "srcchg");
    Check(f.ev != nullptr, "source-changed/verified", f.detail);
    if (!f.ev) return;
    g_admin->Run("UPDATE " + s + ".characters SET gold = gold + 1");
    std::string d;
    Check(f.ss->CommitIdentity(*f.ev, d) == Outcome::Refused, "source-changed/refused-50", d);
    Check(IdentityRow(s) == "<absent>", "source-changed/no-write");
}

static void TestRestoreMismatch()
{
    const std::string s = Fixture("rstmis", Shape::NoTable);
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("R"), o, d);
    std::unique_ptr<ExportToken> t;
    if (!ss || ss->ProbeAndExport(t, d) != Outcome::Proceed) { Check(false, "restore-mismatch/setup", d); return; }
    Check(DumpAndRestore(*ss, *t, s, Art("rstmis")), "restore-mismatch/dump-restore");
    auto rc = Raw(g_restoreDb);
    rc->Run("UPDATE " + s + ".characters SET gold = 1");
    std::unique_ptr<VerifiedBackup> ev;
    Check(ss->VerifyBackup(*t, Spec(g_restoreDb, s), ev, d) == Outcome::Refused && !ev, "restore-mismatch/refused", d);
}

static void TestArtifactCustody()
{
#ifdef _WIN32
    const std::string s = Fixture("custody", Shape::NoTable);
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("U"), o, d);
    std::unique_ptr<ExportToken> t;
    if (!ss || ss->ProbeAndExport(t, d) != Outcome::Proceed) { Check(false, "custody/setup", d); return; }
    const std::string path = Art("custody");
    BackupArtifact* a = nullptr;
    Check(DumpAndRestore(*ss, *t, s, path, &a) && a, "custody/dump-restore");
    if (!a) return;
    Check(!a->Append("x", 1), "custody/append-after-seal-refused");
    HANDLE w = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(w == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION, "custody/foreign-write-open-denied");
    if (w != INVALID_HANDLE_VALUE) CloseHandle(w);
    Check(!DeleteFileA(path.c_str()), "custody/delete-denied");
    Check(!MoveFileA(path.c_str(), (path + ".moved").c_str()), "custody/rename-denied");
    std::string e;
    Check(a->Recheck(e), "custody/recheck-ok", e);
    t.reset(); ss.reset();  // closes the custody handle; the file remains
    // Creating over an existing path is refused (create-new).
    auto s2 = OpenS(Fixture("custody2", Shape::NoTable), Id("U2"), o, d);
    std::unique_ptr<ExportToken> t2;
    if (s2 && s2->ProbeAndExport(t2, d) == Outcome::Proceed)
        Check(s2->CreateArtifact(*t2, path, d) == nullptr, "custody/create-new-refuses-existing", d);
    // Verify without a sealed artifact is refused.
    std::unique_ptr<VerifiedBackup> ev;
    if (t2) Check(s2->VerifyBackup(*t2, Spec(g_restoreDb, s), ev, d) == Outcome::Refused, "custody/no-artifact-refused", d);
#endif
}

static void TestBackendDeath()
{
    const std::string s = Fixture("death", Shape::NoTable);
    Flow f = ToVerified(s, Id("D"), "death");
    if (!f.ev) { Check(false, "backend-death/setup", f.detail); return; }
    g_admin->Exec("SELECT pg_terminate_backend($1)", {pg::Param::I(f.ss->BackendPid())});
    std::string d;
    const Outcome c = f.ss->CommitIdentity(*f.ev, d);
    Check(c == Outcome::Io && f.ss->Poisoned(), "backend-death/io-52-no-reconnect", std::string(ToString(c)) + " " + d);
    Check(IdentityRow(s) == "<absent>", "backend-death/no-write");
}

int main()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    const char* work = std::getenv("MMO_PGID_WORKDIR");
    if (!base || !*base || !work || !*work) { std::printf("SKIP: MMO_PG_CONNINFO / MMO_PGID_WORKDIR not set\n"); return 77; }
    g_host = Kv(base, "host"); g_port = Kv(base, "port"); g_user = Kv(base, "user"); g_admDb = Kv(base, "dbname"); g_work = work;
    const std::string tag = std::to_string(MMO_GETPID());
    g_targetDb = "mmo_pgid_target_" + tag;
    g_targetDb2 = "mmo_pgid_target2_" + tag;
    g_curDb = g_targetDb;
    g_refDb = std::string(kReferenceDbPrefix) + tag;
    g_restoreDb = std::string(kRestoreDbPrefix) + tag;
    auto adm = Raw(g_admDb);
    if (!adm) { std::printf("cannot connect\n"); return 1; }
    for (auto* db : {&g_targetDb, &g_targetDb2, &g_restoreDb}) {
        adm->Run("DROP DATABASE IF EXISTS " + *db);
        if (!adm->Run("CREATE DATABASE " + *db)) { std::printf("create db failed\n"); return 1; }
    }
    g_admin = Raw(g_targetDb);
    TestPositiveAbsentTable();
    TestPositiveEmptyTable();
    TestDifferentId();
    TestActiveLease();
    TestTampered();
    TestForgedReceipt();
    TestForgedSameDigest();
    TestLockHolder();
    TestSourceChanged();
    TestRestoreMismatch();
    TestArtifactCustody();
    TestBackendDeath();
    g_admin.reset();
    for (auto& r : g_refDbs) adm->Run("DROP DATABASE IF EXISTS " + r + " WITH (FORCE)");
    for (auto* db : {&g_targetDb, &g_targetDb2, &g_restoreDb}) adm->Run("DROP DATABASE IF EXISTS " + *db + " WITH (FORCE)");
    std::printf("pg_offline_identity_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
