// v15 phase 3 C2: PostgreSQL capped opener tests (Server/Persistence/PgCappedOpen.h; plans R2 §8, R3 §5, R3.1 T1-T3,
// reviewer conditions of review-r3.1-final.json). Unit cases always run; PG cases need MMO_PG_CONNINFO (conninfo
// WITHOUT password; libpq reads PGPASSWORD / PGPASSFILE). Every PG case uses its own mmo_test_c2_* schemas and drops
// them; pg_terminate_backend targets only backends this process opened (pids recorded here).
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "GameStore.h"
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgGameStore.h"
#include "PgWorldStore.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#include <stdlib.h>
#define MMO_GETPID _getpid
static void SetEnv(const char* k, const char* v) { _putenv_s(k, v ? v : ""); }
#else
#include <sys/wait.h>
#include <unistd.h>
#define MMO_GETPID getpid
static void SetEnv(const char* k, const char* v) { if (v) setenv(k, v, 1); else unsetenv(k); }
#endif

using namespace mmo;
using namespace mmo::persist;
using mmo::store::ApplyPgSchemaUpTo;
using mmo::store::ApplyPgMigrationStepInTx;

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
    std::fflush(stdout);
}
static std::string g_self;
static int SpawnSelf(const char* flag, const std::string& arg)
{
    std::fflush(stdout);
#ifdef _WIN32
    return int(_spawnl(_P_WAIT, g_self.c_str(), g_self.c_str(), flag, arg.c_str(), nullptr));
#else
    pid_t pid = fork();
    if (pid == 0) { execl(g_self.c_str(), g_self.c_str(), flag, arg.c_str(), (char*)nullptr); _exit(127); }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
}
static void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// ================================================================ unit (no PG)

static void UnitTests()
{
    PgTarget t;
    std::string e;
    // T-oc2-sock Unix-socket hosts refused at parse (V1 is TCP only); NULL server endpoint fails closed.
    {
        const char* socks[] = {"/tmp", "/var/run/postgresql", "@abstract"};
        bool all = true;
        for (const char* h : socks) {
            const bool ok = ParsePgTarget(std::string("host=") + h + " port=55432 dbname=db schema=a", t, e);
            if (ok || e != kPgUnixSocketRefused) { all = false; std::printf("  not refused as socket: %s\n", h); }
        }
        Check(all, "T-oc2-sock/parse-refused");
        Check(ParsePgTarget("host=127.0.0.1 port=55432 dbname=db schema=a", t, e) && t.host == "127.0.0.1" &&
                  ParsePgTarget("host=db.example port=5432 dbname=db schema=a", t, e) && t.host == "db.example",
              "T-oc2-sock/control-tcp-host-ok", e);
        std::string w1, w2, w3, w4;
        Check(!CheckServerEndpoint(true, false, w1) && w1 == kPgNullServerEndpoint &&
                  !CheckServerEndpoint(false, true, w2) && w2 == kPgNullServerEndpoint &&
                  !CheckServerEndpoint(true, true, w3) && w3 == kPgNullServerEndpoint && CheckServerEndpoint(false, false, w4),
              "T-oc2-sock/null-server-endpoint-refused");
    }
    // T-oc2-02d options injection in the schema value.
    {
        const char* bad[] = {"schema=a -cdefault_transaction_read_only=on", "schema=a,b", "schema=A", "schema=a'",
                             "schema=a\\ b", "schema=$user", "schema=pg_catalog", "schema=information_schema",
                             "schema=pg_temp_1", "schema=\"a\"", "schema=1a"};
        bool all = true;
        for (const char* b : bad) {
            const std::string spec = std::string("host=127.0.0.1 port=55432 dbname=db ") + b;
            if (ParsePgTarget(spec, t, e)) { all = false; std::printf("  accepted: %s\n", b); }
        }
        Check(all, "T-oc2-02d/options-injection-refused-at-parse");
        Check(ParsePgTarget("host=127.0.0.1 port=55432 dbname=db schema=a_1", t, e) && t.schemas == std::vector<std::string>{"a_1"} &&
                  BuildConninfo(t).find("options='-csearch_path=a_1 -cstatement_timeout=5000 -clock_timeout=3000'") != std::string::npos,
              "T-oc2-02d/control-a_1-accepted", e);
    }
    // T-oc2-02e free options / service / URI / password refused.
    {
        const char* bad[] = {"options=-csearch_path=x", "service=mmo", "hostaddr=127.0.0.1", "sslmode=disable",
                             "application_name=x", "password=secret"};
        bool all = true;
        for (const char* b : bad)
            if (ParsePgTarget(std::string("host=h port=1 dbname=d schema=s ") + b, t, e)) all = false;
        all = all && !ParsePgTarget("postgresql://mmo@127.0.0.1:55432/db", t, e);
        all = all && !ParsePgTarget("host=h port=1 dbname=d schema=s host=h2", t, e);  // duplicate
        Check(all, "T-oc2-02e/free-options-refused");
        Check(ParsePgTarget("host=h port=1 dbname=d user=u schema=s identity=legacy", t, e), "T-oc2-02e/control-plain-fields-ok", e);
    }
    // T-oc2-02h canonical equality.
    {
        PgTarget a, b, c2;
        bool ok = ParsePgTarget("host=Host.Example. port=5432 dbname=mmo schema=a", a, e) &&
                  ParsePgTarget("host=host.example port=5432 dbname=mmo schema=a", b, e) && a == b;
        Check(ok, "T-oc2-02h/host-case-and-trailing-dot-equal");
        ok = ParsePgTarget("host=host.example port=5432 dbname=Mmo schema=a", c2, e) && !(c2 == b);
        Check(ok, "T-oc2-02h/dbname-case-sensitive");
        PgTarget x = b, y = b;
        x.schemas = {"a", "b"};
        y.schemas = {"b", "a"};
        Check(!(x == y), "T-oc2-02h/schema-order-sensitive");
        Check(!ParsePgTarget("host=127.000.0.1 port=1 dbname=d schema=s", t, e) && !ParsePgTarget("host=h port=05432 dbname=d schema=s", t, e),
              "T-oc2-02h/non-canonical-ip-and-port-refused");
        Check(ParsePgTarget("host=::1 port=1 dbname=d schema=s", t, e) && t.host == "::1", "T-oc2-02h/ipv6-canonical");
    }
    // T-ns-multi-schema-refused (parse + opener).
    {
        Check(!ParsePgTarget("host=h port=1 dbname=d schema=a,b", t, e) && e.find("multi-schema") != std::string::npos,
              "T-ns-multi-schema-refused/parse");
        Check(ParsePgTarget("host=h port=1 dbname=d schema=a", t, e), "T-ns-multi-schema-refused/control-single-schema-ok");
    }
    // T-sp-* parser.
    {
        std::vector<std::string> a, b;
        Check(ParseSearchPath("a, b", a) && ParseSearchPath("a,b", b) && a == b && a == std::vector<std::string>{"a", "b"},
              "T-sp-whitespace/parser-equal");
        Check(ParseSearchPath("b,a", a) && ParseSearchPath("a,b", b) && a != b, "T-sp-order/parser-order-kept");
        Check(ParseSearchPath("\"a\"", a) && a == std::vector<std::string>{"a"} && ParseSearchPath("\"a\", b", b) &&
                  b == std::vector<std::string>{"a", "b"},
              "T-sp-quoted/parser-unquotes");
        Check(!ParseSearchPath("\"$user\", public", a) && !ParseSearchPath("a,,b", a) && !ParseSearchPath("\"a", a) &&
                  !ParseSearchPath("a b", a) && !ParseSearchPath("", a),
              "T-sp-quoted/parser-malformed-refused");
        PgTarget one;
        ParsePgTarget("host=h port=1 dbname=d schema=a", one, e);
        Check(BuildConninfo(one).find("-csearch_path=a ") != std::string::npos, "T-sp-whitespace/conninfo-emits-single-schema");
    }
    // T-oc2-cred-b: password in config refused with a fixed message that never contains the value.
    {
        const bool r = ParsePgTarget("host=h port=1 dbname=d schema=s password=Sup3rS3cret", t, e);
        Check(!r && e.find("Sup3rS3cret") == std::string::npos, "T-oc2-cred-b/password-refused-fixed-message");
        ParsePgTarget("host=h port=1 dbname=d user=u schema=s", t, e);
        Check(BuildConninfo(t).find("password") == std::string::npos, "T-oc2-cred-a/conninfo-has-no-password");
    }
    NotTested("T-oc2-cred-c", "the PG backup/restore helper is not implemented in C2 (disabled; deferred pending restore acceptance)");
    // T-pg-migrate-refused: exit 9 before any connection.
    {
        const int64_t before = pg::testing::ConnectAttempts();
        std::string d;
        const int rc = PgMigrateV15("host=127.0.0.1 port=1 dbname=nowhere schema=s identity=test_db_instance_0001", d);
        Check(rc == 9 && pg::testing::ConnectAttempts() == before, "T-pg-migrate-refused/exit9-zero-connections", d);
    }
    // Inventory is version-aware.
    {
        const auto v13 = PgExpectedRelations(13), v14 = PgExpectedRelations(14), v0 = PgExpectedRelations(0);
        auto has = [](const std::vector<std::string>& v, const char* n) { return std::find(v.begin(), v.end(), n) != v.end(); };
        Check(!has(v13, "party_auth_counters") && !has(v13, "mmo_db_identity") && has(v13, "world_ground_item_loot") &&
                  has(v14, "party_auth_counters") && v0 == std::vector<std::string>{"mmo_schema_version"},
              "T-inv-version-aware/unit");
    }
}

// T-oc2-01h static: no pg::Tx and no Reset in the capped open source.
static std::string ReadFile(const std::string& p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
static bool HasTxOrReset(const std::string& src)
{
    for (const char* pat : {"pg::Tx t(", "pg::Tx tx(", "<pg::Tx>", "pg::Tx t{", ".Reset()", "->Reset()"})
        if (src.find(pat) != std::string::npos) return true;
    return false;
}
static void SourceTests()
{
#ifdef MMO_SOURCE_ROOT
    const std::string root = MMO_SOURCE_ROOT;
    const std::string capped = ReadFile(root + "/Server/Persistence/PgCappedOpen.cpp");
    const std::string world = ReadFile(root + "/Server/Persistence/PgWorldStore.cpp");
    Check(!capped.empty() && !HasTxOrReset(capped), "T-oc2-01h/static-no-pg-Tx-no-Reset-in-open");
    Check(HasTxOrReset(world), "T-oc2-01h/static-control-scanner-detects-pg-Tx");
#else
    NotTested("T-oc2-01h/static", "MMO_SOURCE_ROOT not defined");
#endif
}

// ================================================================ PostgreSQL

static std::string g_base;  // MMO_PG_CONNINFO
static std::string g_host, g_port, g_db, g_user;
static std::vector<std::string> g_schemas;
static std::unique_ptr<pg::Conn> g_admin;
static int g_seq = 0;
static std::set<int> g_ourPids;
// Per-run application_name tag on every backend this test opens (admin, Raw, and every OpenCappedPg connection via
// the conninfo seam), so serializer holders are attributable even for a backend the opener connects internally and
// then refuses (e.g. identity mismatch) before its pid could be registered in g_ourPids.
static std::string g_appTag;
static std::string Tagged(const std::string& ci) { return g_appTag.empty() ? ci : ci + " application_name=" + g_appTag; }
static void SetTaggedOverride(std::function<std::string(const std::string&)> f)
{
    pgcap_testing::SetConninfoOverride([f](const std::string& ci) { return Tagged(f ? f(ci) : ci); });
}

static std::string Kv(const std::string& ci, const std::string& key)
{
    std::istringstream in(ci);
    std::string tok;
    while (in >> tok)
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
    return "";
}

static std::string NewSchema(const std::string& tag, bool create = true)
{
    std::string s = "mmo_test_c2_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(++g_seq) + "_" + tag;
    if (s.size() > 63) s.resize(63);
    g_schemas.push_back(s);
    if (create) g_admin->Run("CREATE SCHEMA " + s);
    return s;
}
static std::unique_ptr<pg::Conn> Raw(const std::string& searchPath = "", const std::string& extra = "")
{
    std::string e;
    std::string ci = Tagged(g_base + extra);
    if (!searchPath.empty()) ci += " options='-csearch_path=" + searchPath + "'";
    auto c = pg::Conn::Open(ci, e);
    if (c) g_ourPids.insert(c->BackendPid());
    return c;
}
static bool BuildAt(const std::string& schema, int v)
{
    auto c = Raw(schema);
    std::string e;
    const bool ok = c && ApplyPgSchemaUpTo(*c, v, e);
    if (!ok) std::printf("  BuildAt %s v%d failed: %s\n", schema.c_str(), v, e.c_str());
    return ok;
}
static bool AddIdentity(const std::string& schema, const std::string& id)
{
    return g_admin->Run("CREATE TABLE " + schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), "
                        "db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)") &&
           g_admin->Exec("INSERT INTO " + schema + ".mmo_db_identity VALUES (1, $1, 'pg_capped_open_tests')", {pg::Param::T(id)}).Ok();
}
static std::string Id(const std::string& tag) { return "c2_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(++g_seq) + "_" + tag; }
static PgTarget Target(const std::string& schema, const DbIdentity& id)
{
    PgTarget t;
    std::string e;
    std::string spec = "host=" + g_host + " port=" + g_port + " dbname=" + g_db + " schema=" + schema +
                       " identity=" + (id.legacy ? std::string("legacy") : id.id);
    if (!g_user.empty()) spec += " user=" + g_user;
    if (!ParsePgTarget(spec, t, e)) std::printf("  target parse failed: %s\n", e.c_str());
    return t;
}
static CapPolicy Policy(DbMode m, const DbIdentity& id, bool create = false)
{
    CapPolicy p;
    p.mode = m;
    p.expected = id;
    p.allowCreate = create;
    return p;
}
static std::unique_ptr<DeploymentSession> Session(const PgTarget& t)
{
    deploy::LockStatus st;
    std::string e;
    auto s = DeploymentSession::Acquire(t, deploy::LockMode::Shared, st, e);
    if (!s) std::printf("  session acquire failed: %s %s\n", deploy::ToString(st), e.c_str());
    else g_ourPids.insert(s->LockBackendPid());
    return s;
}
struct Opened {
    std::unique_ptr<DeploymentSession> session;
    std::unique_ptr<pg::Conn> conn;
    OpenRefusal why = OpenRefusal::Io;
    std::string detail;
};
static Opened Open(const std::string& schema, const DbIdentity& id, DbMode m = DbMode::V1, bool create = false)
{
    Opened o;
    const PgTarget t = Target(schema, id);
    o.session = Session(t);
    if (!o.session) return o;
    o.conn = OpenCappedPg(*o.session, t, Policy(m, id, create), o.why, o.detail);
    if (o.conn) g_ourPids.insert(o.conn->BackendPid());
    return o;
}
static std::string Q1(pg::Conn& c, const std::string& sql, const std::vector<pg::Param>& p = {})
{
    auto r = c.Exec(sql, p);
    if (!r.Ok() || r.Rows() < 1) return "<err>";
    return r.IsNull(0, 0) ? "<null>" : r.Text(0, 0);
}
static int Version(const std::string& schema) { return std::atoi(Q1(*g_admin, "SELECT version FROM " + schema + ".mmo_schema_version").c_str()); }
static bool HasRel(const std::string& schema, const std::string& rel)
{
    return Q1(*g_admin, "SELECT to_regclass($1) IS NOT NULL", {pg::Param::T(schema + "." + rel)}) == "t";
}
// Catalog + content digest of one schema (relfilenode and xmin of every pg_class row included).
static std::string Digest(const std::string& schema)
{
    const std::string cat = Q1(*g_admin,
        "SELECT encode(sha256(convert_to(coalesce(string_agg(x, '|' ORDER BY x), ''), 'UTF8')), 'hex') FROM ("
        " SELECT 'c:' || c.relname || ':' || c.relkind || ':' || c.relfilenode || ':' || c.xmin::text AS x FROM pg_class c"
        "  WHERE c.relnamespace = $1::text::regnamespace"
        " UNION ALL SELECT 'a:' || c.relname || ':' || a.attname || ':' || a.atttypid || ':' || a.attnum || ':' || a.attnotnull"
        "  FROM pg_attribute a JOIN pg_class c ON c.oid = a.attrelid WHERE c.relnamespace = $1::text::regnamespace AND a.attnum > 0 AND NOT a.attisdropped"
        " UNION ALL SELECT 'k:' || conname || ':' || pg_get_constraintdef(oid) FROM pg_constraint WHERE connamespace = $1::text::regnamespace"
        " UNION ALL SELECT 'i:' || i.indexrelid::regclass::text FROM pg_index i JOIN pg_class c ON c.oid = i.indrelid WHERE c.relnamespace = $1::text::regnamespace"
        " UNION ALL SELECT 't:' || tgname FROM pg_trigger t JOIN pg_class c ON c.oid = t.tgrelid WHERE c.relnamespace = $1::text::regnamespace) q",
        {pg::Param::T(schema)});
    std::string content;
    auto tabs = g_admin->Exec("SELECT relname FROM pg_class WHERE relnamespace = $1::text::regnamespace AND relkind = 'r' ORDER BY relname",
                              {pg::Param::T(schema)});
    for (int i = 0; tabs.Ok() && i < tabs.Rows(); ++i) {
        const std::string tb = tabs.Text(i, 0);
        content += tb + "=" + Q1(*g_admin, "SELECT encode(sha256(convert_to(coalesce(string_agg(t::text, '|' ORDER BY t::text), ''), 'UTF8')), 'hex') FROM " +
                                               schema + "." + tb + " t") + ";";
    }
    return cat + "#" + content;
}
static std::vector<int> AdvisoryHolders(int64_t key)
{
    std::vector<int> out;
    auto r = g_admin->Exec("SELECT pid FROM pg_locks WHERE locktype = 'advisory' AND granted AND objsubid = 1 "
                           "AND classid::int8 = (($1::int8 >> 32) & 4294967295) AND objid::int8 = ($1::int8 & 4294967295) ORDER BY pid",
                           {pg::Param::I(key)});
    for (int i = 0; r.Ok() && i < r.Rows(); ++i) out.push_back(int(r.I(i, 0)));
    return out;
}
// The schema-serializer advisory key is cluster-global: any other process applying a schema on the shared dev
// cluster may legitimately hold it. Assertions about "released" must therefore only look at backends this test opened.
static std::vector<int> OurAdvisoryHolders(int64_t key)
{
    std::set<int> tagged;
    auto r = g_admin->Exec("SELECT l.pid FROM pg_locks l JOIN pg_stat_activity a USING (pid) WHERE l.locktype = 'advisory' AND l.granted "
                           "AND l.objsubid = 1 AND l.classid::int8 = (($1::int8 >> 32) & 4294967295) AND l.objid::int8 = ($1::int8 & 4294967295) "
                           "AND a.application_name = $2",
                           {pg::Param::I(key), pg::Param::T(g_appTag)});
    for (int i = 0; r.Ok() && i < r.Rows(); ++i) tagged.insert(int(r.I(i, 0)));
    std::vector<int> out;
    for (int pid : AdvisoryHolders(key)) if (g_ourPids.count(pid) || tagged.count(pid)) out.push_back(pid);
    return out;
}
static bool Terminate(int pid)
{
    if (!g_ourPids.count(pid)) { std::printf("  refusing to terminate a backend not opened here (%d)\n", pid); return false; }
    const bool ok = Q1(*g_admin, "SELECT pg_terminate_backend($1::int)", {pg::Param::I(pid)}) == "t";
    for (int i = 0; i < 100; ++i) {  // backend exit is asynchronous
        if (Q1(*g_admin, "SELECT count(*) FROM pg_stat_activity WHERE pid = $1::int", {pg::Param::I(pid)}) == "0") break;
        Sleep(20);
    }
    return ok;
}
static bool WaitWaiting(int pid)
{
    for (int i = 0; i < 250; ++i) {
        if (Q1(*g_admin, "SELECT count(*) FROM pg_locks WHERE pid = $1::int AND NOT granted", {pg::Param::I(pid)}) != "0") return true;
        Sleep(20);
    }
    return false;
}
static bool TryExclusive(pg::Conn& m, int64_t key) { return Q1(m, "SELECT pg_try_advisory_lock($1::int8)", {pg::Param::I(key)}) == "t"; }

// ---------------------------------------------------------------- OC2-01 refusal / migration paths

static void TestOc201()
{
    // T-oc2-01a: v13 legacy DB, configured exact id -> refused BYTE-IDENTICAL; control: legacy migrates (digest changes).
    {
        const std::string s = NewSchema("v13");
        BuildAt(s, 13);
        const std::string d0 = Digest(s);
        const std::string id = Id("x");
        Opened o = Open(s, DbIdentity::Exact(id));
        const int64_t key = o.session ? o.session->Key() : 0;
        Check(!o.conn && (o.why == OpenRefusal::IdentityMissing || o.why == OpenRefusal::IdentityMismatch),
              "T-oc2-01a/wrong-id-v13-refused", ToString(o.why) + std::string(" ") + o.detail);
        Check(Digest(s) == d0 && Version(s) == 13 && !HasRel(s, "mmo_db_identity"), "T-oc2-01a/byte-identical-catalog-and-content");
        // K is shared by every deployment on this database (other suites under ctest -j4): count only our backends (R-30).
        const auto holders = OurAdvisoryHolders(key);
        Check(holders.size() == 1 && holders[0] == o.session->LockBackendPid() && OurAdvisoryHolders(pg::kSchemaSerializerKey).empty(),
              "T-oc2-01a/opener-released-K-and-S");
        o.session.reset();
        Opened ok = Open(s, DbIdentity::Legacy());
        Check(ok.conn && Version(s) == 14 && Digest(s) != d0, "T-oc2-01a/control-legacy-migrates-digest-changes",
              ToString(ok.why) + std::string(" ") + ok.detail);
    }
    // T-oc2-01b: v14 identified Y, open X -> refused unchanged; open Y -> Ready unchanged.
    {
        const std::string s = NewSchema("v14id");
        BuildAt(s, 14);
        const std::string y = Id("y");
        AddIdentity(s, y);
        const std::string d0 = Digest(s);
        Opened bad = Open(s, DbIdentity::Exact(Id("x")));
        Check(!bad.conn && bad.why == OpenRefusal::IdentityMismatch && Digest(s) == d0, "T-oc2-01b/wrong-id-v14-refused-unchanged", ToString(bad.why));
        Opened leg = Open(s, DbIdentity::Legacy());
        Check(!leg.conn && leg.why == OpenRefusal::IdentityMismatch && Digest(s) == d0, "T-id-default-legacy/identified-db-refuses-legacy");
        Opened good = Open(s, DbIdentity::Exact(y));
        Check(good.conn && Digest(s) == d0, "T-oc2-01b/control-right-id-ready-unchanged", ToString(good.why) + std::string(" ") + good.detail);
    }
    {
        const std::string s = NewSchema("leg14");
        BuildAt(s, 14);
        Opened o = Open(s, DbIdentity::Legacy());
        Check(o.conn != nullptr, "T-id-default-legacy/legacy-14-opens", o.detail);
    }
    // T-oc2-01c: empty schema, no flag -> not initialized, nothing created; control create.
    {
        const std::string s = NewSchema("empty");
        const std::string d0 = Digest(s);
        Opened o = Open(s, DbIdentity::Legacy());
        Check(!o.conn && o.why == OpenRefusal::IdentityMissing && !HasRel(s, "mmo_schema_version") && Digest(s) == d0,
              "T-oc2-01c/missing-no-create", ToString(o.why));
        o.session.reset();
        Opened c = Open(s, DbIdentity::Legacy(), DbMode::V1, true);
        Check(c.conn && Version(s) == 14, "T-oc2-01c/control-create-flag-creates-at-14", c.detail);
        Opened x = Open(NewSchema("empty_id"), DbIdentity::Exact(Id("x")), DbMode::V1, true);
        Check(!x.conn && x.why == OpenRefusal::Config, "T-oc2-01c/create-with-exact-id-refused-config");
    }
    // T-oc2-01d: foreign table, create flag -> Config, unchanged.
    {
        const std::string s = NewSchema("foreign");
        g_admin->Run("CREATE TABLE " + s + ".unrelated (a INT)");
        const std::string d0 = Digest(s);
        Opened o = Open(s, DbIdentity::Legacy(), DbMode::V1, true);
        Check(!o.conn && o.why == OpenRefusal::Config && Digest(s) == d0 && !HasRel(s, "mmo_schema_version"),
              "T-oc2-01d/missing-foreign-refused-unchanged", ToString(o.why));
    }
    // T-oc2-01e: version 16 -> NewerThanBuild; V1 on 15 -> AboveCap; control V15 on 15 + id -> Ready.
    {
        const std::string s = NewSchema("v15");
        BuildAt(s, 15);
        const std::string id = Id("v15");
        AddIdentity(s, id);
        const std::string d15 = Digest(s);
        Opened v1 = Open(s, DbIdentity::Exact(id));
        Check(!v1.conn && v1.why == OpenRefusal::AboveCap && Digest(s) == d15, "T-oc2-01e/v1-on-15-abovecap-unchanged", ToString(v1.why));
        v1.session.reset();
        Opened v15 = Open(s, DbIdentity::Exact(id), DbMode::V15);
        Check(v15.conn && Digest(s) == d15, "T-oc2-01e/control-v15-on-15-ready", ToString(v15.why) + std::string(" ") + v15.detail);
        v15 = Opened{};
        const std::string s16 = NewSchema("v16");
        BuildAt(s16, 15);
        g_admin->Run("UPDATE " + s16 + ".mmo_schema_version SET version = 16");
        const std::string d16 = Digest(s16);
        Opened o = Open(s16, DbIdentity::Legacy());
        Check(!o.conn && o.why == OpenRefusal::NewerThanBuild && Digest(s16) == d16, "T-oc2-01e/too-new-refused-unchanged", ToString(o.why));
    }
    // T-oc2-01f: v13 legacy, V15 -> BelowRequired, unchanged.
    {
        const std::string s = NewSchema("v13v15");
        BuildAt(s, 13);
        const std::string d0 = Digest(s);
        Opened o = Open(s, DbIdentity::Exact(Id("z")), DbMode::V15);
        Check(!o.conn && o.why == OpenRefusal::BelowRequired && Digest(s) == d0, "T-oc2-01f/v15-never-migrates", ToString(o.why));
        Opened l = Open(s, DbIdentity::Legacy(), DbMode::V15);
        Check(!l.conn && l.why == OpenRefusal::Config && Digest(s) == d0, "T-oc2-01f/v15-legacy-config");
    }
    // T-oc2-01g: intruder bumps the version between precheck and step -> refused, no partial step; control.
    {
        const std::string s = NewSchema("recheck");
        BuildAt(s, 12);
        pgcap_testing::SetAfterPrecheckHook([&](int) {
            g_admin->Run("UPDATE " + s + ".mmo_schema_version SET version = 13");
        });
        Opened o = Open(s, DbIdentity::Legacy());
        pgcap_testing::SetAfterPrecheckHook(nullptr);
        Check(!o.conn && o.why == OpenRefusal::Config && Version(s) == 13 && !HasRel(s, "world_ground_item_loot"),
              "T-oc2-01g/recheck-in-tx-refuses-no-partial-step", ToString(o.why) + std::string(" ") + o.detail);
        const std::string s2 = NewSchema("recheck_ok");
        BuildAt(s2, 12);
        Opened ok = Open(s2, DbIdentity::Legacy());
        Check(ok.conn && Version(s2) == 14, "T-oc2-01g/control-no-intruder-migrates");
    }
    // T-oc2-01i: legacy ApplyPgSchemaUpTo inside an open transaction fails closed; idle applies.
    {
        const std::string s = NewSchema("nested");
        BuildAt(s, 12);
        auto c = Raw(s);
        std::string e;
        c->Run("BEGIN");
        const bool nested = ApplyPgSchemaUpTo(*c, 13, e);
        c->Run("ROLLBACK");
        Check(!nested && Version(s) == 12, "T-oc2-01i/nested-tx-fail-closed");
        Check(ApplyPgSchemaUpTo(*c, 13, e) && Version(s) == 13, "T-oc2-01i/control-idle-applies");
        // T-oc2-01h runtime: the step function requires the caller's transaction.
        Check(!ApplyPgMigrationStepInTx(*c, 13, e) && Version(s) == 13, "T-oc2-01h/step-on-idle-refused");
        c->Run("BEGIN");
        const bool in = ApplyPgMigrationStepInTx(*c, 13, e);
        c->Run(in ? "COMMIT" : "ROLLBACK");
        Check(in && Version(s) == 14, "T-oc2-01h/control-step-inside-begin-ok", e);
    }
    // T-oc2-01j: backend killed between precheck and the first step -> Io, no reconnect, unchanged; control.
    {
        const std::string s = NewSchema("kill");
        BuildAt(s, 12);
        const std::string d0 = Digest(s);
        int64_t connects = 0;
        pgcap_testing::SetAfterPrecheckHook([&](int pid) {
            g_ourPids.insert(pid);
            Terminate(pid);
            connects = pg::testing::ConnectAttempts();
        });
        Opened o = Open(s, DbIdentity::Legacy());
        pgcap_testing::SetAfterPrecheckHook(nullptr);
        Check(!o.conn && o.why == OpenRefusal::Io && pg::testing::ConnectAttempts() == connects && Digest(s) == d0 && Version(s) == 12,
              "T-oc2-01j/reset-during-open-is-Io-no-reconnect-unchanged", ToString(o.why) + std::string(" ") + o.detail);
        o.session.reset();
        Opened ok = Open(s, DbIdentity::Legacy());
        Check(ok.conn && Version(s) == 14, "T-oc2-01j/control-no-kill-succeeds");
    }
    // T-oc2-01k: a write injected into the READ ONLY precheck -> server error 25006.
    {
        const std::string s = NewSchema("ro");
        BuildAt(s, 12);
        const std::string d0 = Digest(s);
        pgcap_testing::SetPrecheckInjectSql("CREATE TABLE " + s + ".injected (a INT)");
        Opened o = Open(s, DbIdentity::Legacy());
        pgcap_testing::SetPrecheckInjectSql("");
        Check(!o.conn && o.detail.find("25006") != std::string::npos && Digest(s) == d0, "T-oc2-01k/read-only-precheck-25006", o.detail);
    }
}

// ---------------------------------------------------------------- transactions (R3.1 T1)

static void TestTxBoundaries()
{
    const std::string s = NewSchema("tx");
    BuildAt(s, 12);
    // T-tx-probe-idle-refused
    {
        auto c = Raw(s);
        const std::string marker = "SELECT 'c2marker_" + std::to_string(MMO_GETPID()) + "'";
        c->Run(marker);
        PgProbe p;
        const ProbeStatus st = ProbeStateInTx(*c, s, p);
        const std::string last = Q1(*g_admin, "SELECT query FROM pg_stat_activity WHERE pid = $1::int", {pg::Param::I(c->BackendPid())});
        Check(st == ProbeStatus::ProtocolMisuse && last == marker && c->Idle(), "T-tx-probe-idle-refused/no-statement-sent", last);
        c->Run("BEGIN");
        const ProbeStatus st2 = ProbeStateInTx(*c, s, p);
        const std::string last2 = Q1(*g_admin, "SELECT query FROM pg_stat_activity WHERE pid = $1::int", {pg::Param::I(c->BackendPid())});
        c->Run("ROLLBACK");
        Check(st2 == ProbeStatus::Ok && last2 != marker && p.version == 12 && p.missing.empty(), "T-tx-probe-idle-refused/control-in-tx-probe-runs");
    }
    // T-tx-no-nested-begin
    {
        auto c = Raw(s);
        c->Run("BEGIN");
        const std::string x1 = Q1(*c, "SELECT txid_current()");
        PgProbe p;
        ProbeStateInTx(*c, s, p);
        const std::string x2 = Q1(*c, "SELECT txid_current()");
        const bool inTx = !c->Idle();
        c->Run("COMMIT");
        c->Run("BEGIN");
        const std::string x3 = Q1(*c, "SELECT txid_current()");
        c->Run("COMMIT");
        Check(x1 == x2 && inTx, "T-tx-no-nested-begin/same-xact-across-probe", x1 + "/" + x2);
        Check(x3 != x1, "T-tx-no-nested-begin/control-new-tx-new-xid");
    }
    // T-tx-no-reset: failed step + ROLLBACK keeps the same backend pid.
    {
        auto c = Raw(s);
        const int pid0 = c->BackendPid();
        const int64_t n0 = pg::testing::ConnectAttempts();
        std::string e;
        const int64_t key = deploy::PgDeployLockKey("legacy");
        const bool bad = pgcap_testing::MigrationStep(*c, s, key, 11, DbIdentity::Legacy(), e);
        Check(!bad && c->BackendPid() == pid0 && c->Idle() && pg::testing::ConnectAttempts() == n0 && Version(s) == 12,
              "T-tx-no-reset/failed-step-same-pid", e);
        const bool good = pgcap_testing::MigrationStep(*c, s, key, 12, DbIdentity::Legacy(), e);
        Check(good && c->BackendPid() == pid0 && Version(s) == 13, "T-tx-no-reset/control-step-commits", e);
    }
}

// ---------------------------------------------------------------- namespace / target binding (OC2-02, R3.1 T2/T3)

static void TestBinding()
{
    // T-ns-missing-primary-present-secondary
    {
        const std::string a = NewSchema("prim"), b = NewSchema("sec");
        BuildAt(b, 14);
        auto c = Raw(a + "," + b);
        c->Run("BEGIN");
        PgProbe p;
        const ProbeStatus st = ProbeStateInTx(*c, a, p);
        const std::string unq = Q1(*c, "SELECT version FROM mmo_schema_version");
        c->Run("ROLLBACK");
        Check(st == ProbeStatus::Ok && !p.versionTable, "T-ns-missing-primary-present-secondary/qualified-probe-missing");
        Check(unq == "14", "T-ns-missing-primary-present-secondary/control-unqualified-resolves-secondary", unq);
        Opened o = Open(a, DbIdentity::Legacy());
        Check(!o.conn && o.why == OpenRefusal::IdentityMissing && Version(b) == 14, "T-ns-missing-primary-present-secondary/open-refuses");
        // Multi-schema target handed to the opener directly: refused before any connection.
        PgTarget t2 = Target(a, DbIdentity::Legacy());
        auto sess = Session(t2);
        t2.schemas = {a, b};
        OpenRefusal why;
        std::string d;
        const int64_t n0 = pg::testing::ConnectAttempts();
        auto c2 = OpenCappedPg(*sess, t2, Policy(DbMode::V1, DbIdentity::Legacy()), why, d);
        Check(!c2 && why == OpenRefusal::Config && pg::testing::ConnectAttempts() == n0, "T-ns-multi-schema-refused/opener-no-connect");
    }
    // T-oc2-02a / T-sp-order: connection forced to b,a vs target [a,b]; control a,b.
    {
        const std::string a = NewSchema("oa"), b = NewSchema("ob");
        PgTarget t = Target(a, DbIdentity::Legacy());
        t.schemas = {a, b};
        auto probe = Raw(a);
        PgBinding b0{Q1(*probe, "SELECT current_database()"), Q1(*probe, "SELECT coalesce(host(inet_server_addr()),'unix')"),
                     std::atoi(Q1(*probe, "SELECT inet_server_port()").c_str())};
        std::string why;
        std::string e;
        auto mk = [&](const std::string& sp) {
            return pg::Conn::Open(g_base + " options='-csearch_path=" + sp + " -cstatement_timeout=5000 -clock_timeout=3000'", e);
        };
        auto cba = mk(b + "," + a), cab = mk(a + "," + b), cws = mk(a + ",\\\\ " + b);
        Check(cba && !VerifyBinding(*cba, t, b0, why), "T-oc2-02a/T-sp-order/reordered-refused", why);
        Check(cab && VerifyBinding(*cab, t, b0, why), "T-oc2-02a/control-ordered-accepted", why);
        const std::string rendered = cws ? Q1(*cws, "SHOW search_path") : "<none>";
        Check(cws && VerifyBinding(*cws, t, b0, why), "T-sp-whitespace/pg-a-comma-space-b-accepted", rendered + " " + why);
        auto cq = mk("\"" + a + "\"");
        PgTarget t1 = Target(a, DbIdentity::Legacy());
        Check(cq && VerifyBinding(*cq, t1, b0, why), "T-sp-quoted/pg-quoted-accepted", cq ? Q1(*cq, "SHOW search_path") : "");
    }
    // T-oc2-02b wrong schema / T-oc2-02c missing schema: refused before K.
    {
        const std::string s = NewSchema("right"), other = NewSchema("other");
        BuildAt(s, 14);
        BuildAt(other, 14);
        const PgTarget t = Target(s, DbIdentity::Legacy());
        auto sess = Session(t);
        SetTaggedOverride([&](const std::string& ci) {
            const size_t p = ci.find("-csearch_path=" + s);
            return p == std::string::npos ? ci : ci.substr(0, p) + "-csearch_path=" + other + ci.substr(p + 14 + s.size());
        });
        OpenRefusal why;
        std::string d;
        auto c = OpenCappedPg(*sess, t, Policy(DbMode::V1, DbIdentity::Legacy()), why, d);
        SetTaggedOverride(nullptr);
        // K is shared by every deployment on this database (other suites under ctest -j4): count only our backends (R-30).
        const auto holders = OurAdvisoryHolders(sess->Key());
        Check(!c && why == OpenRefusal::Config && holders.size() == 1 && holders[0] == sess->LockBackendPid(),
              "T-oc2-02b/wrong-schema-refused-before-K", d);
        auto ok = OpenCappedPg(*sess, t, Policy(DbMode::V1, DbIdentity::Legacy()), why, d);
        Check(ok != nullptr, "T-oc2-02b/control-right-schema-opens", d);
        ok.reset();
        sess.reset();
        const std::string ghost = NewSchema("ghost", false);
        Opened g = Open(ghost, DbIdentity::Legacy());
        Check(!g.conn && g.why == OpenRefusal::Config && g.detail.find("current_schemas") != std::string::npos, "T-oc2-02c/missing-schema-refused", g.detail);
    }
    // Explicit `public` as the authoritative schema: parse, conninfo, binding. (No writes to public.)
    {
        PgTarget t = Target("public", DbIdentity::Legacy());
        Check(t.schemas == std::vector<std::string>{"public"} && BuildConninfo(t).find("-csearch_path=public ") != std::string::npos,
              "T-public-authoritative/parse-and-conninfo");
        auto sess = Session(t);
        std::string e;
        auto c = sess ? pg::Conn::Open(BuildConninfo(t), e) : nullptr;
        std::string why;
        Check(c && VerifyBinding(*c, t, sess->Binding(), why), "T-public-authoritative/binding-verified", why);
        NotTested("T-public-authoritative/full-open", "the rules allow only own mmo_test_* schemas: no MMO tables may be created in public");
    }
    // T-oc2-02g: env PGOPTIONS vs the explicit options keyword. Run in a CHILD process whose environment has PGOPTIONS
    // from its start (libpq reads its environment through its own CRT, so an in-process putenv is not reliable).
    {
        const std::string s = NewSchema("pgopt");
        BuildAt(s, 14);
        const char* prev = std::getenv("PGOPTIONS");
        const std::string saved = prev ? prev : "";
        SetEnv("PGOPTIONS", "-csearch_path=evil_c2 -cstatement_timeout=0");
        const int rc = SpawnSelf("--pgoptions-child", s);
        if (prev) SetEnv("PGOPTIONS", saved.c_str()); else SetEnv("PGOPTIONS", nullptr);
        Check(rc != 1 && rc != 3, "T-oc2-02g/control-pgoptions-active-without-explicit-options", "child rc " + std::to_string(rc));
        Check(rc == 0, "T-oc2-02g/pgoptions-overridden-by-explicit-options", "child rc " + std::to_string(rc));
        std::printf("  T-oc2-02g behaviour: %s\n", rc == 0 ? "explicit options OVERRIDE env PGOPTIONS (capped search_path = target schema)"
                                                          : "NOT overridden or not observable (see child rc)");
    }
    // T-pg-wrong-db-binding (+ bypass) and wrong port.
    {
        const std::string s = NewSchema("wdb");
        BuildAt(s, 14);
        const PgTarget t = Target(s, DbIdentity::Legacy());
        auto sess = Session(t);
        PgTarget other = t;
        other.dbname = "postgres";
        OpenRefusal why;
        std::string d;
        const int64_t n0 = pg::testing::ConnectAttempts();
        auto c = OpenCappedPg(*sess, other, Policy(DbMode::V1, DbIdentity::Legacy()), why, d);
        Check(!c && why == OpenRefusal::Config && pg::testing::ConnectAttempts() == n0, "T-pg-wrong-db-binding/target-mismatch-before-connect");
        SetTaggedOverride([](const std::string& ci) {
            const size_t p = ci.find("dbname='");
            const size_t q = ci.find('\'', p + 8);
            return ci.substr(0, p) + "dbname='postgres'" + ci.substr(q + 1);
        });
        c = OpenCappedPg(*sess, t, Policy(DbMode::V1, DbIdentity::Legacy()), why, d);
        SetTaggedOverride(nullptr);
        if (!c && why == OpenRefusal::Io)
            NotTested("T-pg-wrong-db-binding/bypass", "a connection to the postgres database is not permitted: " + d);
        else
            Check(!c && why == OpenRefusal::Config && d == "wrong database", "T-pg-wrong-db-binding/bypass-current_database-refused", d);
        auto okc = OpenCappedPg(*sess, t, Policy(DbMode::V1, DbIdentity::Legacy()), why, d);
        Check(okc != nullptr, "T-pg-wrong-db-binding/control-A-opens", d);
        // Wrong port on a real connection: target port differs, and B0 port differs.
        std::string e, w1, w2;
        auto rc = pg::Conn::Open(BuildConninfo(t), e);
        PgTarget tp = t;
        tp.port = uint16_t(t.port + 1);
        PgBinding b0 = sess->Binding();
        PgBinding bp = b0;
        bp.port = b0.port + 1;
        Check(rc && !VerifyBinding(*rc, tp, b0, w1) && w1 == "wrong server port" && !VerifyBinding(*rc, t, bp, w2) &&
                  VerifyBinding(*rc, t, b0, e),
              "T-pg-wrong-port-binding/port-mismatch-refused", w1 + "|" + w2);
        NotTested("T-pg-wrong-port-binding/second-cluster", "no second cluster may be used (55442 is forbidden)");
    }
    // T-oc2-cred-a: the PGPASSWORD value never appears in conninfo or any detail string (value never printed).
    {
        const char* pw = std::getenv("PGPASSWORD");
        if (!pw || !*pw) { NotTested("T-oc2-cred-a/env-scan", "PGPASSWORD not set (password from a pgpass file)"); }
        else {
            const std::string s = NewSchema("cred");
            Opened o = Open(s, DbIdentity::Legacy());
            const std::string all = BuildConninfo(Target(s, DbIdentity::Legacy())) + o.detail;
            Check(all.find(pw) == std::string::npos, "T-oc2-cred-a/password-absent-from-conninfo-and-details");
        }
    }
}

// ---------------------------------------------------------------- fences (OC1-01, OC1-02)

static int64_t CountRows(const std::string& s) { return std::atoll(Q1(*g_admin, "SELECT count(*) FROM " + s + ".fence_rows").c_str()); }
static bool InsertRow(pg::Conn& c, const std::string& s)
{
    pg::Tx t(c);
    if (!t.begun()) return false;
    if (!c.Exec("INSERT INTO " + s + ".fence_rows VALUES (clock_timestamp())").Ok()) return false;
    return t.Commit();
}
struct FenceFixture {
    std::string schema, id;
};
static FenceFixture MakeFenceSchema(const std::string& tag)
{
    FenceFixture f{NewSchema(tag), Id(tag)};
    BuildAt(f.schema, 14);
    AddIdentity(f.schema, f.id);
    g_admin->Run("CREATE TABLE " + f.schema + ".fence_rows (ts TIMESTAMPTZ NOT NULL)");
    return f;
}

static void TestFences()
{
    // T-pg-store-lock-held
    {
        FenceFixture f = MakeFenceSchema("held");
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        const auto h = AdvisoryHolders(o.session ? o.session->Key() : 0);
        auto raw = Raw(f.schema);
        Check(o.conn && std::count(h.begin(), h.end(), o.conn->BackendPid()) == 1 && std::count(h.begin(), h.end(), raw->BackendPid()) == 0,
              "T-pg-store-lock-held/store-pid-holds-shared-K-control-raw-none", o.detail);
    }
    // T-pg-lost-fence
    {
        FenceFixture f = MakeFenceSchema("lost");
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        if (!o.conn) { Check(false, "T-pg-lost-fence/setup", o.detail); return; }
        const int64_t key = o.session->Key();
        pg::Conn* c = o.conn.get();
        const pg::CapExpect ex = ExpectFenceOf(o.session->Target());
        auto store = store::PgGameStore::AdoptCapped(std::move(o.conn), 1000, 14, &ex);
        Terminate(o.session->LockBackendPid());  // the dedicated session dies; health is NOT polled (paused)
        Check(InsertRow(*c, f.schema), "T-pg-lost-fence/store-continues-after-session-loss");
        auto m = Raw(f.schema);
        Check(!TryExclusive(*m, key), "T-pg-lost-fence/migrator-refused-while-store-conn-lives");
        const int64_t rows = CountRows(f.schema);
        Terminate(c->BackendPid());
        bool got = false;
        for (int i = 0; i < 100 && !got; ++i) { got = TryExclusive(*m, key); if (!got) Sleep(20); }
        Check(got, "T-pg-lost-fence/migrator-acquires-after-store-conn-ends");
        const bool wrote = InsertRow(*c, f.schema);
        auto lr = store->LoadCharacter(1);
        Check(!wrote && c->OwnershipLost() && c->Poisoned() && CountRows(f.schema) == rows &&
                  lr.error() == Error::OwnershipLost,
              "T-pg-lost-fence/store-writes-refused-OwnershipLost-zero-rows");
        m.reset();
    }
    // T-pg-lost-fence negative control: K fence disabled -> overlap.
    {
        pg::testing::SetDeployKeyFenceDisabled(true);
        FenceFixture f = MakeFenceSchema("nofence");
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        const int64_t key = o.session ? o.session->Key() : 0;
        if (o.session) Terminate(o.session->LockBackendPid());
        auto m = Raw(f.schema);
        bool got = false;
        for (int i = 0; i < 100 && !got; ++i) { got = TryExclusive(*m, key); if (!got) Sleep(20); }
        const bool wrote = o.conn && InsertRow(*o.conn, f.schema);
        pg::testing::SetDeployKeyFenceDisabled(false);
        Check(got && wrote, "T-pg-lost-fence/negative-control-without-K-overlap-shown");
    }
    // T-pg-health-paused-migrator
    {
        FenceFixture f = MakeFenceSchema("paused");
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        if (!o.conn) { Check(false, "T-pg-health-paused-migrator/setup", o.detail); return; }
        const int64_t key = o.session->Key();
        Terminate(o.session->LockBackendPid());
        auto m = Raw(f.schema);
        bool ever = false;
        bool writes = true;
        for (int i = 0; i < 40; ++i) {
            ever = ever || TryExclusive(*m, key);
            writes = writes && InsertRow(*o.conn, f.schema);
            Sleep(25);
        }
        o.conn.reset();  // last store connection ends
        bool got = false;
        for (int i = 0; i < 100 && !got; ++i) { got = TryExclusive(*m, key); if (!got) Sleep(20); }
        const std::string grant = Q1(*m, "SELECT clock_timestamp()");
        const std::string later = Q1(*g_admin, "SELECT count(*) FROM " + f.schema + ".fence_rows WHERE ts >= $1::timestamptz", {pg::Param::T(grant)});
        Check(!ever && writes && got && later == "0", "T-pg-health-paused-migrator/never-overlaps", later);
    }
    // T-pg-reset-reacquire (+ control) and T-oc2-02f reset-keeps-path.
    {
        FenceFixture f = MakeFenceSchema("reacq");
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        if (!o.conn) { Check(false, "T-pg-reset-reacquire/setup", o.detail); return; }
        const int64_t key = o.session->Key();
        const int pid0 = o.conn->BackendPid();
        Terminate(pid0);
        const bool wrote = InsertRow(*o.conn, f.schema);  // Tx: Reset -> hook re-verifies + re-acquires
        const int pid1 = o.conn->BackendPid();
        const auto h = AdvisoryHolders(key);
        Check(wrote && pid1 != pid0 && pid1 != 0 && std::count(h.begin(), h.end(), pid1) == 1,
              "T-pg-reset-reacquire/control-no-migrator-reacquires-and-serves");
        g_ourPids.insert(pid1);
        std::string why;
        Check(VerifyBinding(*o.conn, Target(f.schema, DbIdentity::Exact(f.id)), o.session->Binding(), why) &&
                  Q1(*o.conn, "SHOW search_path") == f.schema,
              "T-oc2-02f/reset-keeps-path-and-timeouts", why);
        // Now with a migrator holding exclusive K.
        o.session.reset();  // the soft session also holds shared K
        const int64_t rows = CountRows(f.schema);
        Terminate(pid1);
        auto m = Raw(f.schema);
        bool got = false;
        for (int i = 0; i < 100 && !got; ++i) { got = TryExclusive(*m, key); if (!got) Sleep(20); }
        const bool wrote2 = InsertRow(*o.conn, f.schema);
        Check(got && !wrote2 && o.conn->Poisoned() && o.conn->OwnershipLost() && CountRows(f.schema) == rows,
              "T-pg-reset-reacquire/migrator-holds-K-reset-poisons-zero-writes");
        // T-oc2-02f control: a search_path set by SET is lost on reset.
        auto sc = Raw();
        sc->Run("SET search_path = " + f.schema);
        g_ourPids.insert(sc->BackendPid());
        Terminate(sc->BackendPid());
        sc->Reset();
        g_ourPids.insert(sc->BackendPid());
        Check(sc->Healthy() && Q1(*sc, "SHOW search_path") != f.schema, "T-oc2-02f/control-SET-path-lost-after-reset");
    }
    // T-pg-isolation-pinned
    {
        FenceFixture f = MakeFenceSchema("iso");
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        std::string iso = "<none>", ctl = "<none>";
        if (o.conn) {
            o.conn->Run("SET default_transaction_isolation = 'repeatable read'");
            pg::Tx t(*o.conn);
            if (t.begun()) iso = Q1(*o.conn, "SHOW transaction_isolation");
        }
        auto raw = Raw(f.schema);
        raw->Run("SET default_transaction_isolation = 'repeatable read'");
        { pg::Tx t(*raw); if (t.begun()) ctl = Q1(*raw, "SHOW transaction_isolation"); }
        Check(iso == "read committed", "T-pg-isolation-pinned/rc-body-pinned", iso);
        Check(ctl == "repeatable read", "T-pg-isolation-pinned/control-plain-begin-follows-default", ctl);
    }
}

// Snapshot schedule: M holds exclusive S, A blocks, M bumps 14 -> 15 and commits, then releases S.
static void Bump(pg::Conn& m, const std::string& s, int pidA, bool bump, bool& waited)
{
    waited = WaitWaiting(pidA);
    if (bump) {
        m.Run("BEGIN");
        m.Run("UPDATE " + s + ".mmo_schema_version SET version = 15");
        m.Run("COMMIT");
    }
    m.Exec("SELECT pg_advisory_unlock($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)});
}

static void TestSnapshots()
{
    // T-snapshot-anchor-neg: RR + in-transaction lock reads the STALE version (documents the defect).
    {
        const std::string s = NewSchema("anchor");
        BuildAt(s, 14);
        auto a = Raw(s);
        auto m = Raw(s);
        m->Exec("SELECT pg_advisory_lock($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)});
        std::string seen;
        std::thread ta([&] {
            a->Run("BEGIN ISOLATION LEVEL REPEATABLE READ");
            a->Exec("SELECT pg_advisory_xact_lock_shared($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)});
            seen = Q1(*a, "SELECT version FROM " + s + ".mmo_schema_version");
            a->Run("COMMIT");
        });
        bool waited = false;
        Bump(*m, s, a->BackendPid(), true, waited);
        ta.join();
        Check(waited && seen == "14" && Version(s) == 15, "T-snapshot-anchor-neg/rr-in-tx-lock-reads-stale-14", seen);
    }
    // T-snapshot-fresh-rr / T-snapshot-fresh-rc (+ control without bump).
    for (int mode = 0; mode < 3; ++mode) {
        const bool rr = mode == 0, bump = mode != 2;
        FenceFixture f = MakeFenceSchema(rr ? "frr" : (bump ? "frc" : "frcctl"));
        Opened o = Open(f.schema, DbIdentity::Exact(f.id));
        if (!o.conn) { Check(false, "T-snapshot-fresh/setup", o.detail); continue; }
        auto m = Raw(f.schema);
        m->Exec("SELECT pg_advisory_lock($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)});
        bool begun = false, lost = false;
        pg::Conn* c = o.conn.get();
        std::thread ta([&] {
            pg::Tx t(*c, rr ? pg::Iso::RepeatableReadReadOnly : pg::Iso::Default);
            begun = t.begun();
            lost = c->OwnershipLost();
            if (begun) t.Commit();
        });
        bool waited = false;
        Bump(*m, f.schema, c->BackendPid(), bump, waited);
        ta.join();
        if (rr) Check(waited && !begun && lost, "T-snapshot-fresh-rr/reads-15-guard-refuses-OwnershipLost");
        else if (bump) Check(waited && !begun && lost, "T-snapshot-fresh-rc/reads-15-guard-refuses-OwnershipLost");
        else Check(waited && begun && !lost, "T-snapshot-fresh-rc/control-no-bump-commits");
        if (rr) {
            const auto h = OurAdvisoryHolders(pg::kSchemaSerializerKey);
            Check(h.empty(), "T-snapshot-fresh-rr/session-S-released-after-end");
        }
    }
}

// Version-aware inventory against the real migrations (each step's actual tables).
static void TestInventoryPg()
{
    const std::string s = NewSchema("inv");
    bool all = true;
    std::string diff;
    for (int v = 0; v <= 15; ++v) {
        if (!BuildAt(s, v)) { all = false; break; }
        auto r = g_admin->Exec("SELECT relname FROM pg_class WHERE relnamespace = $1::text::regnamespace AND relkind = 'r' ORDER BY relname",
                               {pg::Param::T(s)});
        std::set<std::string> actual, expected;
        for (int i = 0; r.Ok() && i < r.Rows(); ++i) actual.insert(r.Text(i, 0));
        for (const auto& n : PgExpectedRelations(v)) expected.insert(n);
        if (actual != expected) { all = false; diff += " v" + std::to_string(v); }
    }
    Check(all, "T-inv-version-aware/inventory-equals-actual-tables-v0..v15", diff);
    // v13 DB: its own inventory resolves; the v14 inventory would NOT (discriminating control).
    const std::string s13 = NewSchema("inv13");
    BuildAt(s13, 13);
    auto c = Raw(s13);
    c->Run("BEGIN READ ONLY");
    PgProbe p;
    ProbeStateInTx(*c, s13, p);
    int missing14 = 0;
    for (const auto& n : PgExpectedRelations(14))
        if (Q1(*c, "SELECT to_regclass($1) IS NOT NULL", {pg::Param::T(s13 + "." + n)}) != "t") ++missing14;
    c->Run("ROLLBACK");
    Check(p.version == 13 && p.missing.empty(), "T-inv-version-aware/v13-does-not-require-later-tables");
    Check(missing14 == 7, "T-inv-version-aware/control-v14-inventory-would-refuse-v13", std::to_string(missing14));
}

// Child of T-oc2-02g. rc 0 = raw conn shows the env search_path AND the capped conn shows the target schema;
// 1 = env PGOPTIONS not visible on a raw conn (control failed); 2 = capped conn not bound to the target; 3 = setup.
static int PgOptionsChild(const std::string& schema)
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base) return 3;
    g_base = base; g_host = Kv(g_base, "host"); g_port = Kv(g_base, "port"); g_db = Kv(g_base, "dbname"); g_user = Kv(g_base, "user");
    std::string e;
    auto raw = pg::Conn::Open(g_base, e);
    if (!raw) return 3;
    const std::string rawPath = Q1(*raw, "SHOW search_path");
    Opened o = Open(schema, DbIdentity::Legacy());
    const std::string capPath = o.conn ? Q1(*o.conn, "SHOW search_path") : "<none>";
    std::printf("  child: raw search_path=%s capped=%s %s\n", rawPath.c_str(), capPath.c_str(), o.detail.c_str());
    if (rawPath != "evil_c2") return 1;
    return capPath == schema ? 0 : 2;
}

static void PgTests()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) { NotTested("pg_*", "MMO_PG_CONNINFO not set"); return; }
    g_base = base;
    g_host = Kv(g_base, "host");
    g_port = Kv(g_base, "port");
    g_db = Kv(g_base, "dbname");
    g_user = Kv(g_base, "user");
    std::string e;
    g_appTag = "mmo_pgcap_" + std::to_string(MMO_GETPID()) + "_" +
               std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    SetTaggedOverride(nullptr);
    g_admin = pg::Conn::Open(Tagged(g_base), e);
    if (!g_admin) { Check(false, "pg_connect", "cannot connect"); return; }
    g_ourPids.insert(g_admin->BackendPid());
    TestInventoryPg();
    TestOc201();
    TestTxBoundaries();
    TestBinding();
    TestFences();
    TestSnapshots();
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    const std::string left = Q1(*g_admin, "SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'mmo_test_c2_" +
                                              std::to_string(MMO_GETPID()) + "_%'");
    Check(dropped == int(g_schemas.size()) && left == "0", "pg_cleanup/own-schemas-dropped", left);
}

int main(int argc, char** argv)
{
    g_self = argv[0];
    if (argc == 3 && std::strcmp(argv[1], "--pgoptions-child") == 0) return PgOptionsChild(argv[2]);
    UnitTests();
    SourceTests();
    PgTests();
    std::printf("pg_capped_open_tests: %d passed, %d failed, %d not tested\n", g_pass, g_fail, g_nt);
    return g_fail == 0 ? 0 : 1;
}
