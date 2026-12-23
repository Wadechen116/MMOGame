// v15 phase 3 C3c tests (plan .claude/proposals/v15-phase3-c3-plan.md §3 + R1 review conditions): error surfacing.
//   - BeginV15 (3 sites: Run, SweepExpiredBindings, RunGrant): a refused begin maps to StoreStatus::OwnershipLost.
//   - Registry trusted ops (SetPolicy / IssueAdmission / PublishReadyProof): a refused begin maps to WErr::OwnershipLost;
//     the wire answer (Register) stays RetryLater (no protocol change); RegistryEngine::OwnershipLost() is true.
//   - Social: the wire status stays RetryLater; SocialEngine::OwnershipLost() is true.
//   - The process OwnershipLatch is tripped after a loss and NOT in the controls.
// SQLite always; PostgreSQL when built with libpq (MMO_C3C_PG) and MMO_PG_CONNINFO is set (conninfo WITHOUT
// password). PG cases use their own mmo_test_c3c_* schemas and drop them.
// Usage: c3c_error_surface_tests <work dir>. Prints "PASS: <id>" / "FAIL: <id>" / "NOT TESTED: <id> (<reason>)".
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "IWorldStore.h"
#include "OwnershipLatch.h"
#include "PartyAuthorityStore.h"
#include "Persistence.h"
#include "RegistryStore.h"
#include "SqliteSocialStore.h"
#include "sqlite3.h"
#ifdef MMO_C3C_PG
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgPartyAuthorityStore.h"
#include "PgRegistryStore.h"
#include "PgSocialStore.h"
#include "PgWorldStore.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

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
namespace latch = mmo::persist::ownership;
using store::StoreStatus;
using store::WErr;
using services::AuthenticatedPeer;
using services::ControlRole;
using services::RegisterNode;
using services::WireStatus;
using PeerId = mmo::core::partyauth::v15::PeerIdentity;
using Claim = mmo::core::partyauth::v15::PresenceClaim;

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
static const char* S(StoreStatus s)
{
    switch (s) {
    case StoreStatus::Ok: return "Ok";
    case StoreStatus::Io: return "Io";
    case StoreStatus::OwnershipLost: return "OwnershipLost";
    }
    return "?";
}
static std::string W(WErr e) { return std::to_string(int(e)); }
static std::string Reason() { const char* r = latch::Reason(); return r ? r : "<none>"; }

static store::social::SocialConfig SocialCfg()
{
    store::social::SocialConfig c;
    c.self = store::NodeIdentity{21, 1};
    c.world = 7;
    return c;
}
static RegisterNode Reg()
{
    RegisterNode m;
    m.role = ControlRole::Map;
    m.endpoint.family = 4;
    m.endpoint.port = 7001;
    m.endpoint.address = {10, 0, 0, 1};
    m.capacity = 100;
    return m;
}
static store::Fence ProofFence() { return store::Fence{{1, 1, 1}, {31, 1}, 1}; }

// One backend's stores (any engine): the three BeginV15 sites, the three registry trusted ops, the wire Register
// answer, the social wire status. lost = the identity was flipped behind the handles.
struct Surfaces {
    store::detail::PartyAuthorityStoreBase* party = nullptr;
    store::registry::RegistryEngine* reg = nullptr;
    store::social::SocialEngine* soc = nullptr;
};
static void Exercise(const std::string& tag, Surfaces s, bool lost)
{
    const StoreStatus want = lost ? StoreStatus::OwnershipLost : StoreStatus::Ok;
    const std::string mode = lost ? "/flipped" : "/control";
    // BeginV15 site 1: V15::Run (FinalizeLoginPresence)
    {
        Claim c;
        c.map = PeerId{1, 1};
        c.who = 1;
        c.leaseEpoch = 1;
        c.sessionGeneration = 1;
        auto r = s.party->FinalizeLoginPresence(c);
        Check(r.status == want, tag + "/T-c3-v15-lost/run" + mode, S(r.status));
    }
    // BeginV15 site 2: SweepExpiredBindings
    {
        auto r = s.party->SweepExpiredBindings(PeerId{1, 1}, 10);
        Check(r.status == want, tag + "/T-c3-v15-lost/sweep" + mode, S(r.status));
    }
    // BeginV15 site 3: RunGrant (AuthorizeGrant)
    {
        auto r = s.party->AuthorizeGrant(PeerId{2, 1}, 1, 2);
        Check(r.status == want, tag + "/T-c3-v15-lost/grant" + mode, S(r.status));
    }
    // Registry trusted ops (RegistryCore.cpp SetPolicy / IssueAdmission / PublishReadyProof begin sites).
    {
        const WErr a = s.reg->SetPolicy(41, ControlRole::Map, true);
        Check(lost ? a == WErr::OwnershipLost : a == WErr::Ok, tag + "/T-c3-reg-lost/SetPolicy" + mode, W(a));
        // Domain control: an unknown node is NotFound (never OwnershipLost) while ownership holds.
        const WErr b = s.reg->IssueAdmission(lost ? 41 : 999, 1, 1, ControlRole::Map, 0, 10000);
        Check(lost ? b == WErr::OwnershipLost : b == WErr::NotFound, tag + "/T-c3-reg-lost/IssueAdmission" + mode +
              (lost ? "" : "-domain-NotFound-stays-NotFound"), W(b));
        const WErr c = s.reg->PublishReadyProof(ProofFence(), 1, 0, 1000);
        Check(lost ? c == WErr::OwnershipLost : (c != WErr::OwnershipLost && c != WErr::Io),
              tag + "/T-c3-reg-lost/PublishReadyProof" + mode, W(c));
    }
    // Wire mapping unchanged: Register answers RetryLater under loss (control: Unauthorized, no admission).
    {
        auto r = s.reg->Register(AuthenticatedPeer{51, 1, ControlRole::Map}, services::RegistryRequestId{1, 1}, Reg());
        Check(lost ? r.status == WireStatus::RetryLater : r.status == WireStatus::Unauthorized,
              tag + "/T-c3-reg-wire-RetryLater" + mode, std::to_string(int(r.status)));
        Check(s.reg->OwnershipLost() == lost, tag + "/T-c3-reg-flag" + mode);
    }
    // Social: wire status stays RetryLater; the sticky flag tells the service layer.
    {
        auto r = s.soc->CancelExpired(10);
        Check(lost ? r.status == services::SocialStatus::RetryLater : r.status != services::SocialStatus::RetryLater,
              tag + "/T-c3-soc-wire-RetryLater" + mode, std::to_string(int(r.status)));
        Check(s.soc->OwnershipLost() == lost, tag + "/T-c3-soc-lost" + mode);
    }
}

// ================================================================ SQLite

static std::string g_dir;
static int g_seq = 0;
static const std::string kId = "c3c_db_instance_0001";
static const std::string kId2 = "c3c_db_instance_0002";

struct Raw {
    sqlite3* h = nullptr;
    explicit Raw(const std::string& p) { sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE, nullptr); sqlite3_busy_timeout(h, 5000); }
    ~Raw() { sqlite3_close_v2(h); }
    std::string Exec(const std::string& sql)
    {
        char* err = nullptr;
        int rc = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err);
        std::string m = rc == SQLITE_OK ? "" : (err ? err : "error");
        sqlite3_free(err);
        return m;
    }
};

static std::string MakeV15(const std::string& tag)
{
    const std::string p = g_dir + "/" + tag + "_" + std::to_string(++g_seq) + ".db";
    deploy::LockStatus st;
    std::string e;
    auto x = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Exclusive, st, e);
    std::unique_ptr<Database> db;
    const auto s = x ? offline::InitFresh(p, *x, 15, DbIdentity::Exact(kId), "c3c_error_surface_tests", db)
                     : offline::OfflineStatus::Io;
    if (s != offline::OfflineStatus::Ok) std::printf("  InitFresh %s failed: %s %s\n", tag.c_str(), offline::ToString(s), e.c_str());
    return p;
}
struct SqlOpen {
    std::unique_ptr<deploy::FileDeployLock> lock;
    std::unique_ptr<Database> db;
    std::string detail;
};
static SqlOpen OpenV15(const std::string& p)
{
    SqlOpen o;
    OpenRefusal why = OpenRefusal::Io;
    o.db = OpenCappedAcquire(p, CapPolicy{DbMode::V15, DbIdentity::Exact(kId), false}, o.lock, why, o.detail);
    if (!o.db) o.detail = std::string(ToString(why)) + " " + o.detail;
    return o;
}

static void SqliteCase(bool flip)
{
    const std::string tag = "sqlite";
    const std::string p = MakeV15(flip ? "flip" : "ctl");
    SqlOpen a = OpenV15(p);   // registry + party
    SqlOpen b = OpenV15(p);   // social (adopted)
    if (!a.db || !b.db) { Check(false, tag + "/setup", a.detail + " / " + b.detail); return; }
    store::RegistryStore reg(*a.db, mmo::persist::kRawHandleForTest);
    store::PartyAuthorityStore party(*a.db, mmo::persist::kRawHandleForTest);
    std::string e;
    auto soc = store::SqliteSocialStore::FromCapped(std::move(b.db), SocialCfg(), e);
    if (!soc) { Check(false, tag + "/setup-social", e); return; }
    // Seed the registry node the trusted ops use (only meaningful in the control; harmless otherwise).
    reg.SetPolicy(41, ControlRole::Map, true);
    latch::ResetForTests();
    if (flip) {
        Raw r(p);
        const std::string sw = r.Exec("DROP TRIGGER mmo_db_identity_no_delete; DELETE FROM mmo_db_identity; "
                                      "INSERT INTO mmo_db_identity VALUES(1, '" + kId2 + "', 'attacker');");
        Check(sw.empty() && !latch::Tripped(), tag + "/flip-sql-latch-clear-before", sw);
    }
    Exercise(tag, Surfaces{&party, &reg, soc.get()}, flip);
    if (flip)
        Check(latch::Tripped() && Reason() == "sqlite.CapGuardCheck", tag + "/T-c3c-latch/tripped-after-loss", Reason());
    else
        Check(!latch::Tripped() && !a.db->OwnershipLost(), tag + "/T-c3c-latch/control-not-tripped", Reason());
    latch::ResetForTests();
}

// ================================================================ PostgreSQL

#ifdef MMO_C3C_PG
static std::string g_base, g_host, g_port, g_db, g_user;
static std::unique_ptr<pg::Conn> g_admin;
static std::vector<std::string> g_schemas;

static std::string Kv(const std::string& ci, const std::string& key)
{
    std::istringstream in(ci);
    std::string tok;
    while (in >> tok)
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
    return "";
}
static std::string Q1(pg::Conn& c, const std::string& sql)
{
    auto r = c.Exec(sql);
    if (!r.Ok() || r.Rows() < 1) return "<err>";
    return r.IsNull(0, 0) ? "<null>" : r.Text(0, 0);
}
struct PgOpen {
    std::unique_ptr<DeploymentSession> session;
    std::unique_ptr<pg::Conn> conn;
    std::string detail;
};
static PgOpen OpenPg(const std::string& schema, const std::string& id)
{
    PgOpen o;
    PgTarget t;
    std::string e;
    std::string spec = "host=" + g_host + " port=" + g_port + " dbname=" + g_db + " schema=" + schema + " identity=" + id;
    if (!g_user.empty()) spec += " user=" + g_user;
    if (!ParsePgTarget(spec, t, e)) { o.detail = "target: " + e; return o; }
    deploy::LockStatus st;
    o.session = DeploymentSession::Acquire(t, deploy::LockMode::Shared, st, e);
    if (!o.session) { o.detail = std::string("session: ") + deploy::ToString(st) + " " + e; return o; }
    CapPolicy pol;
    pol.mode = DbMode::V15;
    pol.expected = DbIdentity::Exact(id);
    OpenRefusal why = OpenRefusal::Io;
    o.conn = OpenCappedPg(*o.session, t, pol, why, o.detail);
    if (!o.conn) o.detail = std::string(ToString(why)) + " " + o.detail;
    return o;
}

static void PgCase(bool flip)
{
    const std::string tag = "pg";
    static int seq = 0;
    const std::string sfx = std::to_string(MMO_GETPID()) + "_" + std::to_string(++seq) + (flip ? "_flip" : "_ctl");
    const std::string schema = "mmo_test_c3c_" + sfx;
    const std::string id = "c3c_" + sfx;
    g_schemas.push_back(schema);
    std::string e;
    bool ok = g_admin->Run("CREATE SCHEMA " + schema);
    {
        auto c = pg::Conn::Open(g_base + " options='-csearch_path=" + schema + "'", e);
        ok = ok && c && store::ApplyPgSchemaUpTo(*c, 15, e);
    }
    ok = ok && g_admin->Run("CREATE TABLE " + schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), "
                            "db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)") &&
         g_admin->Run("INSERT INTO " + schema + ".mmo_db_identity VALUES (1, '" + id + "', 'c3c_error_surface_tests')");
    if (!ok) { Check(false, tag + "/setup-schema", e); return; }
    PgOpen a = OpenPg(schema, id), b = OpenPg(schema, id), c = OpenPg(schema, id);
    if (!a.conn || !b.conn || !c.conn) { Check(false, tag + "/setup-open", a.detail + " / " + b.detail + " / " + c.detail); return; }
    const pg::CapExpect ex = ExpectFenceOf(a.session->Target());
    auto reg = store::PgRegistryStore::AdoptCapped(std::move(a.conn), {}, &ex);
    auto soc = store::PgSocialStore::AdoptCapped(std::move(b.conn), SocialCfg(), &ex);
    auto party = store::PgPartyAuthorityStore::AdoptCapped(std::move(c.conn), {}, &ex);
    if (!reg || !soc || !party) { Check(false, tag + "/setup-adopt"); return; }
    reg->SetPolicy(41, ControlRole::Map, true);
    latch::ResetForTests();
    if (flip) {
        const bool sw = g_admin->Run("UPDATE " + schema + ".mmo_db_identity SET db_instance_id = 'c3c_attacker_" + sfx + "'");
        Check(sw && !latch::Tripped(), tag + "/flip-sql-latch-clear-before");
    }
    Exercise(tag, Surfaces{party.get(), reg.get(), soc.get()}, flip);
    if (flip)
        Check(latch::Tripped() && Reason() == "pg.Conn.MarkOwnershipLost", tag + "/T-c3c-latch/tripped-after-loss", Reason());
    else
        Check(!latch::Tripped(), tag + "/T-c3c-latch/control-not-tripped", Reason());
    latch::ResetForTests();
}

static void PgTests()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) { NotTested("pg/*", "MMO_PG_CONNINFO not set"); return; }
    g_base = base;
    g_host = Kv(g_base, "host");
    g_port = Kv(g_base, "port");
    g_db = Kv(g_base, "dbname");
    g_user = Kv(g_base, "user");
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { Check(false, "pg/connect", "cannot connect"); return; }
    PgCase(false);
    PgCase(true);
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    const std::string left = Q1(*g_admin, "SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'mmo_test_c3c_" +
                                              std::to_string(MMO_GETPID()) + "_%'");
    Check(dropped == int(g_schemas.size()) && left == "0", "pg/cleanup-own-schemas-dropped", left);
    g_admin.reset();
}
#else
static void PgTests() { NotTested("pg/*", "built without libpq"); }
#endif

// ================================================================ unit

static void LatchUnit()
{
    latch::ResetForTests();
    Check(!latch::Tripped() && latch::Reason() == nullptr, "latch/initially-clear");
    latch::Trip("first");
    latch::Trip("second");
    Check(latch::Tripped() && Reason() == "first", "latch/first-site-wins-sticky", Reason());
    latch::ResetForTests();
    Check(!latch::Tripped(), "latch/reset-for-tests");
}

int main(int argc, char** argv)
{
    if (argc < 2) { std::printf("usage: c3c_error_surface_tests <work dir>\n"); return 2; }
    g_dir = std::string(argv[1]) + "/c3c_error_surface_" + std::to_string(MMO_GETPID());
    std::error_code ec;
    fs::remove_all(fs::u8path(g_dir), ec);
    fs::create_directories(fs::u8path(g_dir), ec);
    LatchUnit();
    SqliteCase(false);
    SqliteCase(true);
    PgTests();
    std::printf("c3c_error_surface_tests: %d passed, %d failed, %d not tested\n", g_pass, g_fail, g_nt);
    if (g_fail == 0) fs::remove_all(fs::u8path(g_dir), ec);
    return g_fail == 0 ? 0 : 1;
}
