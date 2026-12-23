// R-07 L3/L4: PostgreSQL cap-fence checks of every Pg*Store::AdoptCapped* (S11, S12b, S13b, S14a, S15b) and the
// non-forgeable Conn::InstallFence (AUDIT B).
//  - unit (always): pg::FenceAdmits on well-formed / malformed / mismatching fences; compile-time proof that
//    pg::Conn::InstallFence is not accessible to ordinary code.
//  - PostgreSQL (MMO_PG_CONNINFO set): real OpenCappedPg(V15, exact id) connections adopted with the right and the
//    wrong expectation (deployKey/identity, schema, legacy flag, id); forged fences (test seam) on raw Conn::Open
//    connections refused by every adopter, including the Exp16 and Party17 ones, before any schema validation.
#ifdef _MSC_VER
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "CappedOpen.h"
#include "DeployLock.h"
#include "PgCappedOpen.h"
#include "PgConn.h"
#include "PgGameStore.h"
#include "PgPartyAuthorityStore.h"
#include "PgRegistryStore.h"
#include "PgSocialStore.h"
#include "PgWorldStore.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

// The test seam (friend of pg::Conn): the only way a test can put a fence on a connection.
namespace mmo::pg::testing {
struct FenceForge {
    static void Install(Conn& c, const CapFence& f) { c.InstallFence(f); }
};
}  // namespace mmo::pg::testing

using namespace mmo;
using namespace mmo::store;
using namespace mmo::persist;

// ---- compile-time: InstallFence is not part of the public surface (AUDIT B) ----
template <class T, class = void> struct CanInstallFence : std::false_type {};
template <class T>
struct CanInstallFence<T, std::void_t<decltype(std::declval<T&>().InstallFence(std::declval<const pg::CapFence&>()))>>
    : std::true_type {};
static_assert(!CanInstallFence<pg::Conn>::value, "pg::Conn::InstallFence must not be publicly callable");

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL %s %s\n", name.c_str(), detail.c_str()); }
}

static pg::CapFence MkFence(bool legacy, const std::string& id, const std::string& schema, int lo, int hi)
{
    pg::CapFence f;
    f.legacy = legacy;
    f.id = id;
    f.schema = schema;
    f.minVersion = lo;
    f.maxVersion = hi;
    f.deployKey = deploy::PgDeployLockKey(legacy ? std::string("legacy") : id);
    return f;
}
static pg::CapExpect Expect(bool legacy, const std::string& id, const std::string& schema)
{
    pg::CapExpect e;
    e.legacy = legacy;
    e.id = id;
    e.schema = schema;
    return e;
}

static social::SocialConfig SocialCfg()
{
    social::SocialConfig c;
    c.self = NodeIdentity{21, 1};
    c.world = 7;
    return c;
}

// ================================================================ unit
static void UnitTests()
{
    std::string why;
    const pg::CapExpect ex = Expect(false, "inst_abcdef01", "s1");
    const pg::CapFence good = MkFence(false, "inst_abcdef01", "s1", 15, 15);
    Check(pg::FenceAdmits(&good, &ex, 15, 15, why), "unit/good-exact-accepted", why);
    Check(pg::FenceAdmits(&good, nullptr, 15, 15, why), "unit/good-no-expectation-accepted", why);
    Check(pg::FenceAdmits(&good, &ex, 14, 15, why), "unit/range-inside-accepted", why);
    Check(!pg::FenceAdmits(nullptr, &ex, 1, 99, why), "unit/no-fence-refused");

    // well-formedness (forged fences without an expectation)
    pg::CapFence f = good; f.deployKey ^= 1;
    Check(!pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/wrong-deployKey-refused");
    f = good; f.deployKey = deploy::PgDeployLockKey("legacy");
    Check(!pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/legacy-key-on-identified-fence-refused");
    f = good; f.legacy = true;  // legacy with an id
    f.deployKey = deploy::PgDeployLockKey("legacy");
    Check(!pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/legacy-with-id-refused");
    f = good; f.id.clear();     // identified without an id
    f.deployKey = deploy::PgDeployLockKey("");
    Check(!pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/identified-without-id-refused");
    f = good; f.schema.clear();
    Check(!pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/empty-schema-refused");
    f = good; f.minVersion = 0; f.maxVersion = 0;
    Check(!pg::FenceAdmits(&f, nullptr, 0, 99, why), "unit/zero-version-refused");
    f = good; f.minVersion = 1; f.maxVersion = 1;
    Check(pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/version-one-accepted", why);
    f = good; f.minVersion = 16; f.maxVersion = 15;
    Check(!pg::FenceAdmits(&f, nullptr, 1, 99, why), "unit/inverted-range-refused");
    pg::CapFence zero;  // default-constructed (the old forged fence of exp16_pg_game_store_tests)
    zero.minVersion = 15; zero.maxVersion = 16;
    Check(!pg::FenceAdmits(&zero, nullptr, 1, 99, why), "unit/default-forged-fence-refused");
    const pg::CapFence leg = MkFence(true, "", "s1", 14, 14);
    Check(pg::FenceAdmits(&leg, nullptr, 14, 14, why),
          "unit/legacy-well-formed-accepted", why);

    // version window
    Check(!pg::FenceAdmits(&good, &ex, 16, 16, why), "unit/below-window-refused");
    Check(!pg::FenceAdmits(&good, &ex, 14, 14, why), "unit/above-window-refused");
    const pg::CapFence wide = MkFence(false, "inst_abcdef01", "s1", 15, 16);
    Check(!pg::FenceAdmits(&wide, &ex, 15, 15, why), "unit/wide-fence-max-refused");
    const pg::CapFence wideLo = MkFence(false, "inst_abcdef01", "s1", 14, 15);
    Check(!pg::FenceAdmits(&wideLo, &ex, 15, 15, why), "unit/wide-fence-min-refused");

    // expectation mismatches
    pg::CapExpect e2 = ex; e2.schema = "s2";
    Check(!pg::FenceAdmits(&good, &e2, 15, 15, why), "unit/wrong-schema-refused");
    e2 = ex; e2.id = "inst_other0001";
    Check(!pg::FenceAdmits(&good, &e2, 15, 15, why), "unit/wrong-id-refused");
    e2 = Expect(true, "", "s1");
    Check(!pg::FenceAdmits(&good, &e2, 15, 15, why), "unit/expected-legacy-got-identified-refused");
    const pg::CapExpect exLeg = Expect(true, "", "s1");
    Check(pg::FenceAdmits(&leg, &exLeg, 14, 14, why), "unit/legacy-expected-accepted", why);
    const pg::CapExpect exId = Expect(false, "inst_abcdef01", "s1");
    Check(!pg::FenceAdmits(&leg, &exId, 14, 14, why), "unit/expected-identified-got-legacy-refused");

    // ExpectFenceOf builds the expectation from the configured target
    PgTarget t;
    t.schemas = {"s1"};
    t.identity = DbIdentity::Exact("inst_abcdef01");
    const pg::CapExpect built = ExpectFenceOf(t);
    Check(built.legacy == false && built.id == "inst_abcdef01" && built.schema == "s1", "unit/ExpectFenceOf-identified");
    t.identity = DbIdentity::Legacy();
    const pg::CapExpect builtL = ExpectFenceOf(t);
    Check(builtL.legacy && builtL.id.empty() && builtL.schema == "s1", "unit/ExpectFenceOf-legacy");

    // L4: uncapped profile opens refuse before any connection attempt unless the test seam enables them.
    pg::testing::SetUncappedProfileOpenAllowed(false);
    const int64_t before = pg::testing::ConnectAttempts();
    const std::string nowhere = "host=127.0.0.1 port=1 dbname=none connect_timeout=1";
    std::string r1, r2, r3, r4, r5, r6;
    Check(!PgGameStore::Open(nowhere, 1000, ExperienceProfile::Exp16, r1) && r1 == pg::kUncappedProfileOpenRefused, "unit/L4-game-exp16-open-refused", r1);
    Check(!PgWorldStore::Open(nowhere, ExperienceProfile::Exp16, r2) && r2 == pg::kUncappedProfileOpenRefused, "unit/L4-world-exp16-open-refused", r2);
    Check(!PgWorldStore::OpenParty17(nowhere, r3) && r3 == pg::kUncappedProfileOpenRefused, "unit/L4-world-party17-open-refused", r3);
    Check(!PgRegistryStore::Open(nowhere, ExperienceProfile::Exp16, r4) && r4 == pg::kUncappedProfileOpenRefused, "unit/L4-registry-exp16-open-refused", r4);
    Check(!PgSocialStore::Open(nowhere, ExperienceProfile::Exp16, SocialCfg(), r5) && r5 == pg::kUncappedProfileOpenRefused, "unit/L4-social-exp16-open-refused", r5);
    Check(!PgPartyAuthorityStore::Open(nowhere, r6) && r6 == pg::kUncappedProfileOpenRefused, "unit/L4-party-authority-open-refused", r6);
    Check(pg::testing::ConnectAttempts() == before, "unit/L4-no-connection-attempted");
    // Legacy opens are unchanged: they still try to connect (and fail here for the unreachable target).
    std::string l1, l2;
    Check(!PgGameStore::Open(nowhere, 1000, ExperienceProfile::Legacy, l1) && l1 != pg::kUncappedProfileOpenRefused, "unit/L4-legacy-game-open-not-gated", l1);
    Check(!PgWorldStore::Open(nowhere, l2) && l2 != pg::kUncappedProfileOpenRefused, "unit/L4-legacy-world-open-not-gated", l2);
    Check(pg::testing::ConnectAttempts() == before + 2, "unit/L4-legacy-opens-attempted-connection");
    pg::testing::SetUncappedProfileOpenAllowed(true);
    std::string s1;
    Check(!PgWorldStore::Open(nowhere, ExperienceProfile::Exp16, s1) && s1 != pg::kUncappedProfileOpenRefused, "unit/L4-seam-enables-exp16-open", s1);
    pg::testing::SetUncappedProfileOpenAllowed(false);
}

// ================================================================ PostgreSQL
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

struct Capped {
    std::unique_ptr<DeploymentSession> session;
    std::unique_ptr<pg::Conn> conn;
    std::string detail;
};
static Capped OpenV15(const std::string& schema, const std::string& id)
{
    Capped o;
    PgTarget t;
    std::string e;
    std::string spec = "host=" + g_host + " port=" + g_port + " dbname=" + g_db + " schema=" + schema + " identity=" + id;
    if (!g_user.empty()) spec += " user=" + g_user;
    if (!ParsePgTarget(spec, t, e)) { o.detail = "target: " + e; return o; }
    deploy::LockStatus st;
    o.session = DeploymentSession::Acquire(t, deploy::LockMode::Shared, st, e);
    if (!o.session) { o.detail = std::string("session: ") + e; return o; }
    CapPolicy pol;
    pol.mode = DbMode::V15;
    pol.expected = DbIdentity::Exact(id);
    OpenRefusal why = OpenRefusal::Io;
    o.conn = OpenCappedPg(*o.session, t, pol, why, o.detail);
    if (!o.conn) o.detail = std::string(ToString(why)) + " " + o.detail;
    return o;
}


// Adopts a fresh capped connection with `ex` through every Legacy adopter; returns how many accepted.
static int AdoptAll(const std::string& schema, const std::string& id, const pg::CapExpect& ex, const std::string& tag)
{
    int ok = 0;
    std::string e;
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-game", o.detail); return -1; }
        ok += PgGameStore::AdoptCapped(std::move(o.conn), 1000, 15, &ex) != nullptr;
    }
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-game-p", o.detail); return -1; }
        ok += PgGameStore::AdoptCapped(std::move(o.conn), 1000, 15, ExperienceProfile::Legacy, e, &ex) != nullptr;
    }
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-world", o.detail); return -1; }
        ok += PgWorldStore::AdoptCapped(std::move(o.conn), &ex) != nullptr;
    }
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-world-p", o.detail); return -1; }
        ok += PgWorldStore::AdoptCapped(std::move(o.conn), ExperienceProfile::Legacy, e, &ex) != nullptr;
    }
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-registry", o.detail); return -1; }
        ok += PgRegistryStore::AdoptCapped(std::move(o.conn), registry::RegistryOptions{}, &ex) != nullptr;
    }
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-social", o.detail); return -1; }
        ok += PgSocialStore::AdoptCapped(std::move(o.conn), SocialCfg(), &ex) != nullptr;
    }
    {
        auto o = OpenV15(schema, id);
        if (!o.conn) { Check(false, tag + "/open-party", o.detail); return -1; }
        ok += PgPartyAuthorityStore::AdoptCapped(std::move(o.conn), partyauth::Config{}, &ex) != nullptr;
    }
    return ok;
}
constexpr int kLegacyAdopters = 7;

// Every adopter (Legacy, Exp16, Party17) on a raw connection carrying `f`; returns how many accepted and appends the
// refusal reasons of the profile adopters to `reasons`.
static int ForgedAll(const std::string& info, const pg::CapFence& f, const pg::CapExpect* ex, std::string& reasons)
{
    int ok = 0;
    auto raw = [&]() {
        std::string e;
        auto c = pg::Conn::Open(info, e);
        if (c) pg::testing::FenceForge::Install(*c, f);
        return c;
    };
    std::string e;
    ok += PgGameStore::AdoptCapped(raw(), 1000, f.maxVersion, ex) != nullptr;
    e.clear(); ok += PgGameStore::AdoptCapped(raw(), 1000, 16, ExperienceProfile::Exp16, e, ex) != nullptr; reasons += e + "|";
    e.clear(); ok += PgGameStore::AdoptCappedParty17(raw(), 1000, e, ex) != nullptr; reasons += e + "|";
    ok += PgWorldStore::AdoptCapped(raw(), ex) != nullptr;
    e.clear(); ok += PgWorldStore::AdoptCapped(raw(), ExperienceProfile::Exp16, e, ex) != nullptr; reasons += e + "|";
    e.clear(); ok += PgWorldStore::AdoptCappedParty17(raw(), e, ex) != nullptr; reasons += e + "|";
    e.clear(); ok += PgRegistryStore::AdoptCapped(raw(), ExperienceProfile::Exp16, e, {}, ex) != nullptr; reasons += e + "|";
    e.clear(); ok += PgRegistryStore::AdoptCappedParty17(raw(), e, {}, ex) != nullptr; reasons += e + "|";
    ok += PgRegistryStore::AdoptCapped(raw(), registry::RegistryOptions{}, ex) != nullptr;
    ok += PgSocialStore::AdoptCapped(raw(), SocialCfg(), ex) != nullptr;
    e.clear(); ok += PgSocialStore::AdoptCapped(raw(), ExperienceProfile::Exp16, SocialCfg(), e, ex) != nullptr; reasons += e + "|";
    ok += PgPartyAuthorityStore::AdoptCapped(raw(), partyauth::Config{}, ex) != nullptr;
    return ok;
}

static void PgTests()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) { std::printf("NOT TESTED pg/* (MMO_PG_CONNINFO not set)\n"); return; }
    g_base = base;
    g_host = Kv(g_base, "host");
    g_port = Kv(g_base, "port");
    g_db = Kv(g_base, "dbname");
    g_user = Kv(g_base, "user");
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { Check(false, "pg/connect", e); return; }
    const std::string sfx = std::to_string(MMO_GETPID());
    const std::string schema = "mmo_test_r07f_" + sfx, other = "mmo_test_r07f_" + sfx + "_b";
    const std::string id = "r07f_" + sfx + "_a", wrongId = "r07f_" + sfx + "_z";
    bool ok = true;
    for (const auto& s : {schema, other}) {
        g_schemas.push_back(s);
        ok = ok && g_admin->Run("CREATE SCHEMA " + s);
        auto c = pg::Conn::Open(g_base + " options='-csearch_path=" + s + "'", e);
        ok = ok && c && ApplyPgSchemaUpTo(*c, 15, e);
        ok = ok && g_admin->Run("CREATE TABLE " + s + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), "
                                "db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)") &&
             g_admin->Run("INSERT INTO " + s + ".mmo_db_identity VALUES (1, '" + id + "', 'r07_pg_fence_tests')");
    }
    Check(ok, "pg/setup", e);
    if (ok) {
        const pg::CapExpect right = Expect(false, id, schema);
        Check(AdoptAll(schema, id, right, "pg/right") == kLegacyAdopters, "pg/right-expectation-all-7-adopt");
        Check(AdoptAll(schema, id, Expect(false, id, other), "pg/schema") == 0, "pg/wrong-schema-all-refused");
        Check(AdoptAll(schema, id, Expect(false, wrongId, schema), "pg/id") == 0, "pg/wrong-id-deployKey-all-refused");
        Check(AdoptAll(schema, id, Expect(true, "", schema), "pg/legacy") == 0, "pg/wrong-legacy-flag-all-refused");

        // Real capped connection: the installed fence is exactly what OpenCappedPg was asked for.
        auto o = OpenV15(schema, id);
        const pg::CapFence* f = o.conn ? o.conn->Fence() : nullptr;
        Check(f && f->schema == schema && f->id == id && !f->legacy && f->minVersion == 15 && f->maxVersion == 15 &&
              f->deployKey == deploy::PgDeployLockKey(id), "pg/opencapped-fence-fields");

        // Forged fences on raw connections (the attack of AUDIT B, now only through the test seam).
        const std::string info = g_base + " options='-csearch_path=" + schema + "'";
        std::string reasons;
        pg::CapFence zero; zero.minVersion = 15; zero.maxVersion = 15;  // the old forged shape
        Check(ForgedAll(info, zero, nullptr, reasons) == 0, "pg/forged-default-fence-all-12-refused", reasons);
        pg::CapFence badKey = MkFence(false, id, schema, 16, 16); badKey.deployKey ^= 0x5a;
        reasons.clear();
        Check(ForgedAll(info, badKey, nullptr, reasons) == 0 && reasons.find("malformed cap fence") != std::string::npos,
              "pg/forged-wrong-deployKey-refused-before-schema-checks", reasons);
        // Well-formed forged fence for ANOTHER deployment, in each adopter's own version window.
        for (int v : {15, 16, 17}) {
            reasons.clear();
            const pg::CapFence alien = MkFence(false, wrongId, schema, v, v);
            const pg::CapExpect want = Expect(false, id, schema);
            Check(ForgedAll(info, alien, &want, reasons) == 0, "pg/forged-alien-fence-v" + std::to_string(v) + "-all-refused", reasons);
            if (v != 15)
                Check(reasons.find("does not match the expected deployment") != std::string::npos,
                      "pg/forged-alien-fence-v" + std::to_string(v) + "-refused-by-fence-not-schema", reasons);
            // r07-pg2 (D1 wiring): EACH profile adopter in its own window must refuse by the expectation, not only
            // some adopter; otherwise one adopter that drops `expected` hides behind its schema validation.
            // ForgedAll reason order: game Exp16, game P17, world Exp16, world P17, registry Exp16, registry P17,
            // social Exp16.
            if (v != 15) {
                std::vector<std::string> per;
                for (size_t from = 0, bar; (bar = reasons.find('|', from)) != std::string::npos; from = bar + 1)
                    per.push_back(reasons.substr(from, bar - from));
                static const char* const kNames[] = {"game-exp16", "game-p17", "world-exp16", "world-p17",
                                                     "registry-exp16", "registry-p17", "social-exp16"};
                const std::vector<size_t> own = v == 16 ? std::vector<size_t>{0, 2, 4, 6} : std::vector<size_t>{1, 3, 5};
                Check(per.size() == 7, "pg/forged-alien-fence-v" + std::to_string(v) + "-seven-profile-reasons", reasons);
                for (size_t i : own)
                    Check(i < per.size() && per[i].find("does not match the expected deployment") != std::string::npos,
                          "pg/forged-alien-fence-v" + std::to_string(v) + "-" + kNames[i] + "-refused-by-expectation",
                          i < per.size() ? per[i] : std::string("missing"));
            }
        }
        // S15b: the party authority adopter now enforces its version window (14..15).
        {
            const pg::CapExpect own = Expect(false, id, schema);
            auto c = pg::Conn::Open(info, e);
            if (c) pg::testing::FenceForge::Install(*c, MkFence(false, id, schema, 16, 16));
            Check(c && !PgPartyAuthorityStore::AdoptCapped(std::move(c), partyauth::Config{}, &own), "pg/party-authority-v16-fence-refused");
            c = pg::Conn::Open(info, e);
            if (c) pg::testing::FenceForge::Install(*c, MkFence(false, id, schema, 13, 13));
            Check(c && !PgPartyAuthorityStore::AdoptCapped(std::move(c), partyauth::Config{}, &own), "pg/party-authority-v13-fence-refused");
            c = pg::Conn::Open(info, e);
            if (c) pg::testing::FenceForge::Install(*c, MkFence(false, id, schema, 14, 14));
            Check(c && PgPartyAuthorityStore::AdoptCapped(std::move(c), partyauth::Config{}, &own), "pg/party-authority-v14-fence-accepted");
        }
    }
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(g_schemas.size()), "pg/cleanup-own-schemas-dropped");
    g_admin.reset();
}

int main()
{
    UnitTests();
    PgTests();
    std::printf("r07_pg_fence_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
