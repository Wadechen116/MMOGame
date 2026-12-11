#pragma once
// Minimal libpq wrapper (owner: Claude lane). One connection, one thread. No password handling here:
// conninfo must not contain a password; libpq reads PGPASSWORD / PGPASSFILE / pgpass by itself.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct pg_conn;
struct pg_result;

namespace mmo::pg {

// Prepare production factory connections BEFORE connecting/migrating. Preserves
// explicit conninfo/startup options, rejects embedded credentials/URI forms and
// imposes connect_timeout=5 (per host), statement_timeout=5000, lock_timeout=3000.
// Service-file/PGOPTIONS startup options are not expanded; required search_path
// must be explicit. These are server SQL/lock bounds, not a total DNS/network
// wall-clock guarantee. Errors are fixed descriptions, never raw conninfo.
bool PrepareBoundedConninfo(const std::string& target, std::string& bounded, std::string& error);

// One query parameter: text (numbers, text) or binary (bytea).
struct Param {
    std::string value;
    bool binary = false;
    bool null = false;
    static Param I(int64_t v) { return {std::to_string(v), false, false}; }
    static Param T(const std::string& v) { return {v, false, false}; }
    static Param B(const std::string& v) { return {v, true, false}; }
};

class Result {
public:
    explicit Result(pg_result* r) : r_(r) {}
    ~Result();
    Result(Result&& o) noexcept : r_(o.r_) { o.r_ = nullptr; }
    Result(const Result&) = delete;
    Result& operator=(const Result&) = delete;

    bool Ok() const;                 // command or tuples OK
    std::string SqlState() const;    // "" if none; e.g. 23505 unique violation
    std::string Constraint() const;  // violated constraint/index name, "" if none
    int Rows() const;
    int64_t Affected() const;        // rows affected by INSERT/UPDATE/DELETE
    bool IsNull(int row, int col) const;
    int64_t I(int row, int col) const;
    std::string Text(int row, int col) const;
    std::string Bytea(int row, int col) const;  // decodes text-format bytea
    std::string CmdStatus() const;   // command tag, e.g. "COMMIT" or "ROLLBACK"
private:
    pg_result* r_;
};

class Conn {
public:
    // Returns nullptr on failure; `error` gets a message WITHOUT the conninfo (no secrets in logs).
    static std::unique_ptr<Conn> Open(const std::string& conninfo, std::string& error);
    ~Conn();
    Conn(const Conn&) = delete;
    Conn& operator=(const Conn&) = delete;

    Result Exec(const std::string& sql, const std::vector<Param>& params = {});
    bool Run(const std::string& sql);   // simple command, true on success
    bool Healthy() const;
    bool Idle() const;          // connected and not inside a transaction (PQTRANS_IDLE)
    bool InFailedTx() const;    // PQTRANS_INERROR
    void Reset();               // drop + reconnect (used after an unknown transaction outcome)
    std::string LastError() const;
    // "SQLSTATE message" of the most recent failed statement on this connection; unlike LastError() it survives the
    // ROLLBACK a Tx issues afterwards ("" if none failed yet). Diagnostics only (tests).
    const std::string& LastFailure() const { return lastFailure_; }
private:
    Conn(pg_conn* c, std::string conninfo) : c_(c), conninfo_(std::move(conninfo)) {}
    void NoteFailure(const Result& r);
    pg_conn* c_;
    std::string conninfo_;
    std::string lastFailure_;
};

// Explicit transaction: BEGIN on construction; ROLLBACK in the destructor whenever the connection is still in a
// transaction. Commit() returns true only when the server answered with the COMMIT tag. If the outcome is unknown
// (connection lost during COMMIT) it returns false and the caller must report Io and retry the same RequestId.
class Tx {
public:
    // Only a Tx that started from an idle connection owns a transaction. A Tx created inside a caller's
    // transaction does not begin (begun() == false, the operation must fail) and never touches the caller's
    // transaction in its destructor.
    explicit Tx(Conn& c) : c_(c), owner_(c.Idle()), begun_(owner_ && c.Run("BEGIN")) {}
    ~Tx()
    {
        if (!owner_) return;  // caller's transaction (or broken state before us): not ours to end
        if (!c_.Healthy()) { c_.Reset(); return; }
        if (!c_.Idle()) {
            c_.Run("ROLLBACK");
            if (!c_.Idle()) c_.Reset();  // never reuse a connection in an unknown transaction state
        }
    }
    bool begun() const { return begun_; }
    bool Commit()
    {
        if (!begun_ || c_.InFailedTx()) return false;  // aborted transaction: COMMIT would silently roll back
        Result r = c_.Exec("COMMIT");
        return r.Ok() && r.CmdStatus() == "COMMIT" && c_.Idle();
    }
private:
    Conn& c_;
    bool owner_;
    bool begun_;
};

} // namespace mmo::pg
