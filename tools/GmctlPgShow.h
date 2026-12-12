#pragma once
// gmctl `show` on PostgreSQL: GENUINELY read-only (shared by tools/gmctl.cpp and pg_gm_store_tests).
// Plain libpq session (Conn::Open only issues session SETs), BEGIN ... READ ONLY, to_regclass existence checks and
// plain SELECTs, ROLLBACK. Never ApplyPgSchema, never DDL, never DML: an empty or old schema stays exactly as it is.
#include "GameStore.h"
#include "PgConn.h"

#include <cstdint>
#include <string>

namespace mmo::gmctl {

enum class ShowStatus { Ok, NotProvisioned, BadVersion, Error };

// conninfo: already bounded (pg::PrepareBoundedConninfo), no password. level: 0 when the account has no grant.
inline ShowStatus ReadGmLevelPgReadOnly(const std::string& conninfo, int64_t account, int& level, std::string& error)
{
    level = 0;
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) { error = "cannot connect: " + error; return ShowStatus::Error; }
    if (!c->Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { error = "read failed"; return ShowStatus::Error; }
    auto fail = [&](ShowStatus st, const char* why) { c->Run("ROLLBACK"); error = why; return st; };
    auto t = c->Exec("SELECT (to_regclass('gm_extension') IS NOT NULL AND to_regclass('gm_accounts') IS NOT NULL)::int");
    if (!t.Ok() || t.Rows() != 1) return fail(ShowStatus::Error, "read failed");
    if (t.I(0, 0) != 1) return fail(ShowStatus::NotProvisioned, "GM extension not provisioned (run gmctl provision)");
    auto v = c->Exec("SELECT version FROM gm_extension WHERE id = 1");
    if (!v.Ok() || v.Rows() != 1 || v.I(0, 0) != persist::kGmExtensionVersion)
        return fail(ShowStatus::BadVersion, "unsupported GM extension version");
    auto q = c->Exec("SELECT gm_level FROM gm_accounts WHERE account_id = $1", {pg::Param::I(account)});
    if (!q.Ok() || q.Rows() > 1) return fail(ShowStatus::Error, "read failed");
    const int64_t l = q.Rows() == 1 ? q.I(0, 0) : 0;
    c->Run("ROLLBACK");  // read-only transaction: nothing to commit
    level = (l >= 1 && l <= persist::kMaxGmLevel) ? int(l) : 0;
    return ShowStatus::Ok;
}

}  // namespace mmo::gmctl
