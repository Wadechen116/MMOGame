// Schema16 step F: PG end-to-end case for mmo_exp16_upgrade (RunExp16UpgradeCli), GATED: skips with 77 (NOT TESTED)
// unless BOTH are set:
//   MMO_EXP16_CLI_PG_TARGET  - a PgTarget spec ("host=.. port=.. dbname=.. schema=.. [user=..] [identity=..]") of a
//                              DISPOSABLE fixture schema at version 15, no active leases, no transfers in flight,
//                              no server holding its deployment lock. THIS RUN UPGRADES IT TO 16.
//   MMO_EXP16_CLI_PG_BACKUP  - path of a pg_dump-style file (its digest is computed here; content is not inspected).
// It also TAMPERS with the fixture to prove exit 10 needs a genuine v16 (tampered -> 50, and the schema's catalog +
// data fingerprint is unchanged by that refused run), restoring it each time. The six cases match Codex 067's real-PG
// suite: tag-only (v15 relabelled 16, before the upgrade), missing profile, tampered profile, constraint NOT VALID,
// immutability trigger disabled, wrong exp_curve_version default.
// Never point it at a shared / production schema.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "Exp16UpgradeCli.h"
#include "PgCappedOpen.h"
#include "PgConn.h"

#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include <optional>

namespace cli = mmo::tools::exp16cli;

static int g_fail = 0;
static void Check(bool ok, const char* name, const std::string& d = std::string())
{
    std::printf("%s: %s %s\n", ok ? "PASS" : "FAIL", name, ok ? "" : d.c_str());
    if (!ok) ++g_fail;
}

int main()
{
    const char* target = std::getenv("MMO_EXP16_CLI_PG_TARGET");
    const char* backup = std::getenv("MMO_EXP16_CLI_PG_BACKUP");
    if (!target || !*target || !backup || !*backup) {
        std::printf("NOT TESTED: set MMO_EXP16_CLI_PG_TARGET and MMO_EXP16_CLI_PG_BACKUP (disposable v15 fixture)\n");
        return 77;
    }
    mmo::persist::PgTarget t;
    std::string e, sha;
    if (!mmo::persist::ParsePgTarget(target, t, e) || t.schemas.size() != 1) { std::printf("FAIL: bad target: %s\n", e.c_str()); return 1; }
    if (!cli::Sha256File(backup, sha, e)) { std::printf("FAIL: %s\n", e.c_str()); return 1; }
    auto run = [&](std::vector<std::string> a) {
        std::ostringstream o, er;
        const int c = cli::RunExp16UpgradeCli(a, o, er);
        std::printf("  [exit %d] %s", c, o.str().c_str());
        return c;
    };
    std::vector<std::string> base = {"--backend", "pg", "--pg-target", target, "--pg-schema", t.schemas[0],
                                     "--pg-backup", backup, "--pg-backup-sha256", sha};
    Check(run(base) == cli::kExitUsage, "PG-unconfirmed-refused", "");
    std::vector<std::string> bad = base;
    bad[9] = std::string(64, sha[0] == '0' ? '1' : '0');
    bad.push_back("--i-have-stopped-all-servers");
    Check(run(bad) == cli::kExitBackupFailed, "PG-digest-mismatch-refused", "");
    base.push_back("--i-have-stopped-all-servers");

    auto conn = mmo::pg::Conn::Open(mmo::persist::BuildConninfo(t), e);
    Check(conn != nullptr, "PG-fixture-connection", e);
    if (!conn) { std::printf("SUMMARY: %d failed\n", g_fail); return 1; }
    const std::string S = t.schemas[0];
    // R-30 F2: the fixture is SINGLE-USE (this run upgrades it to 16). A rerun (ctest --repeat, a second ctest pass)
    // on the consumed fixture used to report 8 misleading case failures; refuse up front with the real reason instead.
    {
        auto v = conn->Exec("SELECT version FROM " + S + ".mmo_schema_version");
        const bool v15 = v.Ok() && v.Rows() == 1 && !v.IsNull(0, 0) && v.I(0, 0) == 15;
        if (!v15) {
            std::printf("FAIL: fixture precondition: %s.mmo_schema_version is %s, expected 15 (the fixture is single-use: "
                        "recreate a disposable v15 fixture before every run)\n",
                        S.c_str(), v.Ok() && v.Rows() == 1 && !v.IsNull(0, 0) ? v.Text(0, 0).c_str() : conn->LastFailure().c_str());
            return 1;
        }
    }
    // Catalog + data fingerprint of S: relations, constraints (+validated), triggers (+enabled), column defaults,
    // schema version, profile row, audit and character aggregates. A refused run must leave it byte-identical.
    auto fingerprint = [&]() -> std::optional<std::string> {
        const std::string q =
            "SELECT concat_ws('|',"
            " (SELECT string_agg(c.relname || ':' || c.relkind::text, ',' ORDER BY c.relname) FROM pg_class c JOIN pg_namespace n"
            "   ON n.oid = c.relnamespace WHERE n.nspname = $1),"
            " (SELECT string_agg(k.conname || ':' || k.convalidated::text || ':' || pg_get_constraintdef(k.oid), ',' ORDER BY k.conname)"
            "   FROM pg_constraint k JOIN pg_namespace n ON n.oid = k.connamespace WHERE n.nspname = $1),"
            " (SELECT string_agg(g.tgname || ':' || g.tgenabled::text, ',' ORDER BY g.tgname) FROM pg_trigger g JOIN pg_class c ON"
            "   c.oid = g.tgrelid JOIN pg_namespace n ON n.oid = c.relnamespace WHERE n.nspname = $1 AND NOT g.tgisinternal),"
            " (SELECT string_agg(c.relname || '.' || a.attname || '=' || coalesce(pg_get_expr(d.adbin, d.adrelid), '-'), ','"
            "   ORDER BY c.relname, a.attname) FROM pg_attribute a JOIN pg_class c ON c.oid = a.attrelid JOIN pg_namespace n"
            "   ON n.oid = c.relnamespace LEFT JOIN pg_attrdef d ON d.adrelid = a.attrelid AND d.adnum = a.attnum"
            "   WHERE n.nspname = $1 AND c.relkind = 'r' AND a.attnum > 0 AND NOT a.attisdropped))";
        auto r = conn->Exec(std::getenv("MMO_EXP16_CLI_TEST_BAD_FINGERPRINT") ? "SELECT (" : q,
                            {mmo::pg::Param::T(S)});
        if (!r.Ok() || r.Rows() != 1 || r.IsNull(0, 0)) {
            Check(false, "PG-catalog-fingerprint-valid", conn->LastFailure());
            return std::nullopt;
        }
        std::string f = r.Text(0, 0);
        for (const std::string& d : {"SELECT version::text FROM " + S + ".mmo_schema_version",
                                     "SELECT row_to_json(p)::text FROM " + S + ".mmo_exp_profile p",
                                     "SELECT count(*)::text FROM " + S + ".mmo_exp16_migration",
                                     "SELECT count(*) || ':' || coalesce(sum(exp), 0) || ':' || coalesce(sum(level), 0) || ':' ||"
                                     " coalesce(sum(data_version), 0) FROM " + S + ".characters"}) {
            auto x = conn->Exec(d);  // a renamed/missing table is part of the state: record the failure marker
            if (x.Ok() && x.Rows() == 1 && !x.IsNull(0, 0)) f += "|" + x.Text(0, 0);
            else if (!x.Ok() && x.SqlState() == "42P01" &&
                     (d.find(".mmo_exp_profile ") != std::string::npos || d.find(".mmo_exp16_migration") != std::string::npos))
                f += "|-";  // only the two intentionally absent v16 tables may use a missing marker
            else {
                Check(false, "PG-data-fingerprint-valid", conn->LastFailure());
                return std::nullopt;
            }
        }
        return f;
    };
    auto runAll = [&](const std::vector<std::string>& sql) {
        for (const auto& q : sql) if (!conn->Run(q)) { std::printf("  statement failed: %s\n", q.c_str()); return false; }
        return true;
    };
    struct Tamper { std::string name; std::vector<std::string> on, off; };
    auto tamperCase = [&](const Tamper& c, int afterRestore) {
        const bool on = runAll(c.on);
        Check(on, (c.name + "-fixture").c_str(), "");
        if (on && c.name == "PG-tampered-profile-50") {
            auto row = conn->Exec("SELECT new_max_level FROM " + S + ".mmo_exp_profile");
            Check(row.Ok() && row.Rows() == 1 && row.I(0, 0) == 999, "PG-tampered-profile-999-present", conn->LastFailure());
        }
        const auto before = on ? fingerprint() : std::nullopt;
        const int code = on ? run(base) : -1;
        Check(code == cli::kExitNotChanged, c.name.c_str(), std::to_string(code));
        const auto after = fingerprint();
        Check(on && before && after && *after == *before, (c.name + "-schema-unchanged").c_str(), "");
        Check(runAll(c.off), (c.name + "-restored").c_str(), "");
        if (afterRestore >= 0) {
            const int again = run(base);
            Check(again == afterRestore, (c.name + "-then-genuine-10").c_str(), std::to_string(again));
        }
    };
    // (1) Tag only: the v15 fixture relabelled 16 (no v16 objects). Before the upgrade; restored to 15.
    tamperCase({"PG-tag-only-50", {"UPDATE " + S + ".mmo_schema_version SET version = 16"},
                {"UPDATE " + S + ".mmo_schema_version SET version = 15"}}, -1);

    const int first = run(base);
    Check(first == cli::kExitOk, "PG-upgrade-ok", std::to_string(first));
    const int second = run(base);
    Check(second == cli::kExitAlreadyMigrated, "PG-rerun-already-migrated", std::to_string(second));
    const auto genuine = fingerprint();
    Check(genuine.has_value(), "PG-genuine-fingerprint-valid", "");

    std::string def, profileDef;
    {
        auto r = conn->Exec("SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'characters_level_v16'"
                            " AND conrelid = to_regclass($1)", {mmo::pg::Param::T(S + ".characters")});
        if (r.Ok() && r.Rows() == 1) def = r.Text(0, 0);
        Check(!def.empty(), "PG-constraint-definition-read", "");
    }
    {
        auto r = conn->Exec("SELECT pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'mmo_exp_profile_new_max_level_check'"
                            " AND conrelid = to_regclass($1)", {mmo::pg::Param::T(S + ".mmo_exp_profile")});
        if (r.Ok() && r.Rows() == 1) profileDef = r.Text(0, 0);
        Check(!profileDef.empty(), "PG-profile-constraint-definition-read", "");
    }
    const std::string P = S + ".mmo_exp_profile", CH = S + ".characters";
    const Tamper cases[] = {
        {"PG-missing-profile-50", {"ALTER TABLE " + P + " RENAME TO mmo_exp_profile_tampered"},
         {"ALTER TABLE " + S + ".mmo_exp_profile_tampered RENAME TO mmo_exp_profile"}},
        {"PG-tampered-profile-50",
         {"ALTER TABLE " + P + " DISABLE TRIGGER USER", "ALTER TABLE " + P + " DROP CONSTRAINT mmo_exp_profile_new_max_level_check",
          "UPDATE " + P + " SET new_max_level = 999", "ALTER TABLE " + P + " ENABLE TRIGGER USER"},
         {"ALTER TABLE " + P + " DISABLE TRIGGER USER", "UPDATE " + P + " SET new_max_level = 1000",
          "ALTER TABLE " + P + " ADD CONSTRAINT mmo_exp_profile_new_max_level_check " + profileDef, "ALTER TABLE " + P + " ENABLE TRIGGER USER"}},
        {"PG-constraint-not-validated-50",
         {"ALTER TABLE " + CH + " DROP CONSTRAINT characters_level_v16", "ALTER TABLE " + CH + " ADD CONSTRAINT characters_level_v16 " + def + " NOT VALID"},
         {"ALTER TABLE " + CH + " VALIDATE CONSTRAINT characters_level_v16"}},
        {"PG-trigger-disabled-50", {"ALTER TABLE " + P + " DISABLE TRIGGER trg_mmo_exp_profile_immutable"},
         {"ALTER TABLE " + P + " ENABLE TRIGGER trg_mmo_exp_profile_immutable"}},
        {"PG-wrong-default-50", {"ALTER TABLE " + CH + " ALTER COLUMN exp_curve_version SET DEFAULT 15"},
         {"ALTER TABLE " + CH + " ALTER COLUMN exp_curve_version SET DEFAULT 16"}}};
    for (const auto& c : cases) {
        if (c.name == "PG-constraint-not-validated-50" && def.empty()) continue;
        tamperCase(c, cli::kExitAlreadyMigrated);
        const auto restored = fingerprint();
        Check(genuine && restored && *restored == *genuine, (c.name + "-restore-equals-genuine").c_str(), "");
    }
    std::printf("SUMMARY: %d failed\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
