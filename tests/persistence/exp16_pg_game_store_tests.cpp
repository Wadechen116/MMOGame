// Schema16 step E3 (PostgreSQL): PgGameStore under the Exp16 profile on a schema-16 database, mirroring
// exp16_game_store_tests (SQLite). Unit cases always run; PG cases need MMO_PG_CONNINFO (conninfo WITHOUT password);
// unset -> unit cases, NOT TESTED list, exit 77. Every PG case uses its own schema mmo_test_exp16g_<pid>_<n>_<tag> and
// identity exp16g_<pid>_<n>; only those schemas are dropped.
#include "CappedOpen.h"
#include "DeployLock.h"
#include "PgCappedOpen.h"
#include "PgExp16Upgrade.h"
#include "PgGameStore.h"
#include "PgWorldStore.h"
#include "StoreFactory.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

// R-07 L3: Conn::InstallFence is private; this test-only friend is the seam (pg::testing::FenceForge).
namespace mmo::pg::testing {
struct FenceForge {
    static void Install(Conn& c, const CapFence& f) { c.InstallFence(f); }
};
}  // namespace mmo::pg::testing

using namespace mmo;
using namespace mmo::store;
using namespace mmo::persist;
using pg::Param;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& d = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name.c_str(), d.empty() ? "" : " -- ", d.c_str());
}

static void UnitTests()
{
    std::string e;
    PgTarget target;
    const std::string valid = "host=127.0.0.1 port=6543 dbname=game user=test sslmode=require options='-csearch_path=world'";
    Check(ParsePgRuntimeTarget(valid, "trusted_123", target, e) && target.schemas == std::vector<std::string>{"world"} &&
          BuildConninfo(target).find("sslmode='require'") != std::string::npos && target.identity.id == "trusted_123",
          "unit/runtime-target-preserves-tls-and-trusted-id", e);
    for (const auto& bad : std::vector<std::string>{"", "host=127.0.0.1 dbname=game options='-csearch_path=world'",
             "host=127.0.0.1 port=6543 dbname=game", "host=127.0.0.1 port=6543 dbname=game options='-csearch_path=a,b'",
             "host=127.0.0.1 port=6543 dbname=game options='-csearch_path=a -csearch_path=b'",
             "host=127.0.0.1 port=6543 dbname=game service=other options='-csearch_path=world'"})
        Check(!ParsePgRuntimeTarget(bad, "trusted_123", target, e), "unit/runtime-target-refuses-ambiguous-config");
    Check(!ParsePgRuntimeTarget(valid, "", target, e) && !ParsePgRuntimeTarget(valid, "bad id", target, e),
          "unit/runtime-target-requires-valid-trusted-id");
    const pg::CapExpect tex = ExpectFenceOf(target);
    auto a = PgGameStore::AdoptCapped(nullptr, 1000, 16, ExperienceProfile::Exp16, e, &tex);
    Check(!a && !e.empty(), "unit/exp16-adopt-null-refused", e);
    auto b = PgGameStore::AdoptCapped(nullptr, 1000, 15, ExperienceProfile::Legacy, e, &tex);
    Check(!b, "unit/legacy-adopt-null-refused", e);
}

static std::string g_base;
static std::unique_ptr<pg::Conn> g_admin;
static std::vector<std::string> g_schemas;
static int g_seq = 0;

static std::string Kv(const std::string& ci, const std::string& key)
{
    std::size_t p = 0;
    while (p < ci.size()) {
        while (p < ci.size() && ci[p] == ' ') ++p;
        std::size_t e = ci.find(' ', p);
        if (e == std::string::npos) e = ci.size();
        const std::string tok = ci.substr(p, e - p);
        if (tok.rfind(key + "=", 0) == 0) return tok.substr(key.size() + 1);
        p = e;
    }
    return "";
}
static std::string Q1(pg::Conn& c, const std::string& q)
{
    auto r = c.Exec(q);
    return (r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0)) ? r.Text(0, 0) : "<null/err>";
}
struct Fx { std::string schema, id, info; };
static Fx NewSchema(const std::string& tag, bool build15)
{
    Fx f;
    ++g_seq;
    f.schema = "mmo_test_exp16g_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq) + "_" + tag;
    if (f.schema.size() > 63) f.schema.resize(63);
    f.id = "exp16g_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq);
    f.info = g_base + " options='-csearch_path=" + f.schema + "'";
    g_schemas.push_back(f.schema);
    g_admin->Run("CREATE SCHEMA " + f.schema);
    if (build15) {
        std::string e;
        auto c = pg::Conn::Open(f.info, e);
        if (!c || !ApplyPgSchemaUpTo(*c, 15, e)) std::printf("  build v15 failed: %s\n", e.c_str());
        g_admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
        g_admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES (1, $1, 'exp16_pg_game_store_tests')", {Param::T(f.id)});
    }
    return f;
}
static bool UpgradeTo16(const Fx& f)
{
    PgTarget t;
    std::string e;
    const std::string spec = "host=" + Kv(g_base, "host") + " port=" + Kv(g_base, "port") + " dbname=" + Kv(g_base, "dbname") +
                             " schema=" + f.schema + " identity=" + f.id + (Kv(g_base, "user").empty() ? "" : " user=" + Kv(g_base, "user"));
    if (!ParsePgTarget(spec, t, e)) { std::printf("  target: %s\n", e.c_str()); return false; }
    deploy::LockStatus ls;
    auto session = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
    if (!session) { std::printf("  session: %s\n", e.c_str()); return false; }
    PgExp16Report rep;
    const bool ok = UpgradePgSchemaExplicit(*session, 16, true, rep, e);
    if (!ok) std::printf("  upgrade: %s\n", e.c_str());
    return ok;
}

static void TestOpenMatrix()
{
    std::string e;
    Fx v15 = NewSchema("m15", true);
    auto l15 = PgGameStore::Open(v15.info, 1000, ExperienceProfile::Legacy, e);
    Check(l15 && l15->ExpProfile() == ExperienceProfile::Legacy && l15->SchemaVersion() == 15, "pg/legacy-x-v15-accepted", e);
    l15.reset();
    auto x15 = PgGameStore::Open(v15.info, 1000, ExperienceProfile::Exp16, e);
    Check(!x15 && Q1(*g_admin, "SELECT version FROM " + v15.schema + ".mmo_schema_version") == "15" &&
              Q1(*g_admin, "SELECT to_regclass('" + v15.schema + ".mmo_exp_profile') IS NULL") == "t",
          "pg/exp16-x-v15-refused-unchanged", e);
    Fx fresh = NewSchema("mfresh", false);
    auto xf = PgGameStore::Open(fresh.info, 1000, ExperienceProfile::Exp16, e);
    Check(!xf && Q1(*g_admin, "SELECT count(*) FROM pg_class WHERE relnamespace = '" + fresh.schema + "'::regnamespace") == "0",
          "pg/exp16-x-fresh-refused-nothing-created", e);
    Fx v16 = NewSchema("m16", true);
    Check(UpgradeTo16(v16), "pg/m16-fixture-upgraded");
    auto l16 = PgGameStore::Open(v16.info, 1000, ExperienceProfile::Legacy, e);
    Check(!l16, "pg/legacy-x-v16-refused", e);
    auto x16 = PgGameStore::Open(v16.info, 1000, ExperienceProfile::Exp16, e);
    Check(x16 && x16->ExpProfile() == ExperienceProfile::Exp16 && x16->SchemaVersion() == 16, "pg/exp16-x-v16-accepted", e);
    x16.reset();
    std::string e2;
    auto plain = pg::Conn::Open(v16.info, e2);
    const pg::CapExpect anyEx;  // the connection carries no fence at all: refused before any expectation matters
    auto ad = PgGameStore::AdoptCapped(std::move(plain), 1000, 16, ExperienceProfile::Exp16, e2, &anyEx);
    Check(!ad, "pg/exp16-adopt-unfenced-refused", e2);
    // Tampered profile (same steps as exp16_pg_kill_tests): trigger disabled -> refused; digest changed -> refused.
    const std::string prof = v16.schema + ".mmo_exp_profile";
    Check(g_admin->Run("ALTER TABLE " + prof + " DISABLE TRIGGER trg_mmo_exp_profile_immutable"), "pg/tamper-trigger-disabled");
    auto t1 = PgGameStore::Open(v16.info, 1000, ExperienceProfile::Exp16, e);
    Check(!t1 && e.find("immutability triggers missing or disabled") != std::string::npos, "pg/exp16-disabled-trigger-refused", e);
    const std::string ck = Q1(*g_admin, "SELECT conname FROM pg_constraint WHERE conrelid = '" + prof + "'::regclass AND contype = 'c'"
                                        " AND pg_get_constraintdef(oid) LIKE '%new_curve_fnv64%'");
    const bool tampered = ck != "<null/err>" && g_admin->Run("ALTER TABLE " + prof + " DROP CONSTRAINT " + ck) &&
                          g_admin->Run("UPDATE " + prof + " SET new_curve_fnv64 = '0000000000000000'") &&
                          g_admin->Run("ALTER TABLE " + prof + " ENABLE TRIGGER trg_mmo_exp_profile_immutable");
    Check(tampered, "pg/tamper-step-took-effect", ck);
    auto t2 = PgGameStore::Open(v16.info, 1000, ExperienceProfile::Exp16, e);
    Check(tampered && !t2 && e.find("not the approved profile") != std::string::npos, "pg/exp16-tampered-profile-refused", e);
}

struct Ctx {
    std::unique_ptr<PgGameStore> s;
    CharacterId id = 0;
    AccountId acc = 0;
    CharacterFence f;
    Fx fx;
};
static bool Setup(const std::string& tag, Ctx& c)
{
    std::string e;
    c.fx = NewSchema(tag, true);
    if (!UpgradeTo16(c.fx)) return false;
    c.s = PgGameStore::Open(c.fx.info, 1000, ExperienceProfile::Exp16, e);
    if (!c.s) { std::printf("  open: %s\n", e.c_str()); return false; }
    auto a = c.s->CreateAccount("acc_" + tag, "password1");
    if (!a) return false;
    c.acc = a.value();
    auto ch = c.s->CreateCharacter(c.acc, "C" + tag, 0);
    if (!ch) return false;
    c.id = ch.value();
    auto l = c.s->AcquireCharacterLease(c.id, NodeIdentity{7, 9}, 60000);
    if (!l) return false;
    c.f = CharacterFence{c.id, NodeIdentity{7, 9}, l.value().epoch};
    return true;
}
static std::string Col(const Ctx& c, const std::string& col)
{
    return Q1(*g_admin, "SELECT " + col + "::text FROM " + c.fx.schema + ".characters WHERE id = " + std::to_string(c.id));
}

static void TestRoundTrip()
{
    Ctx c;
    Check(Setup("rt", c), "pg/rt-setup");
    if (!c.s) return;
    Check(Col(c, "exp_curve_version") == "16" && Col(c, "level") == "1" && Col(c, "exp") == "0", "pg/rt-created-curve16");
    const struct { const char* name; int64_t exp; } cases[] = {
        {"UINT32_MAX", int64_t(0xffffffffll)},
        {"UINT32_MAX+1", int64_t(0x100000000ll)},
        {"2^53+1", int64_t((1ll << 53) + 1)},
        {"INT64_MAX", std::numeric_limits<int64_t>::max()},
    };
    for (const auto& k : cases) {
        auto cur = c.s->LoadCharacter(c.id);
        if (!cur) { Check(false, std::string("pg/rt/") + k.name + "/load-before"); continue; }
        CharacterRecord rec = cur.value();
        rec.level = 1000;
        rec.exp = k.exp;
        auto sv = c.s->SaveCharacter(rec, c.f);
        Check(sv.ok(), std::string("pg/rt/") + k.name + "/fenced-save", ToString(sv.error()));
        auto back = c.s->LoadCharacter(c.id);
        Check(back && back.value().level == 1000 && back.value().exp == k.exp, std::string("pg/rt/") + k.name + "/reload-exact");
        Check(Col(c, "exp") == std::to_string(k.exp) && Col(c, "level") == "1000" && Col(c, "exp_curve_version") == "16",
              std::string("pg/rt/") + k.name + "/raw-row-exact", Col(c, "exp"));
        auto list = c.s->ListCharacters(c.acc);
        Check(list && list.value().size() == 1 && list.value()[0].exp == k.exp, std::string("pg/rt/") + k.name + "/list-exact");
    }
}

static void TestRefusalsAndFences()
{
    Ctx c;
    Check(Setup("ref", c), "pg/ref-setup");
    if (!c.s) return;
    CharacterRecord base = c.s->LoadCharacter(c.id).value();
    base.level = 1000;
    base.exp = 12345;
    Check(c.s->SaveCharacter(base, c.f).ok(), "pg/ref-baseline-saved");
    const std::string before = Col(c, "level || ':' || exp || ':' || data_version");
    auto bad = [&](const char* name, int32_t level, int64_t exp) {
        CharacterRecord x = base;
        x.level = level;
        x.exp = exp;
        auto f = c.s->SaveCharacter(x, c.f);
        Check(!f && f.error() == Error::InvalidInput && Col(c, "level || ':' || exp || ':' || data_version") == before,
              std::string("pg/ref/save-") + name + "-InvalidInput-unchanged", ToString(f.error()));
    };
    bad("level0", 0, 1);
    bad("level1001", 1001, 1);
    bad("exp-1", 1000, -1);
    const std::string tbl = c.fx.schema + ".characters", idw = " WHERE id = " + std::to_string(c.id);
    Check(!g_admin->Run("UPDATE " + tbl + " SET level = 1001" + idw), "pg/ref/db-check-level1001");
    Check(!g_admin->Run("UPDATE " + tbl + " SET exp_curve_version = 15" + idw), "pg/ref/db-check-curve15");
    // data_version: a DB-side bump makes the held snapshot stale.
    Check(g_admin->Run("UPDATE " + tbl + " SET data_version = data_version + 1" + idw), "pg/dv-bump");
    CharacterRecord stale = base;
    stale.exp = 1;
    auto s1 = c.s->SaveCharacter(stale, c.f);
    Check(!s1 && s1.error() == Error::StaleSnapshot && Col(c, "exp") == "12345", "pg/dv-stale-snapshot-refused", ToString(s1.error()));
    CharacterRecord ok = c.s->LoadCharacter(c.id).value();
    ok.exp = std::numeric_limits<int64_t>::max();
    CharacterFence staleEpoch = c.f;
    staleEpoch.epoch += 1;
    CharacterFence foreign = c.f;
    foreign.owner = NodeIdentity{8, 9};
    auto s2 = c.s->SaveCharacter(ok, staleEpoch);
    auto s3 = c.s->SaveCharacter(ok, foreign);
    Check(!s2 && !s3 && Col(c, "exp") == "12345", "pg/fence-bad-refused-unchanged");
    Check(c.s->SaveCharacter(ok, c.f).ok() && Col(c, "exp") == std::to_string(ok.exp), "pg/fence-good-saves-int64max");
}

static const char* const kPgCases[] = {
    "pg/legacy-x-v15-accepted", "pg/exp16-x-v15-refused-unchanged", "pg/exp16-x-fresh-refused-nothing-created",
    "pg/m16-fixture-upgraded", "pg/legacy-x-v16-refused", "pg/exp16-x-v16-accepted", "pg/exp16-adopt-unfenced-refused",
    "pg/tamper-trigger-disabled", "pg/exp16-disabled-trigger-refused", "pg/tamper-step-took-effect",
    "pg/exp16-tampered-profile-refused", "pg/rt-setup", "pg/rt-created-curve16", "pg/rt/{UINT32_MAX,UINT32_MAX+1,2^53+1,INT64_MAX}/*",
    "pg/ref-setup", "pg/ref-baseline-saved", "pg/ref/save-{level0,level1001,exp-1}-InvalidInput-unchanged",
    "pg/ref/db-check-level1001", "pg/ref/db-check-curve15", "pg/dv-bump", "pg/dv-stale-snapshot-refused",
    "pg/fence-bad-refused-unchanged", "pg/fence-good-saves-int64max", "pg/cleanup-own-schemas-dropped",
};

static void TestReconnectAndAdoption()
{
    std::string e;
    Fx f = NewSchema("reset", true);
    Check(UpgradeTo16(f), "pg/reconnect-fixture-upgraded");
    auto game = PgGameStore::Open(f.info, 1000, ExperienceProfile::Exp16, e);
    auto world = PgWorldStore::Open(f.info, ExperienceProfile::Exp16, e);
    Check(game && world, "pg/reconnect-both-open", e);
    if (!game || !world) return;
    game->Connection().Reset();
    world->Connection().Reset();
    Check(game->Connection().Healthy() && game->Connection().Idle() &&
          world->Connection().Healthy() && world->Connection().Idle(), "pg/reconnect-valid-profile-accepted");
    // Rejection controls for adapters: test-only fences must not silently allow a Legacy object on v16,
    // or an Exp16 object with a broad fence. No genuine capped-v16 positive open is claimed by this seam.
    auto conn = pg::Conn::Open(f.info, e);
    pg::CapFence fake;  // well formed (legacy key + schema) so only the version range can refuse it
    fake.minVersion = 15; fake.maxVersion = 16;
    fake.legacy = true; fake.schema = "forged";
    fake.deployKey = deploy::PgDeployLockKey("legacy");
    pg::CapExpect fakeEx;  // matches the forged identity so only the version range can refuse
    fakeEx.legacy = true; fakeEx.schema = "forged";
    Check(conn != nullptr, "pg/adopt-rejection-has-real-connection", e);
    if (conn) pg::testing::FenceForge::Install(*conn, fake);
    Check(!PgGameStore::AdoptCapped(std::move(conn), 1000, 16, &fakeEx), "pg/adopt-legacy-v16-refused");
    conn = pg::Conn::Open(f.info, e);
    Check(conn != nullptr, "pg/adopt-rejection-has-real-connection", e);
    if (conn) pg::testing::FenceForge::Install(*conn, fake);
    Check(!PgGameStore::AdoptCapped(std::move(conn), 1000, 16, ExperienceProfile::Exp16, e, &fakeEx), "pg/adopt-exp16-broad-fence-refused");
    conn = pg::Conn::Open(f.info, e);
    Check(conn != nullptr, "pg/adopt-rejection-has-real-connection", e);
    if (conn) pg::testing::FenceForge::Install(*conn, fake);
    Check(!PgWorldStore::AdoptCapped(std::move(conn), &fakeEx), "pg/world-adopt-legacy-v16-refused");
    conn = pg::Conn::Open(f.info, e);
    Check(conn != nullptr, "pg/adopt-rejection-has-real-connection", e);
    if (conn) pg::testing::FenceForge::Install(*conn, fake);
    Check(!PgWorldStore::AdoptCapped(std::move(conn), ExperienceProfile::Exp16, e, &fakeEx), "pg/world-adopt-exp16-broad-fence-refused");
    // Chain order preserves the existing deployment/binding hook and short-circuits profile access after refusal.
    conn = pg::Conn::Open(f.info, e);
    if (conn) {
        std::string order;
        conn->SetOnConnect([&](pg::Conn&, std::string&) { order += 'A'; return true; });
        conn->ChainOnConnect([&](pg::Conn&, std::string&) { order += 'B'; return true; });
        conn->Reset();
        Check(conn->Healthy() && order == "AB", "pg/chain-prior-hook-runs-first");
        conn->SetOnConnect([&](pg::Conn&, std::string&) { order += 'X'; return false; });
        conn->ChainOnConnect([&](pg::Conn&, std::string&) { order += 'Y'; return true; });
        order.clear();
        conn->Reset();
        Check(conn->Poisoned() && order == "X", "pg/chain-prior-refusal-short-circuits");
    } else Check(false, "pg/chain-open", e);
    Check(g_admin->Run("ALTER TABLE " + f.schema + ".mmo_exp_profile DISABLE TRIGGER trg_mmo_exp_profile_immutable"),
          "pg/reconnect-tamper-trigger-disabled");
    game->Connection().Reset();
    world->Connection().Reset();
    Check(game->Connection().Poisoned() && !game->Connection().Healthy(), "pg/reconnect-game-invalid-profile-poisoned");
    Check(world->Connection().Poisoned() && !world->Connection().Healthy(), "pg/reconnect-world-invalid-profile-poisoned");
    auto denied = game->ListCharacters(1);
    Check(!denied && denied.error() == Error::OwnershipLost, "pg/reconnect-invalid-profile-no-further-requests");
}

static std::string FactoryDataFingerprint(const Fx& f)
{
    std::string result;
    auto names = PgExpectedRelations(16);
    names.push_back("mmo_db_identity");
    for (const auto& name : names) {
        const auto rows = g_admin->Exec("SELECT row_to_json(t)::text FROM " + f.schema + "." + name +
                                       " t ORDER BY row_to_json(t)::text");
        if (!rows.Ok()) { Check(false, "pg/protected-factory-fingerprint-query", name); return "<failed>"; }
        result += name + ":";
        for (int i = 0; i < rows.Rows(); ++i) result += std::to_string(rows.Text(i, 0).size()) + ":" + rows.Text(i, 0);
    }
    return result;
}

static void TestProtectedFactory()
{
    Fx f = NewSchema("factory", true);
    Check(UpgradeTo16(f), "pg/protected-factory-genuine-upgrade");
    std::string e;
    StoreOptions options;
    options.experienceProfile = ExperienceProfile::Exp16;
    options.dbInstanceId = f.id;
    const std::string url = "postgres:" + f.info;
    const std::string before = FactoryDataFingerprint(f);
    auto game = OpenGameStore(url, 1000, options, e);
    auto world = OpenWorldStore(url, options, e);
    Check(game && world && game->ExpProfile() == ExperienceProfile::Exp16,
          "pg/protected-factory-game-and-world-open", e);
    auto proof = OpenReadyProofPublisher(url, options, e);
    Check(proof != nullptr, "pg/protected-factory-proof-open", e);
    social::SocialConfig socialConfig;
    socialConfig.self = {1, 1};
    socialConfig.world = 1;
    Check(social::Validate(socialConfig), "pg/protected-factory-social-positive-config-valid");
    auto social = OpenSocialStore(url, socialConfig, options, e);
    Check(social != nullptr, "pg/protected-factory-social-open", e);
    Check(!OpenSocialStore(url, social::SocialConfig{}, options, e) && e == "invalid social store configuration",
          "pg/protected-factory-invalid-social-config-still-refused", e);
    auto* actual = dynamic_cast<PgGameStore*>(game.get());
    Check(actual && actual->Connection().Fence() && actual->Connection().Fence()->minVersion == 16 &&
          actual->Connection().Fence()->maxVersion == 16 && actual->Connection().Fence()->id == f.id,
          "pg/protected-factory-real-exact16-fence");
    deploy::LockStatus lockStatus;
    auto blocked = deploy::PgDeployLock::Acquire(f.info, f.id, deploy::LockMode::Exclusive, lockStatus, e);
    Check(!blocked && lockStatus == deploy::LockStatus::Busy, "pg/protected-factory-runtime-holds-shared-deploy-key", e);
    for (const std::string& id : {std::string(), std::string("bad id"), f.id + "_wrong"}) {
        options.dbInstanceId = id;
        const std::string expectedReason = id == f.id + "_wrong" ? "identity refused" : "exact configured db_instance_id";
        auto badGame = OpenGameStore(url, 1000, options, e);
        const std::string gameReason = e;
        auto badWorld = OpenWorldStore(url, options, e);
        const std::string worldReason = e;
        auto badProof = OpenReadyProofPublisher(url, options, e);
        const std::string proofReason = e;
        auto badSocial = OpenSocialStore(url, socialConfig, options, e);
        Check(!badGame && !badWorld && !badProof && !badSocial &&
              gameReason.find(expectedReason) != std::string::npos && worldReason.find(expectedReason) != std::string::npos &&
              proofReason.find(expectedReason) != std::string::npos && e.find(expectedReason) != std::string::npos,
              "pg/protected-factory-wrong-or-missing-id-reason-preserved", e);
    }
    options.dbInstanceId = f.id;
    Check(FactoryDataFingerprint(f) == before, "pg/protected-factory-all-data-unchanged-after-open-and-refusals");
    if (actual) {
        actual->Connection().Reset();
        Check(actual->Connection().Healthy() && actual->Connection().Idle(), "pg/protected-factory-good-reset");
        Check(g_admin->Exec("UPDATE " + f.schema + ".mmo_db_identity SET db_instance_id=$1", {Param::T(f.id + "_changed")}).Ok(),
              "pg/protected-factory-identity-change-applied");
        Check(Q1(*g_admin, "SELECT db_instance_id FROM " + f.schema + ".mmo_db_identity") == f.id + "_changed",
              "pg/protected-factory-identity-change-observed");
        actual->Connection().Reset();
        Check(actual->Connection().Poisoned(), "pg/protected-factory-identity-change-reset-poisons");
        Check(g_admin->Exec("UPDATE " + f.schema + ".mmo_db_identity SET db_instance_id=$1", {Param::T(f.id)}).Ok(),
              "pg/protected-factory-restore-owned-identity");
    }
    game.reset();
    game = OpenGameStore(url, 1000, options, e);
    actual = dynamic_cast<PgGameStore*>(game.get());
    Check(actual != nullptr, "pg/protected-factory-reopen-after-id-restored", e);
    Check(g_admin->Run("ALTER TABLE " + f.schema + ".mmo_exp_profile DISABLE TRIGGER trg_mmo_exp_profile_immutable"),
          "pg/protected-factory-profile-tamper-applied");
    Check(Q1(*g_admin, "SELECT tgenabled FROM pg_trigger WHERE tgrelid='" + f.schema +
              ".mmo_exp_profile'::regclass AND tgname='trg_mmo_exp_profile_immutable'") == "D",
          "pg/protected-factory-profile-tamper-observed");
    if (actual) {
        actual->Connection().Reset();
        Check(actual->Connection().Poisoned(), "pg/protected-factory-profile-change-reset-poisons");
    }
    Check(!OpenGameStore(url, 1000, options, e) && !OpenWorldStore(url, options, e),
          "pg/protected-factory-invalid-profile-open-refused", e);
    Check(g_admin->Run("ALTER TABLE " + f.schema + ".mmo_exp_profile ENABLE TRIGGER trg_mmo_exp_profile_immutable"),
          "pg/protected-factory-restore-profile-trigger");
    game.reset();
    game = OpenGameStore(url, 1000, options, e);
    actual = dynamic_cast<PgGameStore*>(game.get());
    Check(actual != nullptr, "pg/protected-factory-reopen-after-profile-restored", e);
    Check(g_admin->Run("UPDATE " + f.schema + ".mmo_schema_version SET version=15"), "pg/protected-factory-version-tamper-applied");
    Check(Q1(*g_admin, "SELECT version FROM " + f.schema + ".mmo_schema_version") == "15", "pg/protected-factory-version-tamper-observed");
    if (actual) {
        actual->Connection().Reset();
        Check(actual->Connection().Poisoned(), "pg/protected-factory-version-change-reset-poisons");
    }
    Check(g_admin->Run("UPDATE " + f.schema + ".mmo_schema_version SET version=16"), "pg/protected-factory-restore-version");
    game.reset(); world.reset(); proof.reset(); social.reset();
    auto available = deploy::PgDeployLock::Acquire(f.info, f.id, deploy::LockMode::Exclusive, lockStatus, e);
    Check(available && lockStatus == deploy::LockStatus::Acquired, "pg/protected-factory-close-releases-deploy-key", e);
    available.reset();
    Check(g_admin->Run("DELETE FROM " + f.schema + ".mmo_db_identity"), "pg/protected-factory-remove-owned-id");
    Check(!OpenGameStore(url, 1000, options, e) && !OpenWorldStore(url, options, e),
          "pg/protected-factory-empty-identity-refused", e);
    Check(Q1(*g_admin, "SELECT count(*) FROM " + f.schema + ".mmo_db_identity") == "0",
          "pg/protected-factory-empty-identity-not-auto-created");
    Check(g_admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES(1,$1,'factory-test')", {Param::T(f.id)}).Ok(),
          "pg/protected-factory-reinsert-owned-id");
    Check(g_admin->Run("DROP TABLE " + f.schema + ".mmo_db_identity"), "pg/protected-factory-drop-owned-id-table");
    Check(!OpenGameStore(url, 1000, options, e) && !OpenWorldStore(url, options, e),
          "pg/protected-factory-missing-identity-table-refused", e);
    Check(Q1(*g_admin, "SELECT to_regclass('" + f.schema + ".mmo_db_identity') IS NULL") == "t",
          "pg/protected-factory-identity-table-not-auto-created");
    Check(g_admin->Run("CREATE TABLE " + f.schema + ".mmo_db_identity(k INTEGER PRIMARY KEY, db_instance_id TEXT, created_by TEXT)"),
          "pg/protected-factory-own-multirow-negative-table");
    Check(g_admin->Exec("INSERT INTO " + f.schema + ".mmo_db_identity VALUES(1,$1,'test'),(2,$1,'test')", {Param::T(f.id)}).Ok(),
          "pg/protected-factory-multirow-applied");
    Check(Q1(*g_admin, "SELECT count(*) FROM " + f.schema + ".mmo_db_identity") == "2", "pg/protected-factory-multirow-observed");
    const auto multiBefore = FactoryDataFingerprint(f);
    Check(!OpenGameStore(url, 1000, options, e) && !OpenWorldStore(url, options, e),
          "pg/protected-factory-multirow-identity-refused", e);
    Check(FactoryDataFingerprint(f) == multiBefore, "pg/protected-factory-multirow-all-data-unchanged");
    Fx v15 = NewSchema("factory15", true);
    options.dbInstanceId = v15.id;
    Check(!OpenGameStore("postgres:" + v15.info, 1000, options, e) && !OpenWorldStore("postgres:" + v15.info, options, e),
          "pg/protected-factory-exp16-refuses-v15", e);
    Check(Q1(*g_admin, "SELECT version FROM " + v15.schema + ".mmo_schema_version") == "15" &&
          Q1(*g_admin, "SELECT to_regclass('" + v15.schema + ".mmo_exp_profile') IS NULL") == "t",
          "pg/protected-factory-v15-not-upgraded");
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
    UnitTests();
#ifdef _WIN32
    char* env = nullptr;
    size_t envLen = 0;
    if (_dupenv_s(&env, &envLen, "MMO_PG_CONNINFO") == 0 && env) g_base = env;
    std::free(env);
#else
    const char* env = std::getenv("MMO_PG_CONNINFO");
    g_base = env ? env : "";
#endif
    if (g_base.empty()) {
        for (const char* n : kPgCases) std::printf("NOT TESTED: %s (MMO_PG_CONNINFO not set)\n", n);
        std::printf("exp16_pg_game_store_tests: %d passed, %d failed; PG cases SKIPPED\n", g_pass, g_fail);
        return g_fail ? 1 : 77;
    }
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { std::printf("FAIL: cannot connect\n"); return 1; }
    TestOpenMatrix();
    TestRoundTrip();
    TestRefusalsAndFences();
    TestReconnectAndAdoption();
    TestProtectedFactory();
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    Check(dropped == int(g_schemas.size()), "pg/cleanup-own-schemas-dropped");
    std::printf("exp16_pg_game_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
