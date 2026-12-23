// v15 phase 3 C3b: PostgreSQL autocommit sites P1..P14 (plan .claude/proposals/v15-phase3-c3-plan.md §1.2 + binding
// R1 review conditions) now run inside the FULL pg::Tx boundary (RC protocol, or RR read-only where the existing code
// already used RR). For every P site, on a CAPPED connection:
//   - control: the call succeeds with no flip;
//   - flip: the identity row (or the schema version) is changed by an owner session -> the call returns
//     OwnershipLost (WErr::OwnershipLost for the world store), the sticky Conn::OwnershipLost() is set, and the
//     whole schema content digest is unchanged (zero rows changed).
// Plus a latency report (not a gate): LookupCharacterIdByName through the guarded Tx vs the same statement in
// autocommit on the same capped connection, >= 1000 iterations each.
// PG cases need MMO_PG_CONNINFO (conninfo WITHOUT password; libpq reads PGPASSWORD). Every case uses its own
// mmo_test_c3b_* schema and drops it; nothing is terminated.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "Crypto.h"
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
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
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
using mmo::store::ApplyPgSchemaUpTo;

static int g_fail = 0, g_pass = 0, g_nt = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}
static void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

static std::string g_base, g_host, g_port, g_db, g_user;
static std::unique_ptr<pg::Conn> g_admin;
static std::vector<std::string> g_schemas;
static int g_seq = 0;

static std::string Kv(const std::string& ci, const std::string& key)
{
    std::istringstream in(ci);
    std::string tok;
    while (in >> tok)
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
    return "";
}
static std::string Q1(pg::Conn& c, const std::string& sql, const std::vector<pg::Param>& p = {})
{
    auto r = c.Exec(sql, p);
    if (!r.Ok() || r.Rows() < 1) return "<err>";
    return r.IsNull(0, 0) ? "<null>" : r.Text(0, 0);
}
// Content digest of every table in the schema (row-level, order independent).
static std::string Digest(const std::string& schema)
{
    std::string out;
    auto tabs = g_admin->Exec("SELECT relname FROM pg_class WHERE relnamespace = $1::text::regnamespace AND relkind = 'r' ORDER BY relname",
                              {pg::Param::T(schema)});
    for (int i = 0; tabs.Ok() && i < tabs.Rows(); ++i) {
        const std::string tb = tabs.Text(i, 0);
        out += tb + "=" + Q1(*g_admin, "SELECT count(*) || ':' || encode(sha256(convert_to(coalesce(string_agg(t::text, '|' ORDER BY t::text), ''), 'UTF8')), 'hex') FROM " +
                                           schema + "." + tb + " t") + ";";
    }
    return out;
}

struct Fx {
    std::string schema, id;
    std::unique_ptr<DeploymentSession> session;
    pg::Conn* gc = nullptr;
    pg::Conn* wc = nullptr;
    std::unique_ptr<store::PgGameStore> game;
    std::unique_ptr<store::PgWorldStore> world;
    AccountId account = 0;
    CharacterId character = 0;
    GuildId guild = 0;
};

static std::unique_ptr<pg::Conn> OpenOne(Fx& f, const PgTarget& t, CapPolicy p)
{
    OpenRefusal why = OpenRefusal::Io;
    std::string d;
    auto c = OpenCappedPg(*f.session, t, p, why, d);
    if (!c) std::printf("  OpenCappedPg failed: %s\n", d.c_str());
    return c;
}

// v14 schema + identity row; one capped game store (kdf `iters`) and one capped world store on the same session.
static bool MakeFx(Fx& f, const std::string& tag, uint32_t iters = 1000)
{
    f.schema = "mmo_test_c3b_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(++g_seq) + "_" + tag;
    if (f.schema.size() > 63) f.schema.resize(63);
    f.id = "c3b_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq);
    g_schemas.push_back(f.schema);
    if (!g_admin->Run("CREATE SCHEMA " + f.schema)) return false;
    {
        std::string e;
        auto raw = pg::Conn::Open(g_base + " options='-csearch_path=" + f.schema + "'", e);
        if (!raw || !ApplyPgSchemaUpTo(*raw, 14, e)) { std::printf("  build failed: %s\n", e.c_str()); return false; }
    }
    if (!g_admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), "
                      "db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)") ||
        !g_admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES (1, $1, 'c3b_pg_autocommit_tests')", {pg::Param::T(f.id)}).Ok())
        return false;
    PgTarget t;
    std::string e;
    std::string spec = "host=" + g_host + " port=" + g_port + " dbname=" + g_db + " schema=" + f.schema + " identity=" + f.id;
    if (!g_user.empty()) spec += " user=" + g_user;
    if (!ParsePgTarget(spec, t, e)) { std::printf("  target: %s\n", e.c_str()); return false; }
    deploy::LockStatus st;
    f.session = DeploymentSession::Acquire(t, deploy::LockMode::Shared, st, e);
    if (!f.session) { std::printf("  session: %s\n", e.c_str()); return false; }
    CapPolicy p;
    p.mode = DbMode::V1;
    p.expected = DbIdentity::Exact(f.id);
    auto gconn = OpenOne(f, t, p);
    auto wconn = OpenOne(f, t, p);
    if (!gconn || !wconn) return false;
    f.gc = gconn.get();
    f.wc = wconn.get();
    const pg::CapExpect ex = ExpectFenceOf(t);
    f.game = store::PgGameStore::AdoptCapped(std::move(gconn), iters, 14, &ex);
    f.world = store::PgWorldStore::AdoptCapped(std::move(wconn), &ex);
    return f.game && f.world;
}
// Seed rows through the admin connection (not through any P site).
static bool Seed(Fx& f)
{
    const std::string s = f.schema;
    f.account = std::atoll(Q1(*g_admin, "INSERT INTO " + s + ".accounts(username, password_hash) VALUES('seeduser','x') RETURNING id").c_str());
    f.character = std::atoll(Q1(*g_admin, "INSERT INTO " + s + ".characters(account_id, name, class_id) VALUES($1,'seedchar',1) RETURNING id",
                                {pg::Param::I(f.account)}).c_str());
    f.guild = std::atoll(Q1(*g_admin, "INSERT INTO " + s + ".guilds(name, leader_id) VALUES('seedguild',$1) RETURNING id",
                            {pg::Param::I(f.character)}).c_str());
    return f.account > 0 && f.character > 0 && f.guild > 0 &&
           g_admin->Exec("INSERT INTO " + s + ".guild_members VALUES($1,$2,2)", {pg::Param::I(f.guild), pg::Param::I(f.character)}).Ok();
}
static bool FlipIdentity(Fx& f)
{
    return g_admin->Exec("UPDATE " + f.schema + ".mmo_db_identity SET db_instance_id = 'flipped_by_owner'").Affected() == 1;
}
static bool FlipVersion(Fx& f)
{
    return g_admin->Exec("UPDATE " + f.schema + ".mmo_schema_version SET version = 15").Affected() == 1;
}

template <class R> static Error PE(const R& r) { return r.error(); }
template <class T> static bool WLost(const store::WResult<T>& r)
{
    return std::holds_alternative<store::WErr>(r) && std::get<store::WErr>(r) == store::WErr::OwnershipLost;
}
static const store::RegionKey kRegion{7, 8, 9};

struct Site {
    const char* name;
    bool world;  // result type: WErr (world) or persist::Error (game)
    std::function<bool(Fx&)> control;  // succeeds with no flip
    std::function<bool(Fx&)> lost;     // true iff the call returned OwnershipLost
};

static std::vector<Site> Sites()
{
    std::vector<Site> s;
    s.push_back({"P1-CreateAccount", false,
                 [](Fx& f) { return f.game->CreateAccount("newacct", "secret1").ok(); },
                 [](Fx& f) { return PE(f.game->CreateAccount("newacct", "secret1")) == Error::OwnershipLost; }});
    s.push_back({"P2-VerifyLogin", false,
                 [](Fx& f) { return PE(f.game->VerifyLogin("nosuchuser", "whatever")) == Error::InvalidCredentials; },
                 [](Fx& f) { return PE(f.game->VerifyLogin("nosuchuser", "whatever")) == Error::OwnershipLost; }});
    s.push_back({"P4-CreateCharacter", false,
                 [](Fx& f) { return f.game->CreateCharacter(f.account, "newchar", 2).ok(); },
                 [](Fx& f) { return PE(f.game->CreateCharacter(f.account, "newchar", 2)) == Error::OwnershipLost; }});
    s.push_back({"P4b-CreateCharacterAs-unregistered-branch", false,
                 [](Fx& f) { return f.game->CreateCharacterAs(f.account, "newchar2", 2, {1, 1}).ok(); },
                 [](Fx& f) { return PE(f.game->CreateCharacterAs(f.account, "newchar2", 2, {1, 1})) == Error::OwnershipLost; }});
    s.push_back({"P5-ListCharacters", false,
                 [](Fx& f) { auto r = f.game->ListCharacters(f.account); return r.ok() && r.value().size() == 1; },
                 [](Fx& f) { return PE(f.game->ListCharacters(f.account)) == Error::OwnershipLost; }});
    s.push_back({"P6-AddGold", false,
                 [](Fx& f) { return f.game->AddGold(f.character, 5).ok(); },
                 [](Fx& f) { return PE(f.game->AddGold(f.character, 5)) == Error::OwnershipLost; }});
    s.push_back({"P6b-AddGold-probe-path", false,
                 [](Fx& f) { return PE(f.game->AddGold(f.character + 1000, 5)) == Error::NotFound; },
                 [](Fx& f) { return PE(f.game->AddGold(f.character + 1000, 5)) == Error::OwnershipLost; }});
    s.push_back({"P7-LookupCharacterIdByName", false,
                 [](Fx& f) { auto r = f.game->LookupCharacterIdByName("seedchar"); return r.ok() && r.value().found; },
                 [](Fx& f) { return PE(f.game->LookupCharacterIdByName("seedchar")) == Error::OwnershipLost; }});
    s.push_back({"P8-LookupCharacterNames", false,
                 [](Fx& f) { auto r = f.game->LookupCharacterNames({f.character}); return r.ok() && r.value().size() == 1; },
                 [](Fx& f) { return PE(f.game->LookupCharacterNames({f.character})) == Error::OwnershipLost; }});
    s.push_back({"P9-LookupAppliedOp", false,
                 [](Fx& f) { return f.game->LookupAppliedOp(f.character, 42).ok(); },
                 [](Fx& f) { return PE(f.game->LookupAppliedOp(f.character, 42)) == Error::OwnershipLost; }});
    s.push_back({"P10-LoadGuild-RR", false,
                 [](Fx& f) { auto r = f.game->LoadGuild(f.guild); return r.ok() && r.value().members.size() == 1; },
                 [](Fx& f) { return PE(f.game->LoadGuild(f.guild)) == Error::OwnershipLost; }});
    s.push_back({"P11-FindGuildByCharacter", false,
                 [](Fx& f) { auto r = f.game->FindGuildByCharacter(f.character); return r.ok() && r.value() == f.guild; },
                 [](Fx& f) { return PE(f.game->FindGuildByCharacter(f.character)) == Error::OwnershipLost; }});
    s.push_back({"P12-LookupTransferReceipt", false,
                 [](Fx& f) { TransferId t{}; t[0] = 1; auto r = f.game->LookupTransferReceipt(t); return r.ok() && !r.value().found; },
                 [](Fx& f) { TransferId t{}; t[0] = 1; return PE(f.game->LookupTransferReceipt(t)) == Error::OwnershipLost; }});
    s.push_back({"P13-ReadEvents", true,
                 [](Fx& f) { auto r = f.world->ReadEvents(kRegion, 0, 16); return std::holds_alternative<std::vector<store::Event>>(r); },
                 [](Fx& f) { return WLost(f.world->ReadEvents(kRegion, 0, 16)); }});
    s.push_back({"P14a-ReadRegionHead-missing-region-2-statements", true,
                 [](Fx& f) { auto r = f.world->ReadRegionHead(kRegion); return std::holds_alternative<store::RegionHead>(r) && !std::get<store::RegionHead>(r).exists; },
                 [](Fx& f) { return WLost(f.world->ReadRegionHead(kRegion)); }});
    s.push_back({"P14b-ReadRegionHead-existing-region", true,
                 [](Fx& f) {
                     if (!std::holds_alternative<store::Lease>(f.world->Acquire(kRegion, {11, 12}, 60000))) return false;
                     auto r = f.world->ReadRegionHead(kRegion);
                     return std::holds_alternative<store::RegionHead>(r) && std::get<store::RegionHead>(r).exists;
                 },
                 [](Fx& f) { return WLost(f.world->ReadRegionHead(kRegion)); }});
    return s;
}

static void TestSites()
{
    for (const Site& site : Sites()) {
        for (int flip = 0; flip < 2; ++flip) {
            Fx f;
            if (!MakeFx(f, "s") || !Seed(f)) { Check(false, std::string("T-c3b/") + site.name + "/setup"); continue; }
            const std::string kind = flip == 0 ? "identity-flip" : "version-flip";
            // control: no flip -> success, connection not lost
            const bool ctl = site.control(f);
            pg::Conn* c = site.world ? f.wc : f.gc;
            Check(ctl && !c->OwnershipLost(), std::string("T-c3b/") + site.name + "/control-no-flip-succeeds");
            if (!(flip == 0 ? FlipIdentity(f) : FlipVersion(f))) { Check(false, std::string("T-c3b/") + site.name + "/flip"); continue; }
            const std::string d0 = Digest(f.schema);
            const bool lost = site.lost(f);
            const std::string d1 = Digest(f.schema);
            Check(lost && c->OwnershipLost() && d0 == d1, std::string("T-c3b/") + site.name + "/" + kind + "-OwnershipLost-zero-rows",
                  std::string("lost=") + (lost ? "1" : "0") + " sticky=" + (c->OwnershipLost() ? "1" : "0") + " digestSame=" + (d0 == d1 ? "1" : "0"));
        }
    }
}

// P3: the rehash UPDATE runs in its own guarded Tx after the (slow) KDF. Flip the identity while the store computes
// the upgraded hash: the login must return OwnershipLost and the stored hash must stay unchanged.
static void TestRehash()
{
    for (int flip = 0; flip < 2; ++flip) {
        Fx f;
        if (!MakeFx(f, "rh", 1000)) { Check(false, "T-c3b/P3-rehash/setup"); return; }
        if (!f.game->CreateAccount("rehashuser", "secret1").ok()) { Check(false, "T-c3b/P3-rehash/create"); return; }
        const std::string h0 = Q1(*g_admin, "SELECT password_hash FROM " + f.schema + ".accounts WHERE username='rehashuser'");
        // A second capped game store with the maximum KDF cost: NeedsRehash is true and HashPassword is slow.
        PgTarget t = f.session->Target();
        CapPolicy p;
        p.mode = DbMode::V1;
        p.expected = DbIdentity::Exact(f.id);
        auto conn = OpenOne(f, t, p);
        if (!conn) { Check(false, "T-c3b/P3-rehash/open2"); return; }
        pg::Conn* c2 = conn.get();
        const pg::CapExpect ex2 = ExpectFenceOf(t);
        auto slow = store::PgGameStore::AdoptCapped(std::move(conn), persist::crypto::kMaxIterations, 14, &ex2);
        const auto t0 = std::chrono::steady_clock::now();
        std::atomic<bool> flipped{false};
        std::thread th;
        if (flip) th = std::thread([&] { Sleep(150); flipped = FlipIdentity(f); });
        auto r = slow->VerifyLogin("rehashuser", "secret1");
        if (th.joinable()) th.join();
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const std::string h1 = Q1(*g_admin, "SELECT password_hash FROM " + f.schema + ".accounts WHERE username='rehashuser'");
        if (!flip) {
            Check(r.ok() && h1 != h0 && !c2->OwnershipLost(), "T-c3b/P3-rehash/control-no-flip-login-ok-hash-upgraded");
            std::printf("  P3 login with rehash took %.0f ms (flip at 150 ms must fall inside the KDF)\n", ms);
        } else {
            Check(flipped && r.error() == Error::OwnershipLost && h1 == h0 && c2->OwnershipLost(),
                  "T-c3b/P3-rehash/identity-flip-during-KDF-OwnershipLost-hash-unchanged",
                  std::string("err=") + std::to_string(int(r.error())) + " ms=" + std::to_string(ms));
        }
    }
}

static void Pct(std::vector<double>& v, double& p50, double& p99)
{
    std::sort(v.begin(), v.end());
    p50 = v[v.size() / 2];
    p99 = v[std::min(v.size() - 1, size_t(double(v.size()) * 0.99))];
}
// Report only (no gate): one hot read, before (autocommit statement, the pre-C3b code path) vs after (guarded RC Tx).
static void TestLatency()
{
    Fx f;
    if (!MakeFx(f, "lat") || !Seed(f)) { Check(false, "T-c3b/latency/setup"); return; }
    constexpr int kN = 2000;
    std::vector<double> before, after;
    auto now = [] { return std::chrono::steady_clock::now(); };
    for (int i = 0; i < 200; ++i) {  // warm-up
        f.gc->Exec("SELECT id FROM characters WHERE lower(name) = lower($1)", {pg::Param::T("seedchar")});
        (void)f.game->LookupCharacterIdByName("seedchar");
    }
    bool ok = true;
    for (int i = 0; i < kN; ++i) {  // interleaved, so drift hits both equally
        auto a = now();
        auto r = f.gc->Exec("SELECT id FROM characters WHERE lower(name) = lower($1)", {pg::Param::T("seedchar")});
        auto b = now();
        auto q = f.game->LookupCharacterIdByName("seedchar");
        auto c = now();
        ok = ok && r.Ok() && r.Rows() == 1 && q.ok() && q.value().found;
        before.push_back(std::chrono::duration<double, std::micro>(b - a).count());
        after.push_back(std::chrono::duration<double, std::micro>(c - b).count());
    }
    double b50, b99, a50, a99;
    Pct(before, b50, b99);
    Pct(after, a50, a99);
    std::printf("LATENCY LookupCharacterIdByName n=%d: before(autocommit) p50=%.1f us p99=%.1f us | after(guarded RC Tx) p50=%.1f us p99=%.1f us | delta p50=%+.1f us p99=%+.1f us\n",
                kN, b50, b99, a50, a99, a50 - b50, a99 - b99);
    Check(ok, "T-c3b/latency/report-only-all-calls-ok");
}

int main()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        ++g_nt;
        std::printf("NOT TESTED: c3b_pg_* (MMO_PG_CONNINFO not set)\n");
    } else {
        g_base = base;
        g_host = Kv(g_base, "host");
        g_port = Kv(g_base, "port");
        g_db = Kv(g_base, "dbname");
        g_user = Kv(g_base, "user");
        std::string e;
        g_admin = pg::Conn::Open(g_base, e);
        if (!g_admin) {
            Check(false, "pg_connect", "cannot connect");
        } else {
            TestSites();
            TestRehash();
            TestLatency();
            int dropped = 0;
            for (const auto& s : g_schemas)
                if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
            const std::string left = Q1(*g_admin, "SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'mmo_test_c3b_" +
                                                      std::to_string(MMO_GETPID()) + "_%'");
            Check(dropped == int(g_schemas.size()) && left == "0", "pg_cleanup/own-schemas-dropped", left);
        }
    }
    std::printf("c3b_pg_autocommit_tests: %d passed, %d failed, %d not tested\n", g_pass, g_fail, g_nt);
    return g_fail == 0 ? 0 : 1;
}
