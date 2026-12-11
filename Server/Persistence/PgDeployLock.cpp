// PostgreSQL half of the deployment lock (see DeployLock.h). Raw libpq on purpose: pg::Conn may Reset() (reconnect),
// and a reconnected session would silently not hold the advisory lock. This session is never reconnected.
#include "DeployLock.h"
#include "PgConn.h"

#include <libpq-fe.h>

#include <cstdlib>

namespace mmo::deploy {

namespace {
struct ResultGuard {
    PGresult* r;
    ~ResultGuard() { if (r) PQclear(r); }
};

// One-row, one-column text query with a single int8 parameter. Returns false on any failure.
bool QueryOne(PGconn* c, const char* sql, int64_t key, std::string& out)
{
    const std::string k = std::to_string(key);
    const char* vals[1] = {k.c_str()};
    ResultGuard g{PQexecParams(c, sql, 1, nullptr, vals, nullptr, nullptr, 0)};
    if (!g.r || PQresultStatus(g.r) != PGRES_TUPLES_OK || PQntuples(g.r) != 1 || PQnfields(g.r) < 1) return false;
    out = PQgetvalue(g.r, 0, 0);
    return true;
}
} // namespace

std::unique_ptr<PgDeployLock> PgDeployLock::Acquire(const std::string& conninfo, const std::string& dbInstanceId,
                                                    LockMode mode, LockStatus& status, std::string& error)
{
    error.clear();
    std::string bounded;
    if (!pg::PrepareBoundedConninfo(conninfo, bounded, error)) { status = LockStatus::Error; return nullptr; }
    PGconn* c = PQconnectdb(bounded.c_str());
    if (!c || PQstatus(c) != CONNECTION_OK) {
        if (c) PQfinish(c);
        status = LockStatus::Error;
        error = "deployment lock: cannot connect to PostgreSQL";
        return nullptr;
    }
    const int64_t key = PgDeployLockKey(dbInstanceId);
    std::string got;
    const char* sql = mode == LockMode::Exclusive ? "SELECT pg_try_advisory_lock($1::int8)"
                                                  : "SELECT pg_try_advisory_lock_shared($1::int8)";
    if (!QueryOne(c, sql, key, got)) {
        PQfinish(c);
        status = LockStatus::Error;
        error = "deployment lock: advisory lock query failed";
        return nullptr;
    }
    if (got != "t") {
        PQfinish(c);
        status = LockStatus::Busy;
        error = "deployment lock busy";
        return nullptr;
    }
    std::unique_ptr<PgDeployLock> lock(new PgDeployLock(c, mode, key, PQbackendPID(c)));
    // Verify the grant is visible on THIS backend (catches a transaction-mode pooler between us and the server).
    if (!lock->CheckHealthy(error)) {
        status = LockStatus::Error;
        return nullptr;  // destructor closes the session, which releases any lock it held
    }
    status = LockStatus::Acquired;
    return lock;
}

bool PgDeployLock::CheckHealthy(std::string& error)
{
    if (lost_) { error = "deployment lock ownership lost"; return false; }
    PGconn* c = static_cast<PGconn*>(conn_);
    std::string got;
    // bigint advisory locks appear in pg_locks as classid = high 32 bits, objid = low 32 bits, objsubid = 1.
    const char* sql =
        "SELECT pg_backend_pid()::text || ':' || EXISTS (SELECT 1 FROM pg_locks WHERE locktype = 'advisory' "
        "AND pid = pg_backend_pid() AND granted AND objsubid = 1 "
        "AND classid::int8 = (($1::int8 >> 32) & 4294967295) AND objid::int8 = ($1::int8 & 4294967295) "
        "AND mode = $2)::text";
    const std::string k = std::to_string(key_);
    const char* vals[2] = {k.c_str(), mode_ == LockMode::Exclusive ? "ExclusiveLock" : "ShareLock"};
    bool ok = false;
    if (PQstatus(c) == CONNECTION_OK) {
        ResultGuard g{PQexecParams(c, sql, 2, nullptr, vals, nullptr, nullptr, 0)};
        if (g.r && PQresultStatus(g.r) == PGRES_TUPLES_OK && PQntuples(g.r) == 1) {
            got = PQgetvalue(g.r, 0, 0);
            ok = got == std::to_string(pid_) + ":true";
        }
    }
    if (!ok) {
        lost_ = true;  // fail closed, permanently; never reconnect
        error = "deployment lock ownership lost";
    }
    return ok;
}

bool PgDeployLock::ServerBinding(std::string& db, std::string& addr, int& port)
{
    PGconn* c = static_cast<PGconn*>(conn_);
    if (lost_ || PQstatus(c) != CONNECTION_OK) return false;
    ResultGuard g{PQexec(c, "SELECT current_database(), coalesce(host(inet_server_addr()), 'unix'), "
                            "coalesce(inet_server_port(), 0)")};
    if (!g.r || PQresultStatus(g.r) != PGRES_TUPLES_OK || PQntuples(g.r) != 1) return false;
    db = PQgetvalue(g.r, 0, 0);
    addr = PQgetvalue(g.r, 0, 1);
    port = std::atoi(PQgetvalue(g.r, 0, 2));
    return true;
}

PgDeployLock::~PgDeployLock()
{
    PGconn* c = static_cast<PGconn*>(conn_);
    if (!lost_ && PQstatus(c) == CONNECTION_OK) {
        std::string ignored;
        QueryOne(c, mode_ == LockMode::Exclusive ? "SELECT pg_advisory_unlock($1::int8)::text"
                                                 : "SELECT pg_advisory_unlock_shared($1::int8)::text",
                 key_, ignored);
    }
    PQfinish(c);  // ending the session releases every session-level advisory lock regardless
}

} // namespace mmo::deploy
