#include "PgConn.h"
#include "OwnershipLatch.h"
#include "DeployLock.h"

#include <libpq-fe.h>

#include <atomic>
#include <mutex>
#include <cstdlib>
#include <cctype>

namespace mmo::pg {

namespace {
std::atomic<bool> g_fenceDisabled{false};
std::atomic<int64_t> g_connects{0};
}  // namespace

bool FenceAdmits(const CapFence* f, const CapExpect* expected, int minVersion, int maxVersion, std::string& why)
{
    if (!f) { why = "connection without a cap fence"; return false; }
    if (f->legacy != f->id.empty() || f->schema.empty() || f->minVersion < 1 || f->minVersion > f->maxVersion ||
        f->deployKey != deploy::PgDeployLockKey(f->legacy ? std::string("legacy") : f->id)) {
        why = "malformed cap fence";
        return false;
    }
    if (f->minVersion < minVersion || f->maxVersion > maxVersion) {
        why = "cap fence version range not admitted";
        return false;
    }
    if (expected && (f->legacy != expected->legacy || f->id != expected->id || f->schema != expected->schema)) {
        why = "cap fence does not match the expected deployment (identity/schema)";
        return false;
    }
    return true;
}

namespace testing {
void SetDeployKeyFenceDisabled(bool off) { g_fenceDisabled = off; }
bool DeployKeyFenceDisabled() { return g_fenceDisabled; }
int64_t ConnectAttempts() { return g_connects; }
namespace { std::atomic<bool> g_uncappedProfileOpen{false}; }
void SetUncappedProfileOpenAllowed(bool on) { g_uncappedProfileOpen = on; }
bool UncappedProfileOpenAllowed() { return g_uncappedProfileOpen; }
}  // namespace testing

bool PrepareBoundedConninfo(const std::string& target, std::string& bounded, std::string& error)
{
    bounded.clear();
    error.clear();
    std::string lowered;
    lowered.reserve(target.size());
    for (unsigned char c : target) lowered += static_cast<char>(std::tolower(c));
    if (target.find('\0') != std::string::npos || target.find("://") != std::string::npos ||
        lowered.find("password") != std::string::npos) {
        error = "PostgreSQL configuration must omit credentials and URI forms";
        return false;
    }
    try {
        char* detail = nullptr;
        std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> parsed(
            PQconninfoParse(target.c_str(), &detail), &PQconninfoFree);
        if (detail) PQfreemem(detail);  // Raw libpq diagnostics may contain input: never propagate them.
        if (!parsed) {
            error = "invalid PostgreSQL connection configuration";
            return false;
        }
        const auto quote = [](const std::string& value) {
            std::string out = "'";
            for (char c : value) {
                if (c == '\\' || c == '\'') out.push_back('\\');
                out.push_back(c);
            }
            out.push_back('\'');
            return out;
        };
        std::string normalized, startupOptions;
        for (const PQconninfoOption* p = parsed.get(); p->keyword; ++p) {
            if (!p->val) continue;
            const std::string key = p->keyword;
            if (key == "connect_timeout") continue;  // Fixed bound overrides explicit or environmental values.
            if (key == "options") { startupOptions = p->val; continue; }
            if (key == "password") {
                error = "PostgreSQL configuration must omit credentials and URI forms";
                return false;
            }
            normalized += key + "=" + quote(p->val) + " ";
        }
        // Two separators ensure the fixed switches are distinct even when the
        // preceding options value ends with an escaped whitespace/backslash.
        // Existing search_path and all other decoded startup settings survive.
        startupOptions += "  -cstatement_timeout=5000 -clock_timeout=3000";
        normalized += "connect_timeout='5' options=" + quote(startupOptions);
        bounded = std::move(normalized);
        return true;
    } catch (...) {
        bounded.clear();
        error = "cannot prepare PostgreSQL connection configuration";
        return false;
    }
}

Result::~Result() { if (r_) PQclear(r_); }

bool Result::Ok() const
{
    if (!r_) return false;
    auto s = PQresultStatus(r_);
    return s == PGRES_COMMAND_OK || s == PGRES_TUPLES_OK;
}

std::string Result::SqlState() const
{
    if (!r_) return "";
    const char* s = PQresultErrorField(r_, PG_DIAG_SQLSTATE);
    return s ? s : "";
}

std::string Result::Constraint() const
{
    if (!r_) return "";
    const char* s = PQresultErrorField(r_, PG_DIAG_CONSTRAINT_NAME);
    return s ? s : "";
}

int Result::Rows() const { return r_ ? PQntuples(r_) : 0; }

int64_t Result::Affected() const
{
    if (!r_) return 0;
    const char* s = PQcmdTuples(r_);
    return (s && *s) ? std::strtoll(s, nullptr, 10) : 0;
}

bool Result::IsNull(int row, int col) const { return PQgetisnull(r_, row, col) != 0; }
int64_t Result::I(int row, int col) const { return std::strtoll(PQgetvalue(r_, row, col), nullptr, 10); }
std::string Result::Text(int row, int col) const { return std::string(PQgetvalue(r_, row, col), size_t(PQgetlength(r_, row, col))); }

std::string Result::Bytea(int row, int col) const
{
    size_t n = 0;
    unsigned char* p = PQunescapeBytea(reinterpret_cast<const unsigned char*>(PQgetvalue(r_, row, col)), &n);
    if (!p) return {};
    std::string out(reinterpret_cast<const char*>(p), n);
    PQfreemem(p);
    return out;
}

std::unique_ptr<Conn> Conn::Open(const std::string& conninfo, std::string& error)
{
    ++g_connects;
    pg_conn* c = PQconnectdb(conninfo.c_str());
    if (!c || PQstatus(c) != CONNECTION_OK) {
        error = c ? PQerrorMessage(c) : "out of memory";
        if (c) PQfinish(c);
        return nullptr;
    }
    std::unique_ptr<Conn> conn(new Conn(c, conninfo));
    // Predictable session settings for every backend connection.
    if (!conn->Run("SET client_min_messages = warning") || !conn->Run("SET TIME ZONE 'UTC'")) {
        error = conn->LastError();
        return nullptr;
    }
    return conn;
}

Conn::~Conn() { if (c_) PQfinish(c_); }

Result Conn::Exec(const std::string& sql, const std::vector<Param>& params)
{
    std::vector<const char*> values(params.size());
    std::vector<int> lengths(params.size()), formats(params.size());
    for (size_t i = 0; i < params.size(); i++) {
        values[i] = params[i].null ? nullptr : params[i].value.data();
        lengths[i] = int(params[i].value.size());
        formats[i] = params[i].binary ? 1 : 0;
    }
    Result r(PQexecParams(c_, sql.c_str(), int(params.size()), nullptr, values.data(), lengths.data(),
                          formats.data(), 0));
    if (!r.Ok()) NoteFailure(r);
    return r;
}

void Conn::NoteFailure(const Result& r)
{
    const std::string st = r.SqlState();
    lastFailure_ = (st.empty() ? std::string("-----") : st) + " " + LastError();
    while (!lastFailure_.empty() && (lastFailure_.back() == '\n' || lastFailure_.back() == ' ')) lastFailure_.pop_back();
}

std::string Result::CmdStatus() const { return r_ ? PQcmdStatus(r_) : ""; }
bool Conn::Idle() const { return Healthy() && PQtransactionStatus(c_) == PQTRANS_IDLE; }
bool Conn::InFailedTx() const { return c_ && PQtransactionStatus(c_) == PQTRANS_INERROR; }
void Conn::Reset()
{
    if (poisoned_) return;  // a poisoned capped connection never reconnects
    if (c_) PQfinish(c_);
    ++g_connects;
    c_ = PQconnectdb(conninfo_.c_str());
    if (PQstatus(c_) == CONNECTION_OK) {
        const bool sets = Run("SET client_min_messages = warning") && Run("SET TIME ZONE 'UTC'");
        if (onConnect_) {
            // Capped connection: re-verify the binding and re-acquire the session shared K before ANY use.
            std::string err;
            if (!sets || !onConnect_(*this, err)) Poison();
        }
    }
}

void Conn::Poison()
{
    if (c_) PQfinish(c_);  // disconnect releases every session advisory lock of this backend
    c_ = nullptr;
    poisoned_ = true;
    lost_ = true;
    persist::ownership::Trip("pg.Conn.Poison");  // C3c process latch
}

int Conn::BackendPid() const { return Healthy() ? PQbackendPID(c_) : 0; }
std::unique_ptr<CancelHandle> Conn::MakeCancel() const
{
    if (!Healthy()) return nullptr;
#if defined(LIBPQ_HAS_ASYNC_CANCEL) && defined(LIBPQ_HAS_SOCKET_POLL)
    // Non-blocking cancel connection (libpq >= 17): Cancel() can bound its own wall-clock time.
    PGcancelConn* p = PQcancelCreate(c_);
    if (!p) return nullptr;
    if (PQcancelStatus(p) == CONNECTION_BAD) { PQcancelFinish(p); return nullptr; }
    return detail::AdoptCancel(
        p, [](void* q) { PQcancelFinish(static_cast<PGcancelConn*>(q)); }, [](void* q) { return new CancelHandle(q); });
#else
    PGcancel* p = PQgetCancel(c_);
    if (!p) return nullptr;
    return detail::AdoptCancel(
        p, [](void* q) { PQfreeCancel(static_cast<PGcancel*>(q)); }, [](void* q) { return new CancelHandle(q); });
#endif
}
std::unique_ptr<CancelHandle> detail::AdoptCancel(void* raw, void (*release)(void*), CancelHandle* (*make)(void*))
{
    if (!raw) return nullptr;
    // RAII first: if wrapping throws (std::bad_alloc), the raw cancel object is still released.
    std::unique_ptr<void, void (*)(void*)> guard(raw, release);
    std::unique_ptr<CancelHandle> h(make(raw));
    if (h) guard.release();
    return h;
}
#if defined(LIBPQ_HAS_ASYNC_CANCEL) && defined(LIBPQ_HAS_SOCKET_POLL)
CancelHandle::~CancelHandle() { if (p_) PQcancelFinish(static_cast<PGcancelConn*>(p_)); }
bool CancelHandle::Cancel(unsigned long budgetMs)
{
    std::lock_guard<std::mutex> l(m_);  // one cancel round trip at a time on this object
    if (!p_) return false;
    auto* cc = static_cast<PGcancelConn*>(p_);
    if (used_) PQcancelReset(cc);
    used_ = true;
    const pg_usec_time_t end = PQgetCurrentTimeUSec() + pg_usec_time_t(budgetMs) * 1000;
    if (!PQcancelStart(cc)) return false;
    PostgresPollingStatusType st = PGRES_POLLING_WRITING;
    for (;;) {
        if (st == PGRES_POLLING_OK) return true;
        if (st == PGRES_POLLING_FAILED) return false;
        const int r = PQsocketPoll(PQcancelSocket(cc), st == PGRES_POLLING_READING, st == PGRES_POLLING_WRITING, end);
        if (r <= 0) { PQcancelReset(cc); return false; }  // budget exhausted (0) or poll error (-1): close the socket
        st = PQcancelPoll(cc);
    }
}
#else
CancelHandle::~CancelHandle() { if (p_) PQfreeCancel(static_cast<PGcancel*>(p_)); }
bool CancelHandle::Cancel(unsigned long)
{
    // Legacy libpq: PQcancel blocks on its own connect (no budget).
    std::lock_guard<std::mutex> l(m_);
    char err[256];
    return p_ && PQcancel(static_cast<PGcancel*>(p_), err, int(sizeof err)) == 1;
}
#endif

// ---------------- Tx ----------------

namespace {

// Session-level shared K of THIS backend (same predicate as PgDeployLock::CheckHealthy).
bool SessionKHeld(Conn& c, int64_t key)
{
    Result r = c.Exec("SELECT EXISTS (SELECT 1 FROM pg_locks WHERE locktype = 'advisory' AND pid = pg_backend_pid() "
                      "AND granted AND objsubid = 1 AND classid::int8 = (($1::int8 >> 32) & 4294967295) "
                      "AND objid::int8 = ($1::int8 & 4294967295) AND mode = 'ShareLock')",
                      {Param::I(key)});
    return r.Ok() && r.Rows() == 1 && r.Text(0, 0) == "t";
}

enum class Guard { Ok, Mismatch, Io };
// Guard reads inside the caller's transaction, qualified with the authoritative schema.
Guard GuardReads(Conn& c, const CapFence& f)
{
    const std::string& s = f.schema;  // validated [a-z_][a-z0-9_]* identifier: inlining is unambiguous
    Result v = c.Exec("SELECT version FROM " + s + ".mmo_schema_version");
    if (!v.Ok()) return c.Healthy() ? Guard::Mismatch : Guard::Io;
    if (v.Rows() != 1) return Guard::Mismatch;
    const int64_t ver = v.I(0, 0);
    if (ver < f.minVersion || ver > f.maxVersion) return Guard::Mismatch;
    Result t = c.Exec("SELECT to_regclass('" + s + ".mmo_db_identity') IS NOT NULL");
    if (!t.Ok() || t.Rows() != 1) return c.Healthy() ? Guard::Mismatch : Guard::Io;
    int rows = 0;
    std::string id;
    bool rowOk = false;
    if (t.Text(0, 0) == "t") {
        Result r = c.Exec("SELECT k, db_instance_id FROM " + s + ".mmo_db_identity");
        if (!r.Ok()) return c.Healthy() ? Guard::Mismatch : Guard::Io;
        rows = r.Rows();
        if (rows == 1) { rowOk = r.I(0, 0) == 1 && !r.IsNull(0, 1); id = r.Text(0, 1); }
    }
    if (f.legacy) return rows == 0 ? Guard::Ok : Guard::Mismatch;
    return rows == 1 && rowOk && id == f.id ? Guard::Ok : Guard::Mismatch;
}
}  // namespace

void Tx::Begin(Iso iso)
{
    const CapFence* f = c_.Fence();
    if (f && !c_.Poisoned() && !c_.Healthy()) c_.Reset();  // capped: the OnConnect hook re-verifies or poisons
    owner_ = c_.Idle();
    if (!owner_) return;
    if (!f) {
        begun_ = c_.Run(iso == Iso::RepeatableReadReadOnly ? "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY" : "BEGIN");
        return;
    }
    if (c_.OwnershipLost()) return;
    const bool keyFence = !testing::DeployKeyFenceDisabled();
    auto lost = [&] {
        if (c_.Healthy()) c_.MarkOwnershipLost();  // a transport failure is Io, not a fence verdict
        if (!c_.Idle() && c_.Healthy()) c_.Run("ROLLBACK");
    };
    // The first statement may discover a connection the server already dropped: reconnect ONCE through Reset() (the
    // OnConnect hook re-verifies the binding and re-acquires K, or poisons) and retry. Nothing was done before it.
    auto first = [&](const std::string& sql, const std::vector<Param>& p) {
        if (c_.Exec(sql, p).Ok()) return true;
        if (c_.Healthy() || c_.Poisoned()) return false;
        c_.Reset();
        return c_.Idle() && c_.Exec(sql, p).Ok();
    };
    if (iso == Iso::RepeatableReadReadOnly) {
        // Autocommit, BEFORE BEGIN: the RR snapshot (first statement after BEGIN) is taken after both grants.
        if (!first("SELECT pg_advisory_lock_shared($1::int8)", {Param::I(kSchemaSerializerKey)})) return;  // Io
        sHeld_ = true;
        if (keyFence && !SessionKHeld(c_, f->deployKey)) { lost(); ReleaseS(); return; }
        if (!c_.Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { ReleaseS(); return; }
    } else {
        if (!first("BEGIN ISOLATION LEVEL READ COMMITTED", {})) return;
        if (keyFence) {
            Result k = c_.Exec("SELECT pg_try_advisory_xact_lock_shared($1::int8)", {Param::I(f->deployKey)});
            if (!k.Ok() || k.Rows() != 1 || k.Text(0, 0) != "t") {
                if (k.Ok()) lost(); else if (c_.Healthy()) c_.Run("ROLLBACK");
                return;
            }
        }
        if (!c_.Exec("SELECT pg_advisory_xact_lock_shared($1::int8)", {Param::I(kSchemaSerializerKey)}).Ok()) {
            if (c_.Healthy()) c_.Run("ROLLBACK");
            return;
        }
    }
    const Guard g = GuardReads(c_, *f);
    if (g != Guard::Ok) {
        if (g == Guard::Mismatch) lost();
        else if (c_.Healthy() && !c_.Idle()) c_.Run("ROLLBACK");
        ReleaseS();
        return;
    }
    begun_ = true;
}

void Tx::ReleaseS()
{
    if (!sHeld_) return;
    sHeld_ = false;
    if (!c_.Healthy()) return;  // disconnect released it
    if (!c_.Idle()) { c_.Poison(); return; }
    Result r = c_.Exec("SELECT pg_advisory_unlock_shared($1::int8)", {Param::I(kSchemaSerializerKey)});
    if (!r.Ok() || r.Rows() != 1 || r.Text(0, 0) != "t") c_.Poison();  // never keep a conn with an unknown S state
}

Tx::~Tx()
{
    if (!owner_) return;  // caller's transaction (or broken state before us): not ours to end
    if (!c_.Healthy()) { sHeld_ = false; c_.Reset(); return; }
    if (!c_.Idle()) {
        c_.Run("ROLLBACK");
        if (!c_.Idle()) { sHeld_ = false; c_.Reset(); return; }  // never reuse a conn in an unknown state
    }
    ReleaseS();
}

bool Tx::Commit()
{
    if (!begun_ || c_.InFailedTx()) return false;  // aborted transaction: COMMIT would silently roll back
    Result r = c_.Exec("COMMIT");
    const bool ok = r.Ok() && r.CmdStatus() == "COMMIT" && c_.Idle();
    if (ok) ReleaseS();
    return ok;
}

bool Conn::Run(const std::string& sql)  // simple protocol: may hold several statements
{
    Result r(PQexec(c_, sql.c_str()));
    if (r.Ok()) return true;
    NoteFailure(r);
    return false;
}  // simple protocol: may hold several statements
bool Conn::Healthy() const { return c_ && PQstatus(c_) == CONNECTION_OK; }
std::string Conn::LastError() const { return c_ ? PQerrorMessage(c_) : "no connection"; }

} // namespace mmo::pg
