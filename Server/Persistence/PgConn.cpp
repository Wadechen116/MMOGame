#include "PgConn.h"

#include <libpq-fe.h>

#include <cstdlib>

namespace mmo::pg {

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
    return Result(PQexecParams(c_, sql.c_str(), int(params.size()), nullptr, values.data(), lengths.data(),
                               formats.data(), 0));
}

std::string Result::CmdStatus() const { return r_ ? PQcmdStatus(r_) : ""; }
bool Conn::Idle() const { return Healthy() && PQtransactionStatus(c_) == PQTRANS_IDLE; }
bool Conn::InFailedTx() const { return PQtransactionStatus(c_) == PQTRANS_INERROR; }
void Conn::Reset()
{
    if (c_) PQfinish(c_);
    c_ = PQconnectdb(conninfo_.c_str());
    if (PQstatus(c_) == CONNECTION_OK) {
        Exec("SET client_min_messages = warning");
        Exec("SET TIME ZONE 'UTC'");
    }
}

bool Conn::Run(const std::string& sql) { return Result(PQexec(c_, sql.c_str())).Ok(); }  // simple protocol: may hold several statements
bool Conn::Healthy() const { return c_ && PQstatus(c_) == CONNECTION_OK; }
std::string Conn::LastError() const { return c_ ? PQerrorMessage(c_) : "no connection"; }

} // namespace mmo::pg
