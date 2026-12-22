// OfflineCanonical15IdentitySession (Server/Persistence/PgOfflineIdentity.h) against a PRIVATE PostgreSQL cluster.
// Needs MMO_PG_CONNINFO (strict key=value: host port dbname user; superuser on a private test cluster) and
// MMO_PGID_WORKDIR (absolute Windows directory for backup artifacts, trusted-directory policy); pg_dump / psql /
// pg_restore on PATH (or MMO_PGID_PG_RESTORE = absolute pg_restore.exe). Otherwise exit 77.
// Links the TEST-HOOK library variant (MMO_PGID_TEST_HOOKS) for the deterministic COMMIT-acknowledgement-loss cases.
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

static std::string g_host, g_port, g_user, g_admDb, g_work, g_pgRestore;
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

static std::string PgArgs(const std::string& db)
{
    return " -h " + g_host + " -p " + g_port + " -U " + g_user + " -d " + db;
}
// Stream a command's stdout into the artifact.
static bool PipeInto(BackupArtifact* a, const std::string& cmd)
{
    FILE* p = MMO_POPEN(cmd.c_str(), "rb");
    if (!p) return false;
    char buf[65536];
    std::size_t n;
    bool ok = true;
    while ((n = std::fread(buf, 1, sizeof buf, p)) > 0) ok = a->Append(buf, n) && ok;
    const int rc = MMO_PCLOSE(p);
    if (rc != 0) std::printf("  producer rc=%d\n", rc);
    return ok && rc == 0;
}
static std::string DumpCmd(const std::string& db, const std::string& s, const std::string& snapshot)
{
    return "pg_dump" + PgArgs(db) + " -n " + s + (snapshot.empty() ? "" : " --snapshot=" + snapshot) + " -Fc";
}
// pg_dump -Fc the exported snapshot into the session's custody artifact and seal it (no restore).
static BackupArtifact* DumpAndSeal(OfflineCanonical15IdentitySession& ss, const ExportToken& tok, const std::string& s,
                                   const std::string& artifactPath, const std::string& producer = "")
{
    std::string d;
    BackupArtifact* a = ss.CreateArtifact(tok, artifactPath, d);
    if (!a) { std::printf("  CreateArtifact: %s\n", d.c_str()); return nullptr; }
    if (!PipeInto(a, producer.empty() ? DumpCmd(g_curDb, s, tok.Snapshot()) : producer)) return nullptr;
    if (!a->Seal(d)) { std::printf("  Seal: %s\n", d.c_str()); return nullptr; }
    return a;
}
// Dump + seal, then THE SESSION restores the held artifact itself and mints evidence.
static Outcome DumpAndRestore(OfflineCanonical15IdentitySession& ss, const ExportToken& tok, const std::string& s,
                              const std::string& artifactPath, std::unique_ptr<VerifiedBackup>& ev, std::string& d,
                              BackupArtifact** outA = nullptr)
{
    BackupArtifact* a = DumpAndSeal(ss, tok, s, artifactPath);
    if (outA) *outA = a;
    if (!a) { d = "dump/seal failed"; return Outcome::Io; }
    return ss.RestoreAndVerify(tok, g_pgRestore, ev, d);
}
static std::string Art(const std::string& tag) { return g_work + "\\" + Id(tag) + ".dump"; }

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
    f.verify = DumpAndRestore(*f.ss, *f.tok, s, f.artPath, f.ev, f.detail);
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
    Check(f.detail.find("NOT dropped") == std::string::npos, "absent/scratch-dropped", f.detail);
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
    // Foreign export token is refused by RestoreAndVerify and by the diagnostic.
    std::unique_ptr<VerifiedBackup> x;
    Check(a.ss->RestoreAndVerify(*b.tok, g_pgRestore, x, d) == Outcome::Refused && !x, "forged/foreign-token-restore-refused", d);
    Check(a.ss->DiagnoseCallerRestore(*b.tok, Spec(g_restoreDb, sa), d) == Outcome::Refused, "forged/foreign-token-diagnostic-refused", d);
    Check(a.ss->CommitIdentity(*a.ev, d) == Outcome::Committed, "forged/own-receipt-still-commits", d);
    Check(b.ss->CommitIdentity(*b.ev, d) == Outcome::Committed, "forged/other-session-commits", d);
    auto b2 = Raw(g_targetDb2);
    Check(Q1(*b2, "SELECT db_instance_id FROM " + sb + ".mmo_db_identity") == idb, "forged/other-session-row");
}

// The OLD H1 scenario (TestForgedSameDigest before 2026-12-23): session B's custody artifact holds A's bytes while
// B's source differs. Formerly B's caller-side restore came from a separate dump of B and VerifyBackup minted a
// receipt carrying A's digest. Now the session restores ITS HELD BYTES itself: A's bytes do not restore to B's
// source, so B must NOT mint. A caller restore of B is still only a diagnostic.
static void TestOldForgedSameDigestNowFails()
{
    const std::string sa = Fixture("osdiga", Shape::NoTable);
    Flow a = ToVerified(sa, Id("OA"), "osdiga");
    Check(a.ev != nullptr, "old-same-digest/a-verified", a.detail);
    if (!a.ev) return;
    g_curDb = g_targetDb2;
    const std::string sb = Fixture("osdigb", Shape::NoTable);
    Outcome o;
    std::string d;
    auto bs = OpenS(sb, Id("OB"), o, d);
    std::unique_ptr<ExportToken> bt;
    std::unique_ptr<VerifiedBackup> bev;
    bool setup = bs && bs->ProbeAndExport(bt, d) == Outcome::Proceed;
    Outcome r = Outcome::Io;
    std::string diag;
    Outcome dg = Outcome::Io;
    if (setup) {
        BackupArtifact* ba = bs->CreateArtifact(*bt, Art("osdigb"), d);
        setup = ba && PipeInto(ba, "type \"" + a.artPath + "\"") && ba->Seal(d) && ba->Sha256Hex() == a.ev->Sha256Hex();
        // B's independent, genuine caller-side restore (exactly the old setup).
        const std::string plain = g_work + "\\" + Id("osdigb_plain") + ".sql";
        std::string cmd = "pg_dump" + PgArgs(g_curDb) + " -n " + sb + " --snapshot=" + bt->Snapshot() + " -Fp -f \"" + plain +
                          "\" && psql -X -q -v ON_ERROR_STOP=1" + PgArgs(g_restoreDb) + " -f \"" + plain + "\" > \"" + plain + ".log\" 2>&1";
        setup = setup && std::system(cmd.c_str()) == 0;
        if (setup) {
            dg = bs->DiagnoseCallerRestore(*bt, Spec(g_restoreDb, sb), diag);
            r = bs->RestoreAndVerify(*bt, g_pgRestore, bev, d);
        }
    }
    g_curDb = g_targetDb;
    Check(setup, "old-same-digest/setup-b-holds-a-bytes-and-genuine-caller-restore", d);
    Check(dg == Outcome::Proceed, "old-same-digest/diagnostic-matches-but-mints-nothing", diag);
    Check(setup && r == Outcome::Refused && !bev, "old-same-digest/b-restore-of-held-a-bytes-fails-to-mint",
          std::string(ToString(r)) + " " + d);
    Check(IdentityRow(sa) == "<absent>", "old-same-digest/a-no-write");
}

// Isolates the owner/tag check with a LEGITIMATE identical digest: B's database (target2) holds a byte-for-byte
// clone of A's schema (same name, rows, sequences), so A's sealed bytes are a genuine backup of B too and B's own
// session restore of them mints. A.CommitIdentity(B's receipt) passes every sha/length/state test and may be refused
// ONLY by the owner/tag binding.
static void TestForgedSameDigest()
{
    const std::string sa = Fixture("sdiga", Shape::NoTable);
    // Clone A's schema into target2 under the same name before A's session takes its locks.
    const std::string clone = g_work + "\\" + Id("sdig_clone") + ".dump";
    std::string cmd = "pg_dump" + PgArgs(g_targetDb) + " -n " + sa + " -Fc -f \"" + clone + "\" && \"" + g_pgRestore +
                      "\" --exit-on-error" + PgArgs(g_targetDb2) + " \"" + clone + "\"";
    const bool cloned = std::system(("\"" + cmd + "\"").c_str()) == 0;
    Check(cloned, "same-digest/clone-a-into-target2");
    Flow a = ToVerified(sa, Id("SA"), "sdiga");
    Check(a.ev != nullptr, "same-digest/a-verified", a.detail);
    if (!a.ev || !cloned) return;
    g_curDb = g_targetDb2;
    Outcome o;
    std::string d;
    auto bs = OpenS(sa, Id("SB"), o, d);
    std::unique_ptr<ExportToken> bt;
    std::unique_ptr<VerifiedBackup> bev;
    bool setup = bs && bs->ProbeAndExport(bt, d) == Outcome::Proceed;
    if (setup) {
        BackupArtifact* ba = bs->CreateArtifact(*bt, Art("sdigb"), d);
        setup = ba && PipeInto(ba, "type \"" + a.artPath + "\"") && ba->Seal(d) &&
                bs->RestoreAndVerify(*bt, g_pgRestore, bev, d) == Outcome::Proceed && bev;
    }
    g_curDb = g_targetDb;
    Check(setup && bev->Sha256Hex() == a.ev->Sha256Hex() && bev->Length() == a.ev->Length(),
          "same-digest/b-session-restore-verified-identical-sha-and-length", d);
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

// Artifact/restore mismatch: the sealed bytes do not restore to the exported snapshot -> no evidence.
static void TestArtifactRestoreMismatch()
{
    struct Case { const char* name; int kind; };
    const Case cases[] = {{"post-snapshot-dump", 0}, {"other-schema-dump", 1}, {"garbage-with-magic", 2}, {"plain-sql", 3},
                          {"same-rows-extra-index", 4}, {"restore-by-path-substitute", 5}};
    for (const auto& c : cases) {
        const std::string s = Fixture("amis", Shape::NoTable);
        // Any other fixture is built BEFORE the session takes the per-database serializer.
        const std::string other = c.kind == 1 ? Fixture("amis_other", Shape::NoTable) : std::string();
        Outcome o;
        std::string d;
        auto ss = OpenS(s, Id("AM"), o, d);
        std::unique_ptr<ExportToken> t;
        if (!ss || ss->ProbeAndExport(t, d) != Outcome::Proceed) { Check(false, std::string("artifact-mismatch/") + c.name + "/setup", d); continue; }
        std::string producer;
        if (c.kind == 0) {  // source changed AFTER the export; dump without the snapshot
            g_admin->Run("UPDATE " + s + ".characters SET gold = gold + 5");
            producer = DumpCmd(g_curDb, s, "");
        } else if (c.kind == 1) {
            producer = DumpCmd(g_curDb, other, "");
        } else if (c.kind == 2) {
            const std::string junk = g_work + "\\" + Id("junk") + ".bin";
            FILE* f = std::fopen(junk.c_str(), "wb");
            if (f) { std::fputs("PGDMP-this-is-not-a-dump-0123456789", f); std::fclose(f); }
            producer = "type \"" + junk + "\"";
        } else if (c.kind == 3) {
            producer = "pg_dump" + PgArgs(g_curDb) + " -n " + s + " --snapshot=" + t->Snapshot() + " -Fp";
        } else if (c.kind == 4) {  // rows identical, catalog not: an index added after the export
            g_admin->Run("CREATE INDEX amis_extra_idx ON " + s + ".characters (gold)");
            producer = DumpCmd(g_curDb, s, "");
        } else {
            // The sealed artifact is genuine; pg_restore is fed a DIFFERENT, content-equivalent dump of the same
            // snapshot (other bytes) through the test hook, as a by-path restore after a swap would.
            const std::string alt = g_work + "\\" + Id("alt") + ".dump";
            std::system((DumpCmd(g_curDb, s, t->Snapshot()) + " -f \"" + alt + "\"").c_str());
            testing::SetRestoreStreamSubstitute(alt);
        }
        BackupArtifact* a = DumpAndSeal(*ss, *t, s, Art("amis"), producer);
        std::unique_ptr<VerifiedBackup> ev;
        const Outcome r = a ? ss->RestoreAndVerify(*t, g_pgRestore, ev, d) : Outcome::Io;
        Check(a && r == Outcome::Refused && !ev, std::string("artifact-mismatch/") + c.name + "/refused-no-mint",
              std::string(ToString(r)) + " " + d);
        Check(d.find("NOT dropped") == std::string::npos, std::string("artifact-mismatch/") + c.name + "/scratch-dropped", d);
        if (c.kind == 2)  // refused by the pg_restore exit status (not only by the later comparison)
            Check(d.find("pg_restore of the held artifact failed") != std::string::npos, "artifact-mismatch/garbage-with-magic/refused-by-tool-exit", d);
        if (c.kind == 3)  // refused before any tool or scratch database is used
            Check(d.find("not a pg_dump custom-format archive") != std::string::npos, "artifact-mismatch/plain-sql/refused-before-tool", d);
        Check(IdentityRow(s) == "<absent>", std::string("artifact-mismatch/") + c.name + "/no-write");
    }
}

// The diagnostic never mints and never advances the session: a caller-tampered restore is reported as a mismatch,
// and a matching caller restore still leaves the session needing RestoreAndVerify.
static void TestDiagnosticOnly()
{
    const std::string s = Fixture("diag", Shape::NoTable);
    Outcome o;
    std::string d;
    auto ss = OpenS(s, Id("DG"), o, d);
    std::unique_ptr<ExportToken> t;
    if (!ss || ss->ProbeAndExport(t, d) != Outcome::Proceed) { Check(false, "diagnostic/setup", d); return; }
    const std::string plain = g_work + "\\" + Id("diag_plain") + ".sql";
    std::string cmd = "pg_dump" + PgArgs(g_curDb) + " -n " + s + " --snapshot=" + t->Snapshot() + " -Fp -f \"" + plain +
                      "\" && psql -X -q -v ON_ERROR_STOP=1" + PgArgs(g_restoreDb) + " -f \"" + plain + "\" > \"" + plain + ".log\" 2>&1";
    Check(std::system(cmd.c_str()) == 0, "diagnostic/caller-restore");
    Check(ss->DiagnoseCallerRestore(*t, Spec(g_restoreDb, s), d) == Outcome::Proceed, "diagnostic/match-reported", d);
    auto rc = Raw(g_restoreDb);
    rc->Run("UPDATE " + s + ".characters SET gold = 1");
    Check(ss->DiagnoseCallerRestore(*t, Spec(g_restoreDb, s), d) == Outcome::Refused, "diagnostic/mismatch-reported", d);
    // Session still in the exported state: the real evidence path works afterwards.
    std::unique_ptr<VerifiedBackup> ev;
    Check(DumpAndRestore(*ss, *t, s, Art("diag"), ev, d) == Outcome::Proceed && ev, "diagnostic/session-restore-still-required-and-works", d);
    Check(ev && ss->CommitIdentity(*ev, d) == Outcome::Committed, "diagnostic/commit-only-with-session-evidence", d);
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
    // Artifact inside its own parent under a grandparent so the parent and ancestor swaps can be attempted.
    const std::string gp = g_work + "\\" + Id("gp"), parent = gp + "\\p", path = parent + "\\art.dump";
    CreateDirectoryA(gp.c_str(), nullptr);
    CreateDirectoryA(parent.c_str(), nullptr);
    BackupArtifact* a = DumpAndSeal(*ss, *t, s, path);
    Check(a != nullptr, "custody/dump-seal");
    if (!a) return;
    Check(!a->Append("x", 1), "custody/append-after-seal-refused");
    HANDLE w = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(w == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION, "custody/foreign-write-open-denied");
    if (w != INVALID_HANDLE_VALUE) CloseHandle(w);
    Check(!DeleteFileA(path.c_str()), "custody/delete-denied");
    Check(!MoveFileA(path.c_str(), (path + ".moved").c_str()), "custody/rename-denied");
    // Swap attempts AFTER Seal: the retained parent handle denies renaming/removing the parent.
    const bool parentMoved = MoveFileA(parent.c_str(), (parent + "_swapped").c_str()) != 0;
    Check(!parentMoved, "custody/parent-rename-after-seal-denied");
    if (parentMoved) MoveFileA((parent + "_swapped").c_str(), parent.c_str());
    Check(!RemoveDirectoryA(parent.c_str()), "custody/parent-remove-denied");
    // The RETAINED parent handle itself denies delete sharing: any open of the parent for DELETE (the access a rename
    // or removal needs) is a sharing violation while the session lives, independent of the NTFS open-child rule.
    HANDLE pd = CreateFileA(parent.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    const DWORD pdErr = GetLastError();
    Check(pd == INVALID_HANDLE_VALUE && pdErr == ERROR_SHARING_VIOLATION, "custody/retained-parent-denies-delete-open-after-seal",
          "err=" + std::to_string(pdErr));
    if (pd != INVALID_HANDLE_VALUE) CloseHandle(pd);
    // Ancestor swap: either the OS denies it, or the retained-parent final-path recheck refuses.
    const bool gpMoved = MoveFileA(gp.c_str(), (gp + "_swapped").c_str()) != 0;
    std::string e;
    if (gpMoved) {
        CreateDirectoryA(gp.c_str(), nullptr);  // attacker recreates the old path
        std::unique_ptr<VerifiedBackup> ev;
        const Outcome r = ss->RestoreAndVerify(*t, g_pgRestore, ev, d);
        Check(!a->Recheck(e) && r == Outcome::Refused && !ev, "custody/ancestor-swap-detected-by-retained-parent", d);
        RemoveDirectoryA(gp.c_str());
        MoveFileA((gp + "_swapped").c_str(), gp.c_str());
    } else {
        Check(true, "custody/ancestor-rename-denied-by-os");
    }
    Check(a->Recheck(e), "custody/recheck-ok", e);
    std::unique_ptr<VerifiedBackup> ev;
    Check(ss->RestoreAndVerify(*t, g_pgRestore, ev, d) == Outcome::Proceed && ev, "custody/session-restore-after-swap-attempts", d);
    // Second artifact in the same session refused.
    Check(ss->CreateArtifact(*t, Art("custody_second"), d) == nullptr, "custody/one-artifact-per-session", d);
    t.reset(); ss.reset();  // closes the custody handles; the file remains
    // Creating over an existing path is refused (create-new).
    auto s2 = OpenS(Fixture("custody2", Shape::NoTable), Id("U2"), o, d);
    std::unique_ptr<ExportToken> t2;
    if (s2 && s2->ProbeAndExport(t2, d) == Outcome::Proceed)
        Check(s2->CreateArtifact(*t2, path, d) == nullptr, "custody/create-new-refuses-existing", d);
    // RestoreAndVerify without a sealed artifact is refused.
    std::unique_ptr<VerifiedBackup> ev2;
    if (t2) Check(s2->RestoreAndVerify(*t2, g_pgRestore, ev2, d) == Outcome::Refused && !ev2, "custody/no-artifact-refused", d);
#endif
}

// Trusted-directory policy on the artifact parent.
static void TestParentPolicy()
{
#ifdef _WIN32
    struct Case { const char* name; std::string path; };
    const std::string jt = g_work + "\\" + Id("jtarget"), jl = g_work + "\\" + Id("jlink");
    CreateDirectoryA(jt.c_str(), nullptr);
    const bool junction = std::system(("mklink /J \"" + jl + "\" \"" + jt + "\" > NUL").c_str()) == 0;
    Check(junction, "parent-policy/junction-fixture");
    const std::string jparent = g_work + "\\" + Id("jparent");
    CreateDirectoryA(jparent.c_str(), nullptr);
    const std::string jsub = jparent + "\\inner";
    const bool junction2 = std::system(("mklink /J \"" + jsub + "\" \"" + jt + "\" > NUL").c_str()) == 0;
    const std::string open = g_work + "\\" + Id("openacl");
    CreateDirectoryA(open.c_str(), nullptr);
    const bool acl = std::system(("icacls \"" + open + "\" /grant *S-1-1-0:(OI)(CI)(W) > NUL").c_str()) == 0;
    Check(acl, "parent-policy/broad-acl-fixture");
    const Case cases[] = {
        {"junction-parent", jl + "\\a.dump"},
        {"junction-ancestor", jsub + "\\a.dump"},
        {"broad-write-acl", open + "\\a.dump"},
        {"relative", "relative\\a.dump"},
        {"unc", "\\\\localhost\\c$\\a.dump"},
        {"dotdot", g_work + "\\x\\..\\a.dump"},
        {"stream", g_work + "\\a.dump:ads"},
        {"root-parent", g_work.substr(0, 3) + "a.dump"},
    };
    for (const auto& c : cases) {
        if ((std::string(c.name) == "junction-ancestor" && !junction2)) continue;
        const std::string s = Fixture("ppol", Shape::NoTable);
        Outcome o;
        std::string d;
        auto ss = OpenS(s, Id("PP"), o, d);
        std::unique_ptr<ExportToken> t;
        if (!ss || ss->ProbeAndExport(t, d) != Outcome::Proceed) { Check(false, std::string("parent-policy/") + c.name + "/setup", d); continue; }
        Check(ss->CreateArtifact(*t, c.path, d) == nullptr, std::string("parent-policy/") + c.name + "/refused", d);
        Check(GetFileAttributesA(c.path.c_str()) == INVALID_FILE_ATTRIBUTES, std::string("parent-policy/") + c.name + "/no-file-created");
    }
    RemoveDirectoryA(jl.c_str());
    if (junction2) RemoveDirectoryA(jsub.c_str());
    RemoveDirectoryA(jparent.c_str());
    RemoveDirectoryA(jt.c_str());
    RemoveDirectoryA(open.c_str());
#endif
}

// Deterministic Unknown(51): the COMMIT acknowledgement is lost; reconciliation reopens with the SAME id.
static void TestAckLostAfterCommit()
{
    const std::string s = Fixture("ack51a", Shape::NoTable), id = Id("K");
    Flow f = ToVerified(s, id, "ack51a");
    if (!f.ev) { Check(false, "ack51-after/setup", f.detail); return; }
    testing::SetCommitAckLoss(testing::AckLoss::AfterCommit);
    std::string d;
    const Outcome c = f.ss->CommitIdentity(*f.ev, d);
    Check(c == Outcome::Unknown && f.ss->Poisoned(), "ack51-after/unknown-51-poisoned", std::string(ToString(c)) + " " + d);
    Check(f.ss->CommitIdentity(*f.ev, d) == Outcome::Refused, "ack51-after/no-retry-on-same-session", d);
    f.ev.reset(); f.tok.reset(); f.ss.reset();
    Check(IdentityRow(s) == id + "/" + kIdentityCreatedBy, "ack51-after/row-was-committed", IdentityRow(s));
    Outcome o;
    auto r = OpenS(s, id, o, d);
    std::unique_ptr<ExportToken> t;
    const Outcome p = r ? r->ProbeAndExport(t, d) : o;
    Check(p == Outcome::Already && !t, "ack51-after/reconcile-same-id-already-10", std::string(ToString(p)) + " " + d);
}

static void TestAckLostBeforeCommit()
{
    const std::string s = Fixture("ack51b", Shape::NoTable), id = Id("KB");
    Flow f = ToVerified(s, id, "ack51b");
    if (!f.ev) { Check(false, "ack51-before/setup", f.detail); return; }
    testing::SetCommitAckLoss(testing::AckLoss::BeforeCommit);
    std::string d;
    const Outcome c = f.ss->CommitIdentity(*f.ev, d);
    Check(c == Outcome::Unknown && f.ss->Poisoned(), "ack51-before/unknown-51-poisoned", std::string(ToString(c)) + " " + d);
    f.ev.reset(); f.tok.reset(); f.ss.reset();
    Check(IdentityRow(s) == "<absent>", "ack51-before/not-committed", IdentityRow(s));
    // Reconcile with the SAME id: probe says a backup is required again (not 10); a full new run commits 0.
    Flow g = ToVerified(s, id, "ack51b_retry");
    Check(g.probe == Outcome::Proceed, "ack51-before/reconcile-same-id-proceed", g.detail);
    const Outcome c2 = g.ev ? g.ss->CommitIdentity(*g.ev, d) : Outcome::Io;
    Check(c2 == Outcome::Committed && IdentityRow(s) == id + "/" + kIdentityCreatedBy, "ack51-before/same-id-rerun-commits-0", d);
    g.ev.reset(); g.tok.reset(); g.ss.reset();
    Outcome o;
    auto r = OpenS(s, id, o, d);
    std::unique_ptr<ExportToken> t;
    Check(r && r->ProbeAndExport(t, d) == Outcome::Already, "ack51-before/then-already-10", d);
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
#ifdef _WIN32
    if (const char* pr = std::getenv("MMO_PGID_PG_RESTORE")) g_pgRestore = pr;
    else {
        char buf[MAX_PATH];
        if (SearchPathA(nullptr, "pg_restore.exe", nullptr, MAX_PATH, buf, nullptr) > 0) g_pgRestore = buf;
    }
    if (g_pgRestore.empty()) { std::printf("SKIP: pg_restore.exe not found\n"); return 77; }
#endif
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
    TestOldForgedSameDigestNowFails();
    TestForgedSameDigest();
    TestLockHolder();
    TestSourceChanged();
    TestArtifactRestoreMismatch();
    TestDiagnosticOnly();
    TestArtifactCustody();
    TestParentPolicy();
    TestAckLostAfterCommit();
    TestAckLostBeforeCommit();
    TestBackendDeath();
    {
        // Every session-created scratch database was dropped by its session.
        auto r = adm->Exec("SELECT count(*) FROM pg_database WHERE datname LIKE 'mmo\\_identity\\_restore\\_%' AND datname <> $1",
                           {pg::Param::T(g_restoreDb)});
        Check(r.Ok() && r.Rows() == 1 && r.I(0, 0) == 0, "scratch/none-left-behind", r.Ok() && r.Rows() == 1 ? r.Text(0, 0) : "?");
    }
    g_admin.reset();
    for (auto& r : g_refDbs) adm->Run("DROP DATABASE IF EXISTS " + r + " WITH (FORCE)");
    for (auto* db : {&g_targetDb, &g_targetDb2, &g_restoreDb}) adm->Run("DROP DATABASE IF EXISTS " + *db + " WITH (FORCE)");
    std::printf("pg_offline_identity_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
