#pragma once
// Opens the configured IWorldStore backend (owner: Claude lane).
//   sqlite:<path> or a plain path   -> SQLite WorldStore (single PC / tests)
//   postgres:<libpq conninfo>       -> PostgreSQL (multi-PC); conninfo must not carry a password
// Unknown scheme or a backend not compiled in -> nullptr with an error (never a silent fallback).
#include "ExperienceProfile.h"
#include "GameStore.h"
#include "IWorldStore.h"
#include "SocialStore.h"

#include <cctype>
#include <memory>
#include <string>

struct sqlite3;

namespace mmo::store {

enum class BackendKind { Sqlite, Postgres, Invalid };

struct BackendUrl {
    BackendKind kind = BackendKind::Invalid;
    std::string target;  // file path or conninfo
};

inline BackendUrl ParseBackendUrl(const std::string& url)
{
    auto starts = [&](const char* p) { return url.rfind(p, 0) == 0; };
    if (starts("postgres:")) return {BackendKind::Postgres, url.substr(9)};
    if (starts("sqlite:")) return {url.size() > 7 ? BackendKind::Sqlite : BackendKind::Invalid, url.substr(7)};
    if (url.empty() || url.find("://") != std::string::npos) return {BackendKind::Invalid, {}};
    // "<letters>:" with 2+ letters is an unknown scheme (e.g. mysql:x), never a file path.
    // A single letter ("C:\x") is a Windows drive and stays a path.
    size_t n = 0;
    while (n < url.size() && std::isalpha(static_cast<unsigned char>(url[n]))) ++n;
    if (n >= 2 && n < url.size() && url[n] == ':') return {BackendKind::Invalid, {}};
    return {BackendKind::Sqlite, url};
}

// Conninfo text that is safe to log: drops any password=... pair.
// True when the conninfo carries a password key in any form (keyword pair or URI credentials).
bool ConninfoHasPassword(const std::string& conninfo);
std::string RedactConninfo(const std::string& conninfo);

// Options shared by the game store and the world store of one process (Backends.h passes the SAME value to both).
struct StoreOptions {
    // Registration enforcement (RegistrationRules.h): region and character lease Acquire/Renew require the caller's
    // boot to be the active registration of an enabled Map node. OFF = standalone (no Registry).
    bool requireRegistration = false;
    // Experience profile chosen once (default Legacy), shared by all consumers. Each Exp16 consumer validates
    // its protected exact16 handle; a mismatch refuses before any runtime write.
    ExperienceProfile experienceProfile = ExperienceProfile::Legacy;
    // Schema16 E3: Exp16 requires an exact trusted identity on either backend. The game and world stores then open the file through
    // persist::OpenCappedAcquire(DbMode::V16, DbIdentity::Exact(dbInstanceId)) (shared deployment lock held by the
    // store for its lifetime) and validate it (store::ValidateExp16Handle). Empty / malformed id -> refused. Trusted
    // config only (never learned from the DB). PostgreSQL uses its real exact16 capped opener with lifetime
    // connection deployment locking and reconnect binding/identity/profile revalidation.
    // R-07 L2, Legacy on SQLite: empty -> OpenCappedAcquire(DbMode::Legacy15) (schema 15, no identity row, a fresh file
    // created at 15); set -> OpenCappedAcquire(DbMode::V15, Exact(id)) (an identified v15, e.g. after --upgrade-schema);
    // malformed -> refused. Legacy on PostgreSQL: still ignored (PG lane).
    std::string dbInstanceId;
    // Schema17 party award (lane D2, MMOGameServer --party-awards): Exp16 on SQLite or PostgreSQL.
    //   SQLite: the game, world and ready-proof stores open the file through OpenCappedAcquire(DbMode::V17) (exactly 17;
    //   a v16 file is refused with BelowRequired) and validate it with ValidateParty17Handle; the world store is
    //   WorldStore::OpenParty17 (the only SQLite store whose CommitKillParty16 is not Unsupported).
    //   PostgreSQL (party-PG lane): the same exact-identity protected capped open as Exp16 (OpenCappedPg) but in
    //   DbMode::V17 (exactly 17 + ValidatePgParty17SchemaInTx under the serializer, a v16 schema is refused with
    //   BelowRequired); the stores are adopted only through Pg{World,Game,Registry}Store::AdoptCappedParty17 (exact
    //   17..17 fence, party17 revalidation on every reconnect).
    // OFF (default): every open is unchanged (V16 refuses a v17 database). Legacy or the social store with this ON:
    // refused (not wired; fail closed).
    bool party17 = false;
};

// Lane dwire (2026-12-30): one more capped SQLite connection for the game thread (DungeonCounterStore attaches to it;
// the store never opens files). Same capped open and the same shared deployment lock rules as the world store of that
// url + options (Legacy15 / V15 / V16 / V17). Kind != Sqlite -> nullptr + error (PostgreSQL has no counter store yet).
// The handle stays valid until the returned holder is destroyed (the lock is released after the connection closes).
class CappedSqliteHandle {
public:
    virtual ~CappedSqliteHandle() = default;
    virtual ::sqlite3* Handle() const = 0;
};
std::unique_ptr<CappedSqliteHandle> OpenCappedSqliteHandle(const std::string& url, const StoreOptions& options,
                                                           std::string& error);

// Old overloads: StoreOptions{} (enforcement OFF).
std::unique_ptr<IWorldStore> OpenWorldStore(const std::string& url, std::string& error);
std::unique_ptr<IWorldStore> OpenWorldStore(const std::string& url, const StoreOptions& options, std::string& error);
// C3f (R-09): explicit PostgreSQL schema upgrade to the production schema (MMOGameServer --upgrade-schema
// postgres:<conninfo> --confirm-pg-backup-taken). confirmedBackup is ONLY the operator's own statement that a backup
// was taken; nothing verifies a backup or a restore. Same password refusal + bounded conninfo as the store openers.
// Returns the process exit code (0 = at the production schema) and prints progress to stdout.
int UpgradePgSchemaCli(const std::string& conninfo, bool confirmedBackup);

// Game data (accounts/characters/guilds) on the same url rules: SqliteGameStore or PgGameStore.
// kdfIterations: PBKDF2 work factor for new/rehashed passwords.
std::unique_ptr<persist::IGameStore> OpenGameStore(const std::string& url, uint32_t kdfIterations, std::string& error);
std::unique_ptr<persist::IGameStore> OpenGameStore(const std::string& url, uint32_t kdfIterations, const StoreOptions& options,
                                                   std::string& error);

// Durable SocialStore (SocialStore.h) on the same url rules: SqliteSocialStore or PgSocialStore (bounded conninfo).
// config.requireRegistration is taken from options (production: ON). Invalid config (social::Validate) -> nullptr.
std::unique_ptr<social::ISocialStore> OpenSocialStore(const std::string& url, const social::SocialConfig& config,
                                                      const StoreOptions& options, std::string& error);

// Ready-proof publication of a registered Map (path A): the Map writes its region ready proof directly through the
// DAL, validated by the shared Registry engine (RegistryCore PublishReadyProof) on the SAME url. Deliberately exposes
// nothing else of the Registry (no policy / admission calls from a Map). One instance = one connection = one thread.
class IReadyProofPublisher {
public:
    virtual ~IReadyProofPublisher() = default;
    // Errors as RegistryEngine::PublishReadyProof: NotOwner / StaleEpoch definitive, ExpiredLease / Conflict
    // (recovery barrier) / Io retryable.
    virtual WErr PublishReadyProof(const Fence& f, uint64_t registrationEpoch, uint64_t replayedThrough, uint32_t ttlMs) = 0;
};
std::unique_ptr<IReadyProofPublisher> OpenReadyProofPublisher(const std::string& url, std::string& error);
std::unique_ptr<IReadyProofPublisher> OpenReadyProofPublisher(const std::string& url, const StoreOptions& options,
                                                             std::string& error);

} // namespace mmo::store
