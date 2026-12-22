// Schema16 step C: explicit PostgreSQL EXP16 upgrade (PgExp16Upgrade.h). Unit cases always run; PG cases need
// MMO_PG_CONNINFO (libpq conninfo WITHOUT password). Unset -> unit cases, then exit 77 (CTest SKIP_RETURN_CODE).
// Every PG case uses its own schema mmo_test_exp16_<pid>_<n>_<tag> and its own db_instance_id exp16t_<pid>_<n>
// (so the exclusive deployment advisory key is unique to this run); only those schemas are dropped.
#include "CappedOpen.h"
#include "DeployLock.h"
#include "PgCappedOpen.h"
#include "PgExp16Upgrade.h"
#include "PgWorldStore.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>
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
using namespace mmo::store;
using namespace mmo::persist;
namespace EPR = ExperienceProgressionRules;
using Fault = exp16_testing::Fault;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const char* name, const std::string& detail = "")
{
    if (ok) ++g_pass; else ++g_fail;
    std::printf("%s: %s%s%s\n", ok ? "PASS" : "FAIL", name, detail.empty() ? "" : " -- ", detail.c_str());
}

// ------------------------------------------------------------------ unit

static void UnitTests()
{
    const EPR::Curve o = Exp16Migration::BuildOldCurve(), n = Exp16Migration::BuildNewCurve();
    std::string why;
    Check(Exp16CurveFnv64Hex(o) == kExp16OldCurveFnv64 && Exp16CurveFnv64Hex(n) == kExp16NewCurveFnv64, "unit/pinned-curve-digests",
          Exp16CurveFnv64Hex(o) + " " + Exp16CurveFnv64Hex(n));
    Check(Exp16CurvesApproved(o, n, why), "unit/approved-curves-accepted", why);
    Check(!Exp16CurvesApproved(n, o, why), "unit/swapped-curves-refused", why);
    Check(!Exp16CurvesApproved(o, EPR::BuildCubicThresholdCurve(999), why), "unit/new-curve-999-refused", why);
    Check(!Exp16CurvesApproved(EPR::BuildLegacyReferenceCappedCurve(99), n, why), "unit/old-curve-99-refused", why);
    std::vector<uint64_t> t;
    for (uint64_t L = 1; L <= 1000; ++L) t.push_back(10 * L * L * L);
    t[499] += 1;
    Check(!Exp16CurvesApproved(o, EPR::Curve::FromUnsignedThresholds(t), why), "unit/new-curve-one-threshold-off-refused", why);
    std::vector<uint64_t> lt;
    for (std::size_t L = 1; L <= 100; ++L) lt.push_back(*o.ThresholdFor(L));
    lt[10] -= 1;
    Check(!Exp16CurvesApproved(EPR::Curve::FromUnsignedThresholds(lt), n, why), "unit/old-curve-uncapped-copy-refused", why);
    int64_t dup = 0;
    Check(Exp16UniqueIds({{1, 1, 0}, {2, 1, 0}}, dup), "unit/unique-ids-ok");
    Check(!Exp16UniqueIds({{1, 1, 0}, {2, 1, 0}, {1, 2, 0}}, dup) && dup == 1, "unit/duplicate-id-detected");
    const auto r16 = PgExpectedRelations(16), r15 = PgExpectedRelations(15);
    auto has = [](const std::vector<std::string>& v, const char* x) { for (auto& s : v) if (s == x) return true; return false; };
    Check(has(r16, "mmo_exp_profile") && has(r16, "mmo_exp16_migration") && !has(r15, "mmo_exp_profile") &&
              r16.size() == r15.size() + 2,
          "unit/expected-relations-v16");
    Check(PgLatestSchemaVersion() == 16 && kPgProductionSchemaVersion == 15, "unit/latest-16-production-15");
}

// ------------------------------------------------------------------ PG helpers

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
static std::string Q1(pg::Conn& c, const std::string& q, const std::vector<pg::Param>& p = {})
{
    auto r = c.Exec(q, p);
    return (r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0)) ? r.Text(0, 0) : "<err>";
}

struct Fx {
    std::string schema, id;
    std::unique_ptr<pg::Conn> c;  // search_path = schema
};

static std::string Info(const std::string& schema) { return g_base + " options='-csearch_path=" + schema + "'"; }

static Fx NewFx(const std::string& tag, bool build15 = true)
{
    Fx f;
    ++g_seq;
    f.schema = "mmo_test_exp16_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq) + "_" + tag;
    if (f.schema.size() > 63) f.schema.resize(63);
    f.id = "exp16t_" + std::to_string(MMO_GETPID()) + "_" + std::to_string(g_seq);
    g_schemas.push_back(f.schema);
    if (!g_admin->Run("CREATE SCHEMA " + f.schema)) { std::printf("  create schema failed\n"); return f; }
    std::string e;
    f.c = pg::Conn::Open(Info(f.schema), e);
    if (!f.c) return f;
    if (build15) {
        if (!ApplyPgSchemaUpTo(*f.c, 15, e)) std::printf("  build v15 failed: %s\n", e.c_str());
        f.c->Run("CREATE TABLE mmo_db_identity (k INTEGER PRIMARY KEY CHECK (k = 1), db_instance_id TEXT NOT NULL, created_by TEXT NOT NULL)");
        f.c->Exec("INSERT INTO mmo_db_identity VALUES (1, $1, 'exp16_pg_upgrade_tests')", {pg::Param::T(f.id)});
    }
    return f;
}

static int64_t AddChar(Fx& f, const std::string& name, int64_t level, int64_t exp, int64_t dv = 0)
{
    auto a = f.c->Exec("INSERT INTO accounts(username, password_hash) VALUES($1, 'x') RETURNING id", {pg::Param::T("a_" + name)});
    if (!a.Ok() || a.Rows() != 1) return -1;
    auto r = f.c->Exec("INSERT INTO characters(account_id, name, class_id, level, exp, data_version) VALUES($1,$2,1,$3,$4,$5) RETURNING id",
                       {pg::Param::I(a.I(0, 0)), pg::Param::T(name), pg::Param::I(level), pg::Param::I(exp), pg::Param::I(dv)});
    return (r.Ok() && r.Rows() == 1) ? r.I(0, 0) : -1;
}

// Catalog dump with the schema name normalised: columns, constraints, indexes, triggers, functions, tables.
static std::string Catalog(const std::string& s)
{
    const pg::Param P = pg::Param::T(s);
    std::string out;
    auto add = [&](const std::string& q) {
        auto r = g_admin->Exec(q, {P});
        if (!r.Ok()) { out += "<query failed>\n"; return; }
        for (int i = 0; i < r.Rows(); ++i) {
            for (int j = 0; j < 8; ++j) {
                std::string v;
                if (j < 8) { v = r.Text(i, j); }
                std::size_t at;
                while ((at = v.find(s)) != std::string::npos) v.replace(at, s.size(), "S");
                out += v + "|";
            }
            out += "\n";
        }
    };
    add("SELECT table_name, column_name, data_type, coalesce(column_default,''), is_nullable, ordinal_position::text, '', ''"
        " FROM information_schema.columns WHERE table_schema = $1 ORDER BY 1, 2");
    add("SELECT conrelid::regclass::text, conname, contype::text, pg_get_constraintdef(oid), convalidated::text, '', '', ''"
        " FROM pg_constraint WHERE connamespace = $1::text::regnamespace ORDER BY 1, 2");
    add("SELECT tablename, indexname, indexdef, '', '', '', '', '' FROM pg_indexes WHERE schemaname = $1 ORDER BY 1, 2");
    add("SELECT tgrelid::regclass::text, tgname, pg_get_triggerdef(oid), tgenabled::text, '', '', '', ''"
        " FROM pg_trigger WHERE NOT tgisinternal AND tgrelid IN (SELECT oid FROM pg_class WHERE relnamespace = $1::text::regnamespace)"
        " ORDER BY 1, 2");
    add("SELECT proname, prosrc, '', '', '', '', '', '' FROM pg_proc WHERE pronamespace = $1::text::regnamespace ORDER BY 1");
    add("SELECT relname, relkind::text, '', '', '', '', '', '' FROM pg_class WHERE relnamespace = $1::text::regnamespace ORDER BY 1");
    return out;
}
// Catalog + every row that the upgrade could touch.
static std::string State(const std::string& s)
{
    std::string d = Catalog(s);
    auto rows = [&](const std::string& q) { d += Q1(*g_admin, "SELECT coalesce(md5(string_agg(t::text, ';' ORDER BY t::text)), 'empty') FROM (" + q + ") t") + "\n"; };
    rows("SELECT * FROM " + s + ".characters");
    rows("SELECT * FROM " + s + ".world_kills");
    rows("SELECT * FROM " + s + ".character_leases");
    rows("SELECT * FROM " + s + ".mmo_schema_version");
    return d;
}

struct Up {
    bool ok = false;
    PgExp16Report rep;
    std::string err;
};
static PgTarget TargetFor(const std::string& schema, const DbIdentity& id)
{
    PgTarget t;
    std::string e;
    const std::string spec = "host=" + Kv(g_base, "host") + " port=" + Kv(g_base, "port") + " dbname=" + Kv(g_base, "dbname") +
                             " schema=" + schema + " identity=" + (id.legacy ? std::string("legacy") : id.id) +
                             (Kv(g_base, "user").empty() ? "" : " user=" + Kv(g_base, "user"));
    if (!ParsePgTarget(spec, t, e)) std::printf("  target parse failed: %s\n", e.c_str());
    return t;
}
// Acquires a deployment session (EXCLUSIVE by default) for the fixture target, then upgrades. `conn` (optional)
// replaces the connection the upgrade would open itself (binding negatives).
static Up Upgrade(Fx& f, bool confirm = true, deploy::LockMode mode = deploy::LockMode::Exclusive,
                  const DbIdentity* idOverride = nullptr, pg::Conn* conn = nullptr)
{
    Up u;
    const PgTarget t = TargetFor(f.schema, idOverride ? *idOverride : DbIdentity::Exact(f.id));
    deploy::LockStatus st;
    std::string e;
    auto session = DeploymentSession::Acquire(t, mode, st, e);
    if (!session) { u.err = std::string("session: ") + deploy::ToString(st) + " " + e; return u; }
    u.ok = conn ? UpgradePgSchemaExplicitOnConn(*conn, *session, 16, confirm, u.rep, u.err)
                : UpgradePgSchemaExplicit(*session, 16, confirm, u.rep, u.err);
    return u;
}

// ------------------------------------------------------------------ PG cases

static void TestFreshEqualsUpgraded()
{
    Fx fresh = NewFx("fresh");
    Up a = Upgrade(fresh);
    Check(a.ok && a.rep.rows == 0 && Q1(*fresh.c, "SELECT version FROM mmo_schema_version") == "16", "pg/fresh-v16-upgrade", a.err);

    Fx up = NewFx("upg");
    const int64_t c1 = AddChar(up, "z0", 1, 0, 7);
    const int64_t c2 = AddChar(up, "full1", 1, 100, 0);        // 100% at L1 -> 10, same level
    const int64_t c3 = AddChar(up, "mid10", 10, 1000, 41);
    const int64_t c4 = AddChar(up, "cap50", 50, 4294967295LL, 3);  // 100% of the capped legacy threshold
    const int64_t c5 = AddChar(up, "l100", 100, 123456789, 9);
    up.c->Run("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
              " VALUES (1, 10, 1, " + std::to_string(c3) + ", 5, 6, 1)");
    const EPR::Curve oc = Exp16Migration::BuildOldCurve(), nc = Exp16Migration::BuildNewCurve();
    std::vector<Exp16Migration::Row> want = {{c1, 1, 0}, {c2, 1, 100}, {c3, 10, 1000}, {c4, 50, 4294967295LL}, {c5, 100, 123456789}};
    auto plan = Exp16Migration::PlanAll(want, oc, nc);
    Up b = Upgrade(up);
    Check(b.ok && b.rep.rows == 5 && b.rep.atFull == 2, "pg/populated-upgrade", b.err);
    Check(Catalog(fresh.schema) == Catalog(up.schema), "pg/fresh-v16-catalog-equals-upgraded",
          "information_schema/pg_constraint/pg_indexes/pg_trigger/pg_proc/pg_class");
    bool vals = bool(plan);
    std::string det;
    const int64_t dvBefore[] = {7, 0, 41, 3, 9};
    for (std::size_t i = 0; vals && i < plan.plans.size(); ++i) {
        auto r = up.c->Exec("SELECT level, exp, data_version, exp_curve_version FROM characters WHERE id = $1", {pg::Param::I(plan.plans[i].id)});
        if (!r.Ok() || r.Rows() != 1 || r.I(0, 0) != plan.plans[i].level || uint64_t(r.I(0, 1)) != plan.plans[i].newExp ||
            r.I(0, 2) != dvBefore[i] + 1 || r.I(0, 3) != 16) {
            vals = false;
            det = "row " + std::to_string(i);
        }
    }
    Check(vals, "pg/rows-equal-planner-and-data-version-bumped", det);
    Check(Q1(*up.c, "SELECT exp FROM characters WHERE id = " + std::to_string(c2)) == "10" &&
              Q1(*up.c, "SELECT level FROM characters WHERE id = " + std::to_string(c4)) == "50" &&
              Q1(*up.c, "SELECT exp FROM characters WHERE id = " + std::to_string(c4)) == "1250000",
          "pg/full-progress-keeps-level");
    Check(Q1(*up.c, "SELECT count(*) FROM mmo_exp16_migration WHERE new_data_version = old_data_version + 1") == "5" &&
              Q1(*up.c, "SELECT backup_evidence || ',' || migrated_rows || ',' || old_curve_fnv64 || ',' || new_curve_fnv64 FROM mmo_exp_profile") ==
                  std::string("pg-operator-confirmed,5,") + kExp16OldCurveFnv64 + "," + kExp16NewCurveFnv64,
          "pg/audit-and-profile");
    Check(Q1(*up.c, "SELECT legacy_v15::text || coalesce(exp_after::text, 'NULL') || coalesce(data_version_after::text, 'NULL') FROM world_kills") == "1NULLNULL",
          "pg/v15-kill-receipt-legacy-marker-no-fabricated-after-values");
    Check(!up.c->Run("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
                     " VALUES (1, 11, 1, 1, 7, 8, 2)"),
          "pg/new-kill-receipt-must-state-marker");
    Check(!up.c->Run("UPDATE mmo_exp_profile SET migrated_rows = 0") && !up.c->Run("DELETE FROM mmo_exp_profile") &&
              !up.c->Run("TRUNCATE mmo_exp_profile") && !up.c->Run("UPDATE mmo_exp16_migration SET new_exp = 0") &&
              !up.c->Run("DELETE FROM mmo_exp16_migration") && Q1(*up.c, "SELECT count(*) FROM mmo_exp_profile") == "1",
          "pg/profile-and-audit-immutable");
    Check(!up.c->Run("UPDATE characters SET exp_curve_version = 15") && !up.c->Run("UPDATE characters SET level = 1001"),
          "pg/characters-v16-constraints-enforced");
    const int64_t c6 = AddChar(up, "after16", 1, 0);
    Check(Q1(*up.c, "SELECT exp_curve_version FROM characters WHERE id = " + std::to_string(c6)) == "16", "pg/new-character-defaults-to-curve-16");

    // v15 gate: production paths refuse v16 and change nothing.
    const std::string st = State(up.schema);
    std::string e;
    Check(!ApplyPgSchema(*up.c, e) && e.rfind("SchemaTooNew", 0) == 0, "pg/v15-gate-ApplyPgSchema-refuses-v16", e);
    std::string ew;
    auto w = PgWorldStore::Open(Info(up.schema), ew);
    Check(!w, "pg/v15-gate-PgWorldStore-Open-refuses-v16", ew);
    int from = 0;
    Check(!UpgradePgSchemaExplicit(*up.c, true, from, e) && from == 16, "pg/v15-gate-legacy-upgrade-refuses-v16", e);
    Up again = Upgrade(up);
    Check(!again.ok && again.rep.why == PgExp16Refusal::WrongVersion && State(up.schema) == st, "pg/second-exp16-upgrade-refused-unchanged",
          again.err);
    // Capped opener (V1 and V15) refuses a v16 schema.
    PgTarget t;
    const std::string spec = "host=" + Kv(g_base, "host") + " port=" + Kv(g_base, "port") + " dbname=" + Kv(g_base, "dbname") +
                             " schema=" + up.schema + " identity=" + up.id + (Kv(g_base, "user").empty() ? "" : " user=" + Kv(g_base, "user"));
    if (ParsePgTarget(spec, t, e)) {
        deploy::LockStatus ls;
        for (DbMode m : {DbMode::V1, DbMode::V15}) {
            auto session = DeploymentSession::Acquire(t, deploy::LockMode::Shared, ls, e);
            CapPolicy p;
            p.mode = m;
            p.expected = DbIdentity::Exact(up.id);
            OpenRefusal why = OpenRefusal::None;
            std::string d;
            auto c = session ? OpenCappedPg(*session, t, p, why, d) : nullptr;
            Check(session && !c && why == OpenRefusal::NewerThanBuild && State(up.schema) == st,
                  m == DbMode::V1 ? "pg/capped-open-V1-refuses-v16" : "pg/capped-open-V15-refuses-v16", ToString(why) + std::string(" ") + d);
        }
    } else {
        Check(false, "pg/capped-open-target-parse", e);
    }
    // Non-explicit paths cannot reach 16.
    Fx s15 = NewFx("cap15");
    const std::string s15st = State(s15.schema);
    Check(!ApplyPgSchemaUpTo(*s15.c, 16, e) && State(s15.schema) == s15st, "pg/ApplyPgSchemaUpTo-16-refused", e);
    s15.c->Run("BEGIN");
    const bool step = ApplyPgMigrationStepInTx(*s15.c, 15, e);
    s15.c->Run("ROLLBACK");
    Check(!step && State(s15.schema) == s15st, "pg/ApplyPgMigrationStepInTx-15-refused", e);
}

static void TestRefusals()
{
    // Bad rows: progress beyond the legacy threshold; level outside 1..100.
    {
        Fx f = NewFx("badexp");
        AddChar(f, "ok", 5, 10);
        AddChar(f, "over", 1, 101);
        const std::string st = State(f.schema);
        Up u = Upgrade(f);
        Check(!u.ok && u.rep.why == PgExp16Refusal::BadRow && u.rep.rowErrors.size() == 1 &&
                  u.rep.rowErrors[0].status == Exp16Migration::Status::InvalidLegacyProgress && State(f.schema) == st,
              "pg/bad-row-legacy-progress-refused-unchanged", u.err);
    }
    {
        Fx f = NewFx("badlvl");
        AddChar(f, "l101", 101, 0);
        const std::string st = State(f.schema);
        Up u = Upgrade(f);
        Check(!u.ok && u.rep.why == PgExp16Refusal::BadRow && State(f.schema) == st, "pg/bad-row-level-101-refused-unchanged", u.err);
    }
    // Duplicate id (injected after the DB read; the PK makes it impossible in the table itself).
    {
        Fx f = NewFx("dup");
        AddChar(f, "a", 1, 0);
        AddChar(f, "b", 2, 0);
        const std::string st = State(f.schema);
        exp16_testing::SetRowsHook([](std::vector<Exp16Migration::Row>& r) { if (!r.empty()) r.push_back(r.front()); });
        Up u = Upgrade(f);
        exp16_testing::SetRowsHook(nullptr);
        Check(!u.ok && u.rep.why == PgExp16Refusal::DuplicateId && State(f.schema) == st, "pg/duplicate-id-refused-unchanged", u.err);
    }
    // data_version at INT64_MAX cannot be bumped.
    {
        Fx f = NewFx("dvmax");
        AddChar(f, "dv", 1, 0, (std::numeric_limits<int64_t>::max)());
        const std::string st = State(f.schema);
        Up u = Upgrade(f);
        Check(!u.ok && u.rep.why == PgExp16Refusal::DataVersionOverflow && State(f.schema) == st, "pg/data-version-overflow-refused-unchanged", u.err);
    }
    // Curve not approved (tampered after the builders).
    {
        Fx f = NewFx("curve");
        AddChar(f, "c", 1, 0);
        const std::string st = State(f.schema);
        exp16_testing::SetCurveHook([](EPR::Curve&, EPR::Curve& n) { n = EPR::BuildCubicThresholdCurve(999); });
        Up u = Upgrade(f);
        exp16_testing::SetCurveHook(nullptr);
        Check(!u.ok && u.rep.why == PgExp16Refusal::CurveNotApproved && State(f.schema) == st, "pg/unapproved-curve-refused-unchanged", u.err);
    }
    // Active lease refuses; an expired lease does not (control).
    {
        Fx f = NewFx("lease");
        const int64_t id = AddChar(f, "leased", 3, 5);
        f.c->Run("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (" + std::to_string(id) +
                 ", 1, 1, 1, (extract(epoch from clock_timestamp()) * 1000)::bigint + 600000)");
        const std::string st = State(f.schema);
        Up u = Upgrade(f);
        Check(!u.ok && u.rep.why == PgExp16Refusal::ActiveLeases && State(f.schema) == st, "pg/active-lease-refused-unchanged", u.err);
        f.c->Run("UPDATE character_leases SET expires_db_ms = 1");
        Up ok = Upgrade(f);
        Check(ok.ok && ok.rep.rows == 1, "pg/expired-lease-control-upgrades", ok.err);
    }
    // Preconditions: backup confirmation, exclusive deploy session, identity, cluster/db/schema binding.
    {
        Fx f = NewFx("pre");
        Fx other = NewFx("preo");
        AddChar(f, "p", 1, 0);
        const std::string st = State(f.schema), sto = State(other.schema);
        Up nb = Upgrade(f, false);
        Check(!nb.ok && nb.rep.why == PgExp16Refusal::BackupNotConfirmed && State(f.schema) == st, "pg/no-backup-confirmation-refused", nb.err);
        Up sh = Upgrade(f, true, deploy::LockMode::Shared);
        Check(!sh.ok && sh.rep.why == PgExp16Refusal::DeployLockNotHeld && State(f.schema) == st, "pg/shared-deploy-session-refused", sh.err);
        const DbIdentity wrong = DbIdentity::Exact(f.id + "x"), legacy = DbIdentity::Legacy();
        Up wid = Upgrade(f, true, deploy::LockMode::Exclusive, &wrong);
        Check(!wid.ok && wid.rep.why == PgExp16Refusal::IdentityMismatch && State(f.schema) == st, "pg/wrong-identity-refused", wid.err);
        Up lid = Upgrade(f, true, deploy::LockMode::Exclusive, &legacy);
        Check(!lid.ok && lid.rep.why == PgExp16Refusal::IdentityMismatch && State(f.schema) == st, "pg/legacy-target-on-identified-db-refused", lid.err);
        // Binding negatives (C2 pattern): mixed search_path, another schema, a plain connection without the timeouts.
        std::string e;
        auto mixed = pg::Conn::Open(BuildConninfo(TargetFor(f.schema, DbIdentity::Exact(f.id))) , e);
        if (mixed) mixed->Run("SET search_path = " + f.schema + ", public");
        Up mx = mixed ? Upgrade(f, true, deploy::LockMode::Exclusive, nullptr, mixed.get()) : Up{};
        Check(mixed && !mx.ok && mx.rep.why == PgExp16Refusal::Binding && State(f.schema) == st, "pg/mixed-search-path-refused", mx.err);
        auto wrongSchema = pg::Conn::Open(BuildConninfo(TargetFor(other.schema, DbIdentity::Exact(other.id))), e);
        Up ws = wrongSchema ? Upgrade(f, true, deploy::LockMode::Exclusive, nullptr, wrongSchema.get()) : Up{};
        Check(wrongSchema && !ws.ok && ws.rep.why == PgExp16Refusal::Binding && State(f.schema) == st && State(other.schema) == sto,
              "pg/other-schema-connection-refused-both-unchanged", ws.err);
        auto plain = pg::Conn::Open(Info(f.schema), e);
        Up pl = plain ? Upgrade(f, true, deploy::LockMode::Exclusive, nullptr, plain.get()) : Up{};
        Check(plain && !pl.ok && pl.rep.why == PgExp16Refusal::Binding && State(f.schema) == st, "pg/unbound-plain-connection-refused", pl.err);
    }
    // world_kills v16 CHECK: negative table (NULL / negative / out of range / bad marker) and positive controls.
    {
        Fx f = NewFx("wk");
        Up u = Upgrade(f);
        Check(u.ok, "pg/wk-fixture-upgraded", u.err);
        struct Case { const char* name; const char* vals; bool ok; };
        // (legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after)
        const Case cases[] = {
            {"ctl-legacy-all-null", "1, NULL, NULL, NULL, NULL, NULL, NULL", true},
            {"ctl-v16-all-set", "0, 1000, 9223372036854775807, 0, 1, 4294967295, 0", true},
            {"v16-level-null", "0, NULL, 1, 1, 0, 1, 1", false},
            {"v16-exp-null", "0, 1, NULL, 1, 0, 1, 1", false},
            {"v16-applied-null", "0, 1, 1, NULL, 0, 1, 1", false},
            {"v16-capped-null", "0, 1, 1, 1, NULL, 1, 1", false},
            {"v16-gold-null", "0, 1, 1, 1, 0, NULL, 1", false},
            {"v16-dv-null", "0, 1, 1, 1, 0, 1, NULL", false},
            {"v16-all-null", "0, NULL, NULL, NULL, NULL, NULL, NULL", false},
            {"v16-level-0", "0, 0, 1, 1, 0, 1, 1", false},
            {"v16-level-1001", "0, 1001, 1, 1, 0, 1, 1", false},
            {"v16-exp-neg", "0, 1, -1, 1, 0, 1, 1", false},
            {"v16-applied-neg", "0, 1, 1, -1, 0, 1, 1", false},
            {"v16-capped-2", "0, 1, 1, 1, 2, 1, 1", false},
            {"v16-gold-neg", "0, 1, 1, 1, 0, -1, 1", false},
            {"v16-gold-over-u32", "0, 1, 1, 1, 0, 4294967296, 1", false},
            {"v16-dv-neg", "0, 1, 1, 1, 0, 1, -1", false},
            {"legacy-with-level", "1, 1, NULL, NULL, NULL, NULL, NULL", false},
            {"legacy-with-dv", "1, NULL, NULL, NULL, NULL, NULL, 0", false},
            {"marker-2", "2, NULL, NULL, NULL, NULL, NULL, NULL", false},
            {"marker-null", "NULL, NULL, NULL, NULL, NULL, NULL, NULL", false},
        };
        bool all = true;
        std::string det;
        int entity = 100;
        for (const Case& k : cases) {
            ++entity;
            const bool ins = f.c->Run("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq,"
                                      " legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after) VALUES (1, " +
                                      std::to_string(entity) + ", 1, 1, " + std::to_string(entity) + ", 1, 1, " + k.vals + ")");
            if (ins != k.ok) { all = false; det += std::string(" ") + k.name; }
        }
        Check(all, "pg/world-kills-after-check-table", det.empty() ? "21 cases" : det);
    }
    // Lost COMMIT acknowledgement: committed -> re-probe says Committed; never committed -> NotCommitted (unchanged);
    // undecidable -> UnknownCommit with recovery guidance, and a re-run then refuses with WrongVersion.
    {
        Fx a = NewFx("ackc");
        AddChar(a, "a", 2, 3);
        exp16_testing::SetFault(Fault::CommitAckLost);
        Up ua = Upgrade(a);
        const int hitA = exp16_testing::FaultHits();
        exp16_testing::SetFault(Fault::None);
        Check(hitA > 0 && ua.ok && ua.rep.outcome == PgExp16Outcome::Committed && ua.rep.committedByReprobe &&
                  Q1(*a.c, "SELECT version FROM mmo_schema_version") == "16",
              "pg/commit-ack-lost-reprobe-committed", ua.err);
        Fx b = NewFx("ackn");
        AddChar(b, "b", 2, 3);
        const std::string stb = State(b.schema);
        exp16_testing::SetFault(Fault::CommitLostNoCommit);
        Up ub = Upgrade(b);
        const int hitB = exp16_testing::FaultHits();
        exp16_testing::SetFault(Fault::None);
        Check(hitB > 0 && !ub.ok && ub.rep.outcome == PgExp16Outcome::NotCommitted &&
                  ub.err.find("re-probe found version 15") != std::string::npos && State(b.schema) == stb,
              "pg/commit-lost-reprobe-not-committed", ub.err);
        Up ubc = Upgrade(b);  // positive control: the same fixture upgrades without the seam
        Check(ubc.ok && ubc.rep.outcome == PgExp16Outcome::Committed && !ubc.rep.committedByReprobe && ubc.rep.rows == 1 &&
                  Q1(*b.c, "SELECT version FROM mmo_schema_version") == "16",
              "pg/commit-lost-control-upgrades", ubc.err);
        Fx c = NewFx("acku");
        AddChar(c, "c", 2, 3);
        exp16_testing::SetFault(Fault::CommitLostNoProbe);
        Up uc = Upgrade(c);
        const int hitC = exp16_testing::FaultHits();
        exp16_testing::SetFault(Fault::None);
        Check(hitC > 0 && !uc.ok && uc.rep.why == PgExp16Refusal::UnknownCommit && uc.rep.outcome == PgExp16Outcome::Unknown &&
                  uc.err.find("Do NOT assume") != std::string::npos,
              "pg/commit-unknown-reported-with-guidance", uc.err);
        Up again = Upgrade(c);
        Check(!again.ok && again.rep.why == PgExp16Refusal::WrongVersion && Q1(*c.c, "SELECT version FROM mmo_schema_version") == "16",
              "pg/commit-unknown-rerun-refuses-wrong-version", again.err);
        // positive control for the ack-lost seam: an unfaulted upgrade commits without needing the re-probe
        Fx d = NewFx("ackok");
        AddChar(d, "d", 2, 3);
        Up ud = Upgrade(d);
        Check(ud.ok && ud.rep.outcome == PgExp16Outcome::Committed && !ud.rep.committedByReprobe &&
                  Q1(*d.c, "SELECT version FROM mmo_schema_version") == "16",
              "pg/commit-seam-control-plain-commit", ud.err);
    }
    // Transfer tickets in flight refuse (claimed; issued and unexpired); an expired issued ticket does not (control).
    {
        Fx f = NewFx("tick");
        const int64_t ch = AddChar(f, "t", 2, 1);
        auto ticket = [&](int n, int state, const std::string& expires, const std::string& extra) {
            return f.c->Run("INSERT INTO transfer_tickets(transfer_id, character_id, account_id, op_id, fingerprint, source_node,"
                            " source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash,"
                            " issued_db_ms, expires_db_ms, state, claimed_db_ms, finalize_by_db_ms) VALUES (decode(lpad('" +
                            std::to_string(n) + "', 32, '0'), 'hex'), " + std::to_string(ch) + ", 1, 1, 1, 1, 1, 1, 1, 1, 1, 0,"
                            " decode(lpad('" + std::to_string(n) + "', 64, '0'), 'hex'), 1, " + expires + ", " + std::to_string(state) +
                            extra + ")");
        };
        const std::string now = "(extract(epoch from clock_timestamp()) * 1000)::bigint";
        Check(ticket(1, 0, now + " + 600000", ", 0, 0"), "pg/tick-fixture-issued");
        const std::string st = State(f.schema);
        Up u = Upgrade(f);
        Check(!u.ok && u.rep.why == PgExp16Refusal::TransfersInFlight && State(f.schema) == st, "pg/issued-unexpired-ticket-refused-unchanged", u.err);
        f.c->Run("DELETE FROM transfer_tickets");
        Check(ticket(2, 1, "1", ", 5, " + now + " + 30000"), "pg/tick-fixture-claimed");
        const std::string st2 = State(f.schema);
        Up c = Upgrade(f);
        Check(!c.ok && c.rep.why == PgExp16Refusal::TransfersInFlight && State(f.schema) == st2, "pg/claimed-ticket-refused-unchanged", c.err);
        f.c->Run("DELETE FROM transfer_tickets");
        ticket(3, 0, "1", ", 0, 0");
        Up ok = Upgrade(f);
        Check(ok.ok && ok.rep.rows == 1, "pg/expired-issued-ticket-control-upgrades", ok.err);
    }
    // Session-S fail-closed on the caller-supplied connection (OnConn): an uncertain acquire or unlock poisons the
    // connection, S is free afterwards, a known COMMIT stays Committed (CommittedCleanupFailed), refusals unchanged.
    {
        // R-25: S is ONE key for the whole database, and other test processes take it (shared or exclusive) in
        // parallel, so a try-lock from here says nothing about THIS upgrade. Check instead that the upgrade's own
        // backend (pid recorded before the upgrade) no longer holds S in any mode; a poisoned connection's backend
        // exits asynchronously after the disconnect, so poll for up to 5 s.
        auto sFree = [](int pid) {
            const int64_t k = pg::kSchemaSerializerKey;
            const std::string q = "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND database = "
                                  "(SELECT oid FROM pg_database WHERE datname = current_database()) AND objsubid = 1 AND "
                                  "((classid::int8 << 32) | objid::int8) = " + std::to_string(k) + " AND pid = " + std::to_string(pid);
            for (int i = 0; i < 250; ++i) {
                if (pid > 0 && Q1(*g_admin, q) == "0") {
                    // Diagnostic only: report when S is nevertheless held by ANOTHER backend (the pre-R-25 check
                    // failed exactly in that case).
                    const std::string others = Q1(*g_admin, "SELECT coalesce(string_agg(l.pid::text || ':' || l.mode || ':' || "
                                                            "coalesce(a.application_name, ''), ','), '') FROM pg_locks l LEFT JOIN "
                                                            "pg_stat_activity a USING (pid) WHERE l.locktype = 'advisory' AND l.objsubid = 1 AND "
                                                            "((l.classid::int8 << 32) | l.objid::int8) = " + std::to_string(k) + " AND l.granted");
                    if (!others.empty()) std::printf("  info: S free of pid %d; held by other backends: %s\n", pid, others.c_str());
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            return false;
        };
        std::string e;
        Fx a = NewFx("unlk");
        AddChar(a, "a", 3, 2);
        auto ca = pg::Conn::Open(BuildConninfo(TargetFor(a.schema, DbIdentity::Exact(a.id))), e);
        const int pidA = ca ? ca->BackendPid() : 0;
        exp16_testing::SetFault(Fault::SessionSUnlockFails);
        Up ua = ca ? Upgrade(a, true, deploy::LockMode::Exclusive, nullptr, ca.get()) : Up{};
        const int hitA = exp16_testing::FaultHits();
        exp16_testing::SetFault(Fault::None);
        Check(hitA > 0 && ua.ok && ua.rep.outcome == PgExp16Outcome::Committed && ua.rep.why == PgExp16Refusal::CommittedCleanupFailed &&
                  ua.rep.connectionPoisoned && ca && ca->Poisoned() && !ca->Healthy() &&
                  Q1(*g_admin, "SELECT version FROM " + a.schema + ".mmo_schema_version") == "16" && sFree(pidA),
              "pg/onconn-unlock-fails-after-commit-committed-cleanup-failed-poisoned", ua.err);
        Fx b = NewFx("unlkr");
        AddChar(b, "b", 1, 999);  // bad row -> refused after S was taken
        const std::string stb = State(b.schema);
        auto cb = pg::Conn::Open(BuildConninfo(TargetFor(b.schema, DbIdentity::Exact(b.id))), e);
        const int pidB = cb ? cb->BackendPid() : 0;
        exp16_testing::SetFault(Fault::SessionSUnlockFails);
        Up ub = cb ? Upgrade(b, true, deploy::LockMode::Exclusive, nullptr, cb.get()) : Up{};
        const int hitB = exp16_testing::FaultHits();
        exp16_testing::SetFault(Fault::None);
        Check(hitB > 0 && !ub.ok && ub.rep.why == PgExp16Refusal::BadRow && cb && cb->Poisoned() && State(b.schema) == stb && sFree(pidB),
              "pg/onconn-unlock-fails-on-early-exit-poisoned-unchanged", ub.err);
        Fx c = NewFx("acqu");
        AddChar(c, "c", 1, 0);
        const std::string stc = State(c.schema);
        auto cc = pg::Conn::Open(BuildConninfo(TargetFor(c.schema, DbIdentity::Exact(c.id))), e);
        const int pidC = cc ? cc->BackendPid() : 0;
        exp16_testing::SetFault(Fault::SessionSAcquireUncertain);
        Up uc = cc ? Upgrade(c, true, deploy::LockMode::Exclusive, nullptr, cc.get()) : Up{};
        const int hitC = exp16_testing::FaultHits();
        exp16_testing::SetFault(Fault::None);
        Check(hitC > 0 && !uc.ok && uc.rep.why == PgExp16Refusal::Io && uc.rep.connectionPoisoned && cc && cc->Poisoned() &&
                  State(c.schema) == stc && sFree(pidC),
              "pg/onconn-acquire-uncertain-poisoned-unchanged", uc.err);
        // positive control: the same fixture on a fresh caller connection, no seam -> committed, clean release
        auto cc2 = pg::Conn::Open(BuildConninfo(TargetFor(c.schema, DbIdentity::Exact(c.id))), e);
        const int pidC2 = cc2 ? cc2->BackendPid() : 0;
        Up uc2 = cc2 ? Upgrade(c, true, deploy::LockMode::Exclusive, nullptr, cc2.get()) : Up{};
        Check(uc2.ok && uc2.rep.why == PgExp16Refusal::None && !uc2.rep.connectionPoisoned && cc2 && cc2->Healthy() && sFree(pidC2),
              "pg/onconn-seam-control-commits-clean", uc2.err);
    }
    // Blocked commit vs re-probe (concurrency): while the upgrade holds S exclusive with its transaction still open
    // (before COMMIT), a re-probe on another connection must WAIT for S and then judge on a snapshot taken after
    // the commit -> Committed (never NotCommitted from a pre-commit snapshot). Control: a re-probe with no upgrade
    // in flight on a v15 schema -> NotCommitted.
    {
        Fx f = NewFx("blk");
        AddChar(f, "b", 4, 7);
        const PgTarget t = TargetFor(f.schema, DbIdentity::Exact(f.id));
        deploy::LockStatus ls;
        std::string e;
        auto session = DeploymentSession::Acquire(t, deploy::LockMode::Exclusive, ls, e);
        std::string ctlDetail;
        const PgExp16Outcome ctl = session ? exp16_testing::RunReprobe(*session, ctlDetail) : PgExp16Outcome::Unknown;
        Check(ctl == PgExp16Outcome::NotCommitted, "pg/reprobe-control-v15-not-committed", ctlDetail);
        PgExp16Outcome seen = PgExp16Outcome::Unknown;
        std::string seenDetail;
        std::thread prober;
        auto started = std::chrono::steady_clock::now();
        exp16_testing::SetBeforeCommitHook([&] {
            prober = std::thread([&] { seen = exp16_testing::RunReprobe(*session, seenDetail); });
            std::this_thread::sleep_for(std::chrono::milliseconds(800));  // the prober is now waiting on S
        });
        PgExp16Report rep;
        const bool ok = session && UpgradePgSchemaExplicit(*session, 16, true, rep, e);
        exp16_testing::SetBeforeCommitHook(nullptr);
        if (prober.joinable()) prober.join();
        const auto waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        Check(ok && seen == PgExp16Outcome::Committed && waitedMs >= 800, "pg/blocked-commit-reprobe-waits-then-committed",
              std::string(ToString(seen)) + " " + seenDetail + " " + e);
    }
    // Fault injection at every stage rolls back completely; the control run then succeeds.
    {
        Fx f = NewFx("fault");
        for (int i = 0; i < 7; ++i) AddChar(f, "f" + std::to_string(i), 1 + i, i);
        f.c->Run("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq) VALUES (1, 1, 1, 1, 1, 1, 1)");
        const std::string st = State(f.schema);
        exp16_testing::SetChunkRows(3);
        const struct { Fault fault; const char* marker; } faults[] = {
            {Fault::AfterDdl, "fault AfterDdl"}, {Fault::AfterFirstChunk, "fault AfterFirstChunk"},
            {Fault::AfterAudit, "fault AfterAudit"}, {Fault::AfterProfile, "fault AfterProfile"},
            {Fault::AfterFinalize, "fault AfterFinalize"}, {Fault::AfterVersion, "fault AfterVersion"}};
        bool all = true;
        std::string det;
        for (const auto& x : faults) {
            exp16_testing::SetFault(x.fault);
            Up u = Upgrade(f);
            const int hits = exp16_testing::FaultHits();  // the exact fault point was reached (not an earlier failure)
            if (hits != 1 || u.ok || u.rep.why != PgExp16Refusal::Io || u.err.find(x.marker) == std::string::npos ||
                State(f.schema) != st || !f.c->Idle()) { all = false; det += " fault" + std::to_string(int(x.fault)) + "(hits=" + std::to_string(hits) + ")"; }
        }
        exp16_testing::SetFault(Fault::None);
        Check(all, "pg/fault-injection-every-stage-rolls-back", det);
        Up ok = Upgrade(f);
        exp16_testing::SetChunkRows(0);
        Check(ok.ok && ok.rep.rows == 7 && Q1(*f.c, "SELECT count(*) FROM mmo_exp16_migration") == "7", "pg/fault-control-chunked-upgrade-succeeds", ok.err);
    }
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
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
        for (const char* n : {"pg/fresh-v16-catalog-equals-upgraded", "pg/v15-gate-*", "pg/bad-row-*", "pg/duplicate-id-*",
                              "pg/data-version-*", "pg/active-lease-*", "pg/binding-negatives-*", "pg/world-kills-after-check-table",
                              "pg/commit-ack-lost-*", "pg/commit-unknown-*", "pg/commit-lost-*", "pg/commit-seam-control-plain-commit",
                              "pg/onconn-seam-control-commits-clean", "pg/reprobe-control-v15-not-committed",
                              "pg/blocked-commit-reprobe-waits-then-committed", "pg/fault-injection-*",
                              "pg/issued-unexpired-ticket-refused-unchanged", "pg/claimed-ticket-refused-unchanged",
                              "pg/expired-issued-ticket-control-upgrades",
                              "pg/onconn-unlock-fails-after-commit-committed-cleanup-failed-poisoned",
                              "pg/onconn-unlock-fails-on-early-exit-poisoned-unchanged", "pg/onconn-acquire-uncertain-poisoned-unchanged"})
            std::printf("NOT TESTED: %s (MMO_PG_CONNINFO not set)\n", n);
        std::printf("exp16_pg_upgrade_tests: %d passed, %d failed; PG cases SKIPPED (MMO_PG_CONNINFO not set)\n", g_pass, g_fail);
        return g_fail ? 1 : 77;
    }
    std::string e;
    g_admin = pg::Conn::Open(g_base, e);
    if (!g_admin) { std::printf("FAIL: cannot connect\n"); return 1; }
    TestFreshEqualsUpgraded();
    TestRefusals();
    int dropped = 0;
    for (const auto& s : g_schemas)
        if (g_admin->Run("DROP SCHEMA IF EXISTS " + s + " CASCADE")) ++dropped;
    const std::string left = Q1(*g_admin, "SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'mmo_test_exp16_" + std::to_string(MMO_GETPID()) + "_%'");
    Check(dropped == int(g_schemas.size()) && left == "0", "pg/cleanup-own-schemas-dropped", left);
    std::printf("exp16_pg_upgrade_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
