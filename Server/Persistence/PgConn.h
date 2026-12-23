#pragma once
// Minimal libpq wrapper (owner: Claude lane). One connection, one thread. No password handling here:
// conninfo must not contain a password; libpq reads PGPASSWORD / PGPASSFILE / pgpass by itself.
#include "OwnershipLatch.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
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

// v15 phase 3 C2 (plan R2 §3, R3/R3.1 PG): per-connection deployment fence of a CAPPED store connection.
// Installed only by store::OpenCappedPg (PgCappedOpen.h) after a successful capped open; never set otherwise.
constexpr int64_t kSchemaSerializerKey = 7469382910;  // S: the existing schema serializer (ApplyPgSchemaUpTo)
struct CapFence {
    int64_t deployKey = 0;   // K = PgDeployLockKey(id or "legacy"); held SHARED at session level for the conn lifetime
    std::string schema;      // the ONE authoritative schema (validated identifier); guard reads are qualified with it
    int minVersion = 0;      // accepted schema version range of the per-transaction guard (V1: 14..14, V15: 15..15)
    int maxVersion = 0;
    bool legacy = true;      // expected identity: legacy == no identity row
    std::string id;
};

// R-07 L3: what an adopter expects of the fence: the configured deployment (schema + legacy/id). Built by the caller
// from its own configuration (persist::ExpectFenceOf(PgTarget) in PgCappedOpen.h), never read back from the fence.
struct CapExpect {
    bool legacy = true;
    std::string id;
    std::string schema;
};
// R-07 L3: fence check of every Pg*Store::AdoptCapped*. Refuses (false + why) unless
//  - the fence is well formed: legacy <=> id empty, schema non-empty, deployKey == PgDeployLockKey(legacy ? "legacy" : id),
//    1 <= minVersion <= maxVersion;
//  - its version range lies inside [minVersion, maxVersion] (the adopter's admissible range);
//  - and, when `expected` is given, its legacy flag, id and schema equal the expectation.
// `expected == nullptr` checks only the first two (callers that have not been given their PgTarget yet).
bool FenceAdmits(const CapFence* f, const CapExpect* expected, int minVersion, int maxVersion, std::string& why);

enum class Iso : uint8_t {
    Default,                 // unfenced: plain BEGIN (server default); fenced: explicit READ COMMITTED (RC protocol)
    RepeatableReadReadOnly,  // RR protocol on a fenced conn: session S + session K recheck BEFORE BEGIN, S released after
};

inline constexpr const char* kUncappedProfileOpenRefused =
    "uncapped PostgreSQL open refused: this profile opens only through OpenCappedPg + AdoptCapped (R-07)";

namespace testing {
// TEST SEAM ONLY (negative control of T-pg-lost-fence): when true, fenced connections skip every K acquisition/check
// (session K in the OnConnect hook / open, xact K and the session-K recheck in Tx). Never set in production.
void SetDeployKeyFenceDisabled(bool off);
bool DeployKeyFenceDisabled();
// Number of PQconnectdb calls made by Conn::Open / Conn::Reset in this process (T-oc2-01j, T-pg-migrate-refused).
int64_t ConnectAttempts();
// R-07 L4 TEST SEAM ONLY: the uncapped Exp16/Party17 store opens (Pg{Game,World,Registry,Social}Store::Open(..., Exp16),
// PgWorldStore::OpenParty17) and PgPartyAuthorityStore::Open (no production caller) refuse unless a test enabled them.
// Production reaches those profiles only through OpenCappedPg + AdoptCapped*. Legacy Open is unchanged (DESIGN.md).
void SetUncappedProfileOpenAllowed(bool on);
bool UncappedProfileOpenAllowed();
}  // namespace testing

class Conn;
class CapFenceInstaller;          // defined ONLY in PgCappedOpen.cpp (store::OpenCappedPg); sole production installer
namespace testing { struct FenceForge; }  // TEST SEAM ONLY: declared here, defined only by test sources
class CancelHandle;
namespace detail {
// Takes ownership of a raw cancel object `raw` (PGcancel*): it is released with `release` unless `make` succeeds in
// wrapping it (e.g. `make` throws std::bad_alloc). Conn::MakeCancel uses it; exposed for the leak regression test.
std::unique_ptr<CancelHandle> AdoptCancel(void* raw, void (*release)(void*), CancelHandle* (*make)(void*));
}  // namespace detail
// Thread-safe out-of-band cancel request for one connection. Created on the owning thread; Cancel() may be called from
// any thread, also after the Conn was closed (the cancel object holds its own copy of the address and cancel key; a
// late request to a closed backend is a no-op). With libpq >= 17 it uses the non-blocking cancel API
// (PQcancelCreate/Start/Poll + PQsocketPoll), so one Cancel() call takes at most about `budgetMs` of wall-clock time;
// with older libpq it falls back to the blocking PQcancel (no budget). Calls on one handle are serialized.
class CancelHandle {
public:
    ~CancelHandle();
    CancelHandle(const CancelHandle&) = delete;
    CancelHandle& operator=(const CancelHandle&) = delete;
    bool Cancel(unsigned long budgetMs = 2000);  // best effort: asks the server to cancel the running statement
private:
    friend class Conn;
    friend std::unique_ptr<CancelHandle> detail::AdoptCancel(void*, void (*)(void*), CancelHandle* (*)(void*));
    explicit CancelHandle(void* p) : p_(p) {}
    void* p_;
    std::mutex m_;
    bool used_ = false;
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

    // ---- v15 phase 3 C2: capped connections ----
    // Runs after every successful reconnect in Reset() (after the fixed SETs). Returning false POISONS the connection.
    using ConnectHook = std::function<bool(Conn&, std::string& error)>;
    void SetOnConnect(ConnectHook hook) { onConnect_ = std::move(hook); }
    // Keep deployment/binding checks before an added schema/profile check on reconnect.
    void ChainOnConnect(ConnectHook hook)
    {
        auto previous = std::move(onConnect_);
        onConnect_ = [previous = std::move(previous), hook = std::move(hook)](Conn& c, std::string& error) {
            if (previous && !previous(c, error)) return false;
            return !hook || hook(c, error);
        };
    }
    const CapFence* Fence() const { return fence_.get(); }
    // Poisoned: closed for good. Healthy()/Idle() are false forever, Reset() does nothing; implies OwnershipLost().
    void Poison();
    bool Poisoned() const { return poisoned_; }
    // Sticky: the deployment fence or the per-transaction guard of a capped connection refused (never a domain error).
    bool OwnershipLost() const { return lost_; }
    void MarkOwnershipLost()
    {
        lost_ = true;
        persist::ownership::Trip("pg.Conn.MarkOwnershipLost");  // C3c process latch
    }
    int BackendPid() const;
    std::unique_ptr<CancelHandle> MakeCancel() const;  // nullptr when not connected
private:
    // R-07 L3: not public (a raw Conn::Open connection must not be able to pose as a capped one).
    friend class CapFenceInstaller;
    friend struct testing::FenceForge;
    void InstallFence(const CapFence& f) { fence_ = std::make_unique<CapFence>(f); }
    Conn(pg_conn* c, std::string conninfo) : c_(c), conninfo_(std::move(conninfo)) {}
    void NoteFailure(const Result& r);
    pg_conn* c_;
    std::string conninfo_;
    std::string lastFailure_;
    ConnectHook onConnect_;
    std::unique_ptr<CapFence> fence_;
    bool poisoned_ = false;
    bool lost_ = false;
};

// Explicit transaction: BEGIN on construction; ROLLBACK in the destructor whenever the connection is still in a
// transaction. Commit() returns true only when the server answered with the COMMIT tag. If the outcome is unknown
// (connection lost during COMMIT) it returns false and the caller must report Io and retry the same RequestId.
class Tx {
public:
    // Only a Tx that started from an idle connection owns a transaction. A Tx created inside a caller's
    // transaction does not begin (begun() == false, the operation must fail) and never touches the caller's
    // transaction in its destructor.
    // Fenced (capped) connection: Iso::Default runs the RC protocol (BEGIN READ COMMITTED, xact shared K, xact shared
    // S, guard reads); Iso::RepeatableReadReadOnly runs the RR protocol (session shared S + session K recheck in
    // autocommit BEFORE BEGIN RR, guard reads, S released after the end). A fence/guard refusal sets the sticky
    // Conn::OwnershipLost(); begun() is false.
    explicit Tx(Conn& c, Iso iso = Iso::Default) : c_(c) { Begin(iso); }
    ~Tx();
    bool begun() const { return begun_; }
    bool Commit();
private:
    void Begin(Iso iso);
    void ReleaseS();
    Conn& c_;
    bool owner_ = false;
    bool begun_ = false;
    bool sHeld_ = false;  // RR protocol: session shared S held since before BEGIN
};

} // namespace mmo::pg
