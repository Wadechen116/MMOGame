#pragma once
// v15 phase 3, commit C2: PostgreSQL capped opener (plans: .claude/proposals/v15-phase3-opencapped-plan-R2.md §3/§4,
// -R3-pg-addendum.md §2/§3, -R3.1-pg.md T1-T3 + reviewer acceptance conditions of review-r3.1-final.json).
// Mirrors the C1 SQLite API (CappedOpen.h: DbMode / DbIdentity / CapPolicy / OpenRefusal).
// Explicit Exp16 normal factories use V16 with a trusted exact identity. PG migrate-v15 stays DISABLED (exit 9). V1 caps at 14.
//
// Contract summary:
//  - PgTarget is typed and strictly parsed: no free options / service / URI / password. Exactly ONE authoritative
//    schema in every capped production mode (an explicit `public` is allowed); search_path comes ONLY from the
//    startup `options` built by BuildConninfo.
//  - Every capped store connection holds the deployment key K SHARED at session level for its whole lifetime and is
//    bound (current_database, server addr/port, current_user, ordered current_schemas(false), parsed search_path,
//    timeouts, identity row) to the DeploymentSession's lock session. pg::Conn::Reset re-verifies and re-acquires
//    through the OnConnect hook and POISONS the connection on failure.
//  - Open order: bind -> session shared K -> session exclusive S -> READ ONLY READ COMMITTED precheck (no DDL) ->
//    one transaction per migration step (version FOR UPDATE + identity recheck) -> final RC guard -> unlock S.
//    Nothing is ever Reset and no pg::Tx is constructed during the open; every refusal path sends no write.
//  - Per-transaction fencing lives in pg::Tx (PgConn.h): RC and RR protocols; a refusal is OwnershipLost (sticky).
//  - The dedicated PgDeployLock session is SOFT health reporting only (DeploymentSession::CheckHealthy).
#include "CappedOpen.h"
#include "DeployLock.h"
#include "PgConn.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mmo::persist {

// ---------------------------------------------------------------- target
struct PgTarget {
    std::string host;                  // canonical: lowercase DNS name (no trailing dot) or canonical IP literal.
                                       // TCP only: Unix-socket hosts ('/...', '@...', any path) are refused at parse
                                       // (kPgUnixSocketRefused). Socket support is deferred: it would need its own
                                       // verified binding rule (inet_server_addr()/inet_server_port() are NULL there).
    uint16_t port = 0;                 // explicit 1..65535
    std::string dbname;                // exact bytes [A-Za-z0-9_.-]{1,63}
    std::optional<std::string> user;   // exact bytes [A-Za-z0-9_.-]{1,63}; absent -> libpq default
    std::vector<std::string> schemas;  // exactly 1 (the authoritative schema), ^[a-z_][a-z0-9_]{0,62}$
    // Normal runtime conninfo, normalized and bounded by ParsePgRuntimeTarget. Empty for strict operator targets.
    std::string runtimeConninfo;
    DbIdentity identity;               // legacy or an exact db_instance_id
};
bool operator==(const PgTarget& a, const PgTarget& b);  // field-wise on the canonical form, schemas order-sensitive
inline bool operator!=(const PgTarget& a, const PgTarget& b) { return !(a == b); }

// R-07 L3: the fence expectation an adopter must check (pg::FenceAdmits), from the CONFIGURED target.
inline pg::CapExpect ExpectFenceOf(const PgTarget& t)
{
    pg::CapExpect e;
    e.legacy = t.identity.legacy;
    e.id = t.identity.legacy ? std::string() : t.identity.id;
    e.schema = t.schemas.size() == 1 ? t.schemas[0] : std::string();
    return e;
}

// ^[a-z_][a-z0-9_]{0,62}$ and not pg_*, information_schema. `public` is allowed.
bool ValidPgSchemaName(const std::string& s);

// Strict parse of a whitespace-separated `key=value` list. Keys: host, port, dbname, user (optional), schema,
// identity (optional; omitted == legacy). Values are bare tokens (no quotes). Refused (false, fixed message): any
// other key (options, service, hostaddr, password, sslmode ...), URIs, duplicates, a multi-schema list
// ("schema=a,b": TargetInvalid until every MMO relation is schema-qualified), invalid charset.
inline constexpr const char* kPgUnixSocketRefused = "PostgreSQL target: unix-socket targets are not supported (TCP only)";
inline constexpr const char* kPgNullServerEndpoint = "server address/port is NULL (non-TCP connection refused)";
// True for any host libpq would treat as a Unix-domain socket: leading '/' or '@', or containing '/' or '\\'.
bool IsUnixSocketHost(const std::string& host);

bool ParsePgTarget(const std::string& spec, PgTarget& out, std::string& error);
// Normal factory conninfo: preserve TLS/transport settings, require explicit TCP endpoint/database and one
// explicit search_path. Expected identity is trusted configuration, never read from the database.
bool ParsePgRuntimeTarget(const std::string& conninfo, const std::string& expectedId, PgTarget& out, std::string& error);

// The ONLY conninfo builder for capped connections (lock session and stores): host, port, dbname, user?,
// connect_timeout='5', options='-csearch_path=<schema> -cstatement_timeout=5000 -clock_timeout=3000'. No password.
std::string BuildConninfo(const PgTarget& t);

// Strict search_path splitter: comma separated, optional surrounding whitespace, optional double quotes around an
// element (no embedded quotes). Each element must be ValidPgSchemaName. false on anything else (incl. `$user`).
bool ParseSearchPath(const std::string& setting, std::vector<std::string>& out);

struct PgBinding {
    std::string db;
    std::string addr;  // host(inet_server_addr()); "unix" (NULL) is refused
    int port = 0;
};
bool operator==(const PgBinding& a, const PgBinding& b);

// Post-connect verification on the ACTUAL connection (autocommit, no write): current_database() == dbname,
// (db, addr, port) == b0 and port == target.port, current_user == user (if set), current_schemas(false) as an
// ordered list == target.schemas, ParseSearchPath(search_path) == target.schemas, statement_timeout = 5s,
// lock_timeout = 3s, default_transaction_read_only = off. `why` gets a fixed reason (no secrets).
// Fail-closed endpoint check used by VerifyBinding (exposed for tests): a NULL inet_server_addr() or
// inet_server_port() (Unix socket or unknown transport) is refused with kPgNullServerEndpoint.
bool CheckServerEndpoint(bool addrNull, bool portNull, std::string& why);
bool VerifyBinding(pg::Conn& c, const PgTarget& t, const PgBinding& b0, std::string& why);

// ---------------------------------------------------------------- deployment session
class DeploymentSession {
public:
    // Opens the dedicated PgDeployLock session from BuildConninfo(target) and records B0 from that session.
    // B0 must match target.dbname / target.port, else Error (session released).
    static std::unique_ptr<DeploymentSession> Acquire(const PgTarget& target, deploy::LockMode mode,
                                                      deploy::LockStatus& status, std::string& error);
    const PgTarget& Target() const { return target_; }
    const PgBinding& Binding() const { return b0_; }
    deploy::LockMode Mode() const { return lock_->Mode(); }
    int64_t Key() const { return lock_->Key(); }
    int LockBackendPid() const { return lock_->BackendPid(); }
    // SOFT health reporting only (Q-H1): never a fence, never a write deadline. Safety rests on each store
    // connection's own session K + per-transaction protocol.
    bool CheckHealthy(std::string& error) { return lock_->CheckHealthy(error); }
    bool Lost() const { return lock_->Lost(); }

private:
    DeploymentSession(std::unique_ptr<deploy::PgDeployLock> l, PgTarget t, PgBinding b)
        : lock_(std::move(l)), target_(std::move(t)), b0_(std::move(b)) {}
    std::unique_ptr<deploy::PgDeployLock> lock_;
    PgTarget target_;
    PgBinding b0_;
};

// ---------------------------------------------------------------- probe
// Version-aware expected-relation inventory (tables) of the authoritative schema at `version` (0..build latest).
// version 0 = only mmo_schema_version. A V15 capped open additionally requires mmo_db_identity.
std::vector<std::string> PgExpectedRelations(int version);

enum class ProbeStatus : uint8_t { Ok, ProtocolMisuse, Io };
const char* ToString(ProbeStatus s);
enum class PgIdentityState : uint8_t { Absent, Row, TableNoRow, Bad };

struct PgProbe {
    bool versionTable = false;
    bool versionBad = false;        // != 1 row or out of range
    int version = -1;
    int ownRelations = 0;           // pg_class rows in the authoritative schema (emptiness proof)
    PgIdentityState identity = PgIdentityState::Absent;
    std::string identityId;         // valid when identity == Row
    std::vector<std::string> missing;  // PgExpectedRelations(version) not resolving as <schema>.<rel>
};

// Pure SELECTs inside the CALLER's transaction. Requires !c.Idle(); never BEGIN/COMMIT/ROLLBACK/Reset. Every
// relation is resolved explicitly qualified (`to_regclass('<schema>.<rel>')`). Idle -> ProtocolMisuse with no
// statement sent.
ProbeStatus ProbeStateInTx(pg::Conn& c, const std::string& schema, PgProbe& out);

// ---------------------------------------------------------------- open
// Capped PG open (R3 §2.2 order). `session` must be held and its Target() must equal `target`; policy.expected
// must equal target.identity; V15/V16 + legacy, allowCreate outside V1 + legacy, or a bad id -> Config.
// V16 never creates/migrates: exact schema16 plus approved profile, serializer-protected readonly checks.
// policy.allowCreate == the explicit "create schema state" flag: only from an actually EMPTY authoritative schema.
// Refusals mirror C1 (CappedOpen.h). Returns the capped connection (fence + OnConnect hook installed) or nullptr.
std::unique_ptr<pg::Conn> OpenCappedPg(DeploymentSession& session, const PgTarget& target, const CapPolicy& policy,
                                       OpenRefusal& why, std::string& detail);

// PG migrate-v15 is DEFERRED (plan R2 §6.1, review-r3.1-final runtime gate): returns kPgMigrateDeferredExit (9)
// before any lock, connection, backup or write. `detail` gets the fixed message.
constexpr int kPgMigrateDeferredExit = 9;
int PgMigrateV15(const std::string& targetSpec, std::string& detail);

namespace pgcap_testing {
// TEST SEAMS ONLY (never set in production).
// Called after the precheck COMMIT and the decision, before any migration step, with the opener's backend pid.
void SetAfterPrecheckHook(std::function<void(int backendPid)> hook);
// Extra SQL run inside the READ ONLY precheck transaction (T-oc2-01k); "" = none.
void SetPrecheckInjectSql(std::string sql);
// Rewrites the conninfo of the store connection (bypass variants of T-pg-wrong-db/port-binding).
void SetConninfoOverride(std::function<std::string(const std::string&)> f);
// MigrationTx as used by OpenCappedPg (T-tx-no-reset): one step from -> from+1 with the expected version/identity.
// Returns true on commit. Requires c idle; owns exactly one transaction boundary; never Reset.
bool MigrationStep(pg::Conn& c, const std::string& schema, int64_t deployKey, int expectVersion,
                   const DbIdentity& expectIdentity, std::string& error);
}  // namespace pgcap_testing

}  // namespace mmo::persist
