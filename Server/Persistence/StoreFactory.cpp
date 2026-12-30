#include "StoreFactory.h"

#include "CappedOpen.h"
#include "DeployLock.h"
#include "RegistryStore.h"
#include "SqliteGameStore.h"
#include "SqliteSocialStore.h"
#include "WorldStore.h"
#ifdef MMO_HAVE_POSTGRES
#include "PgCappedOpen.h"
#include "PgGameStore.h"
#include "PgRegistryStore.h"
#include "PgSocialStore.h"
#include "PgWorldStore.h"
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace mmo::store {

namespace {

// SQLite store that owns its database connection.
class OwnedSqliteStore final : public IWorldStore {
public:
    // `s` must have been opened on *db (WorldStore::Open(*db, profile)); db is declared first, so it outlives s.
    OwnedSqliteStore(std::unique_ptr<persist::Database> db, std::unique_ptr<WorldStore> s,
                     std::unique_ptr<deploy::FileDeployLock> lock = nullptr)
        : lock_(std::move(lock)), db_(std::move(db)), sp_(std::move(s)), s_(*sp_) {}
    void SetRequireRegistration(bool on) { s_.SetRequireRegistration(on); }
    WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& w, uint32_t t) override { return s_.Acquire(r, w, t); }
    WResult<Lease> Renew(const Fence& f, uint32_t t) override { return s_.Renew(f, t); }
    WResult<persist::Unit> Release(const Fence& f) override { return s_.Release(f); }
    WResult<uint64_t> Append(const Fence& f, const RequestId& q, uint64_t s, std::vector<Event> e,
                             const std::vector<EntityState>& u) override { return s_.Append(f, q, s, std::move(e), u); }
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t s, const KillRequest& k) override { return s_.CommitKill(f, s, k); }
    // Schema17 (lane D2): forwarded; WorldStore answers Unsupported unless it was opened by OpenParty17.
    WResult<KillPartyOutcome> CommitKillParty16(const Fence& f, uint64_t s, const KillPartyRequest& p) override { return s_.CommitKillParty16(f, s, p); }
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t s, const PickupRequest& p) override { return s_.CommitPickup(f, s, p); }
    WResult<uint64_t> ExpireGroundItems(const Fence& f, const RequestId& q, uint64_t s, const std::vector<ItemKey>& i) override { return s_.ExpireGroundItems(f, q, s, i); }
    WResult<uint32_t> CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& b) override { return s_.CheckpointMonsterHp(f, b); }
    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override { return s_.LoadRegion(r); }
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t a, uint32_t m) override { return s_.ReadEvents(r, a, m); }
    WResult<RegionHead> ReadRegionHead(const RegionKey& r) override { return s_.ReadRegionHead(r); }
private:
    std::unique_ptr<deploy::FileDeployLock> lock_;  // schema16 E3 (Exp16 SQLite): declared first, released last
    std::unique_ptr<persist::Database> db_;
    std::unique_ptr<WorldStore> sp_;
    WorldStore& s_;
};

class SqliteProofPublisher final : public IReadyProofPublisher {
public:
    // R-07 L2 (S6): only built from a capped handle (`r` = RegistryStore::FromCapped(*db)); declaration order releases
    // the registry engine, then the handle, then the deployment lock.
    SqliteProofPublisher(std::unique_ptr<persist::Database> db, std::unique_ptr<RegistryStore> r,
                         std::unique_ptr<deploy::FileDeployLock> lock)
        : lock_(std::move(lock)), db_(std::move(db)), r_(std::move(r)) {}
    WErr PublishReadyProof(const Fence& f, uint64_t e, uint64_t through, uint32_t ttl) override { return r_->PublishReadyProof(f, e, through, ttl); }
private:
    std::unique_ptr<deploy::FileDeployLock> lock_;  // destroyed after registry engine and actual DB handle
    std::unique_ptr<persist::Database> db_;
    std::unique_ptr<RegistryStore> r_;
};

#ifdef MMO_HAVE_POSTGRES
// Each returned store connection holds shared deployment K itself, with qualified transaction fencing and
// reconnect binding/identity/profile checks. The temporary dedicated lock session can close after open.
// Schema17 (party-PG lane): options.party17 opens exactly 17 (DbMode::V17: version 17 + the Exp16 contract at 17 + the
// party17 contract, a v16 schema is refused BelowRequired); OFF: the unchanged exact-16 open.
// R-07 L3 (DESIGN.md D1): `expected` receives the fence expectation of the CONFIGURED target; every caller passes it
// to the AdoptCapped* adopter, which then refuses a fence for any other deployment/schema.
std::unique_ptr<pg::Conn> OpenExp16Pg(const std::string& conninfo, const StoreOptions& options, pg::CapExpect& expected,
                                      std::string& error)
{
    persist::PgTarget target;
    if (!persist::ParsePgRuntimeTarget(conninfo, options.dbInstanceId, target, error)) return nullptr;
    expected = persist::ExpectFenceOf(target);
    deploy::LockStatus status;
    auto session = persist::DeploymentSession::Acquire(target, deploy::LockMode::Shared, status, error);
    if (!session) {
        // R-34: a deployment key held exclusively elsewhere is LockBusy (retry later), not a generic failure.
        if (status == deploy::LockStatus::Busy)
            error = std::string(options.party17 ? "Party17 PostgreSQL open refused: " : "Exp16 PostgreSQL open refused: ") +
                    "LockBusy (deployment session: " + error + ")";
        return nullptr;
    }
    persist::OpenRefusal why = persist::OpenRefusal::None;
    auto connection = persist::OpenCappedPg(*session, target,
        persist::CapPolicy{options.party17 ? persist::DbMode::V17 : persist::DbMode::V16,
                           persist::DbIdentity::Exact(options.dbInstanceId), false}, why, error);
    if (!connection)
        error = std::string(options.party17 ? "Party17 PostgreSQL open refused: " : "Exp16 PostgreSQL open refused: ") +
                persist::ToString(why) + " (" + error + ")";
    return connection;
}

class PgProofPublisher final : public IReadyProofPublisher {
public:
    explicit PgProofPublisher(std::unique_ptr<PgRegistryStore> r) : r_(std::move(r)) {}
    WErr PublishReadyProof(const Fence& f, uint64_t e, uint64_t through, uint32_t ttl) override { return r_->PublishReadyProof(f, e, through, ttl); }
private:
    std::unique_ptr<PgRegistryStore> r_;
};
#endif

// Schema16 E3: the Exp16 SQLite open shared by the game and world stores: capped V16 open with the configured exact
// identity under a SHARED deployment lock (persist::OpenCappedAcquire); the caller then validates the handle through
// its store's Open(profile). nullptr + error on any refusal (nothing written: OpenCapped never migrates V16).
std::unique_ptr<persist::Database> OpenExp16Sqlite(const std::string& path, const StoreOptions& options,
                                                   std::unique_ptr<deploy::FileDeployLock>& lock, std::string& error)
{
    if (!persist::ValidDbInstanceId(options.dbInstanceId)) {
        error = "Exp16 profile refused: SQLite needs the exact db_instance_id of the schema-16 database (StoreOptions::dbInstanceId)";
        return nullptr;
    }
    persist::OpenRefusal why = persist::OpenRefusal::None;
    std::string detail;
    // Schema17 (lane D2): --party-awards opens exactly 17 (V17 refuses a v16 file); OFF: the unchanged V16 open.
    const persist::DbMode mode = options.party17 ? persist::DbMode::V17 : persist::DbMode::V16;
    auto db = persist::OpenCappedAcquire(path, persist::CapPolicy{mode, persist::DbIdentity::Exact(options.dbInstanceId), false},
                                         lock, why, detail);
    if (!db) {
        error = std::string(options.party17 ? "Party17 refused: capped V17 open: " : "Exp16 profile refused: capped V16 open: ") +
                persist::ToString(why) + (detail.empty() ? "" : " (" + detail + ")");
        return nullptr;
    }
    return db;
}

// R-07 L2 (option A): the default (Legacy) SQLite open of every store, under a SHARED deployment lock held by the
// store for its lifetime:
//  - no StoreOptions::dbInstanceId (default): OpenCappedAcquire(DbMode::Legacy15, legacy identity, allowCreate):
//    schema exactly 15 and NO identity row (an absent / 0-byte file is created at 15); the no-write production probe
//    runs before sqlite3_open.
//  - a configured (trusted, valid) dbInstanceId: OpenCappedAcquire(DbMode::V15, Exact(id)): an IDENTIFIED v15 file
//    (e.g. after `MMOGameServer --upgrade-schema`, which writes the identity row and prints db_instance_id). Never
//    created, never migrated. A malformed id is refused (never silently ignored).
// The error keeps the C3f gate names (SchemaUpgradeRequired / SchemaTooNew) for the startup diagnostics.
std::unique_ptr<persist::Database> OpenLegacySqlite(const std::string& path, const StoreOptions& options,
                                                    std::unique_ptr<deploy::FileDeployLock>& lock, std::string& error)
{
    persist::OpenRefusal why = persist::OpenRefusal::None;
    std::string detail;
    const bool identified = !options.dbInstanceId.empty();
    if (identified && !persist::ValidDbInstanceId(options.dbInstanceId)) {
        error = "cannot open SQLite database: Io (malformed db_instance_id)";
        return nullptr;
    }
    const persist::CapPolicy policy = identified
        ? persist::CapPolicy{persist::DbMode::V15, persist::DbIdentity::Exact(options.dbInstanceId), false}
        : persist::CapPolicy{persist::DbMode::Legacy15, persist::DbIdentity::Legacy(), true};
    auto db = persist::OpenCappedAcquire(path, policy, lock, why, detail);
    if (!db) {
        const persist::Error gate = why == persist::OpenRefusal::BelowRequired ? persist::Error::SchemaUpgradeRequired
                                  : why == persist::OpenRefusal::AboveCap      ? persist::Error::SchemaTooNew
                                  : why == persist::OpenRefusal::LockBusy      ? persist::Error::LockBusy  // R-34
                                                                               : persist::Error::Io;
        error = std::string("cannot open SQLite database: ") + persist::ToString(gate) +
                (identified ? " (capped V15 open: " : " (capped Legacy15 open: ") +
                persist::ToString(why) + (detail.empty() ? "" : ": " + detail) + ")";
        return nullptr;
    }
    return db;
}

// Schema17 (lane D2 + party-PG lane): party17 is an explicit Exp16 open path on SQLite (OpenCappedAcquire V17) or
// PostgreSQL (OpenCappedPg V17 + the AdoptCappedParty17 adopters). nullptr = allowed.
const char* Party17Refusal(const StoreOptions& options, BackendKind kind)
{
    if (!options.party17) return nullptr;
    if (options.experienceProfile != ExperienceProfile::Exp16) return "party awards refused: the Exp16 profile is required";
    if (kind != BackendKind::Sqlite && kind != BackendKind::Postgres) return "party awards refused: unknown backend";
    return nullptr;
}

} // namespace

std::unique_ptr<IReadyProofPublisher> OpenReadyProofPublisher(const std::string& url, std::string& error)
{
    return OpenReadyProofPublisher(url, StoreOptions{}, error);
}

std::unique_ptr<IReadyProofPublisher> OpenReadyProofPublisher(const std::string& url, const StoreOptions& options,
                                                             std::string& error)
{
    if (options.experienceProfile != ExperienceProfile::Legacy && options.experienceProfile != ExperienceProfile::Exp16) {
        error = "unknown experience profile";
        return nullptr;
    }
    const BackendUrl b = ParseBackendUrl(url);
    if (const char* why = Party17Refusal(options, b.kind)) { error = why; return nullptr; }
    switch (b.kind) {
    case BackendKind::Sqlite: {
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            std::unique_ptr<deploy::FileDeployLock> lock;
            auto db = OpenExp16Sqlite(b.target, options, lock, error);
            if (!db || !(options.party17 ? ValidateParty17Handle(*db, error) : ValidateExp16Handle(*db, error))) return nullptr;
            auto r = RegistryStore::FromCapped(*db, {}, error);
            if (!r) return nullptr;
            return std::make_unique<SqliteProofPublisher>(std::move(db), std::move(r), std::move(lock));
        }
        std::unique_ptr<deploy::FileDeployLock> lock;
        auto db = OpenLegacySqlite(b.target, options, lock, error);
        if (!db) return nullptr;
        auto r = RegistryStore::FromCapped(*db, {}, error);
        if (!r) return nullptr;
        return std::make_unique<SqliteProofPublisher>(std::move(db), std::move(r), std::move(lock));
    }
    case BackendKind::Postgres:
#ifdef MMO_HAVE_POSTGRES
    {
        if (ConninfoHasPassword(b.target)) {
            error = "postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)";
            return nullptr;
        }
        std::string bounded;
        if (!pg::PrepareBoundedConninfo(b.target, bounded, error)) return nullptr;
        std::unique_ptr<PgRegistryStore> r;
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            pg::CapExpect expected;
            auto connection = OpenExp16Pg(bounded, options, expected, error);
            if (!connection) return nullptr;  // retain the actual opener refusal, not a null-adoption diagnosis
            r = options.party17 ? PgRegistryStore::AdoptCappedParty17(std::move(connection), error, {}, &expected)
                                : PgRegistryStore::AdoptCapped(std::move(connection), options.experienceProfile, error, {}, &expected);
        } else r = PgRegistryStore::Open(bounded, options.experienceProfile, error);
        if (!r) return nullptr;
        return std::make_unique<PgProofPublisher>(std::move(r));
    }
#else
        error = "this build has no PostgreSQL backend (configure with libpq / MMO_WITH_POSTGRES=ON)";
        return nullptr;
#endif
    case BackendKind::Invalid:
        break;
    }
    error = "unknown backend url (expected a file path, sqlite:<path> or postgres:<conninfo>)";
    return nullptr;
}

int UpgradePgSchemaCli(const std::string& conninfo, bool confirmedBackup)
{
#ifdef MMO_HAVE_POSTGRES
    std::string error;
    if (ConninfoHasPassword(conninfo)) {
        std::printf("[UPGRADE] FAILED: postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)\n");
        return 1;
    }
    if (!confirmedBackup) {
        std::printf("[UPGRADE] FAILED: --confirm-pg-backup-taken is required (take a PostgreSQL backup first; nothing was "
                    "changed). The flag is only your statement; no backup is verified.\n");
        return 1;
    }
    std::string bounded;
    if (!pg::PrepareBoundedConninfo(conninfo, bounded, error)) { std::printf("[UPGRADE] FAILED: %s\n", error.c_str()); return 1; }
    auto c = pg::Conn::Open(bounded, error);
    if (!c) { std::printf("[UPGRADE] FAILED: cannot connect: %s\n", error.c_str()); return 1; }
    int from = -1;
    if (!UpgradePgSchemaExplicit(*c, confirmedBackup, from, error)) {
        std::printf("[UPGRADE] FAILED: %s\n", error.c_str());
        return 1;
    }
    std::printf("[UPGRADE] OK: PostgreSQL schema %d -> %d (backup NOT verified: operator statement only)\n", from,
                kPgProductionSchemaVersion);
    return 0;
#else
    (void)conninfo;
    (void)confirmedBackup;
    std::printf("[UPGRADE] FAILED: this build has no PostgreSQL backend\n");
    return 1;
#endif
}

std::string RedactConninfo(const std::string& conninfo)
{
    // URI form (scheme://user:secret@host/db?password=...): credentials can hide in several places, so log
    // only the scheme. The factory refuses URI conninfo anyway; this keeps logs safe if one is ever printed.
    if (size_t p = conninfo.find("://"); p != std::string::npos) return conninfo.substr(0, p) + "://***";
    // conninfo is "key=value key='quoted value' ..."; drop the password pair, keep everything else.
    std::string out;
    size_t i = 0;
    while (i < conninfo.size()) {
        while (i < conninfo.size() && std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
        size_t start = i;
        while (i < conninfo.size() && conninfo[i] != '=' && !std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
        std::string key = conninfo.substr(start, i - start);
        while (i < conninfo.size() && std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
        if (i < conninfo.size() && conninfo[i] == '=') {
            ++i;
            while (i < conninfo.size() && std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
            if (i < conninfo.size() && conninfo[i] == '\'') {
                ++i;
                while (i < conninfo.size() && conninfo[i] != '\'') i += (conninfo[i] == '\\' && i + 1 < conninfo.size()) ? 2 : 1;
                ++i;
            } else {
                // libpq allows backslash-escaped characters (including spaces) in unquoted values.
                while (i < conninfo.size() && !std::isspace(static_cast<unsigned char>(conninfo[i])))
                    i += (conninfo[i] == '\\' && i + 1 < conninfo.size()) ? 2 : 1;
            }
        }
        std::string lower;
        for (char ch : key) lower.push_back(char(std::tolower(static_cast<unsigned char>(ch))));
        if (key.empty()) continue;
        if (!out.empty()) out.push_back(' ');
        out += (lower == "password") ? "password=***" : conninfo.substr(start, std::min(i, conninfo.size()) - start);
    }
    return out;
}

bool ConninfoHasPassword(const std::string& conninfo)
{
    std::string lower;
    for (char ch : conninfo) lower.push_back(char(std::tolower(static_cast<unsigned char>(ch))));
    // URI forms (postgresql://user:pw@host) are refused outright: the factory accepts keyword conninfo only.
    if (lower.find("://") != std::string::npos) return true;
    // Any "password" keyword, however spaced or quoted, counts; scanning raw text avoids parser disagreements.
    return lower.find("password") != std::string::npos;
}

namespace {
class OwnedCappedSqlite final : public CappedSqliteHandle {
public:
    OwnedCappedSqlite(std::unique_ptr<persist::Database> db, std::unique_ptr<deploy::FileDeployLock> lock)
        : lock_(std::move(lock)), db_(std::move(db)) {}
    ::sqlite3* Handle() const override { return db_ ? db_->Handle() : nullptr; }
private:
    std::unique_ptr<deploy::FileDeployLock> lock_;  // destroyed after the connection
    std::unique_ptr<persist::Database> db_;
};
}  // namespace

std::unique_ptr<CappedSqliteHandle> OpenCappedSqliteHandle(const std::string& url, const StoreOptions& options,
                                                           std::string& error)
{
    const BackendUrl b = ParseBackendUrl(url);
    if (b.kind != BackendKind::Sqlite) { error = "not a SQLite backend"; return nullptr; }
    if (const char* why = Party17Refusal(options, b.kind)) { error = why; return nullptr; }
    std::unique_ptr<deploy::FileDeployLock> lock;
    std::unique_ptr<persist::Database> db;
    if (options.experienceProfile == ExperienceProfile::Exp16) db = OpenExp16Sqlite(b.target, options, lock, error);
    else if (options.experienceProfile == ExperienceProfile::Legacy) db = OpenLegacySqlite(b.target, options, lock, error);
    else { error = "unknown experience profile"; return nullptr; }
    if (!db || !db->Handle()) return nullptr;
    return std::make_unique<OwnedCappedSqlite>(std::move(db), std::move(lock));
}

std::unique_ptr<IWorldStore> OpenWorldStore(const std::string& url, std::string& error)
{
    return OpenWorldStore(url, StoreOptions{}, error);
}

std::unique_ptr<IWorldStore> OpenWorldStore(const std::string& url, const StoreOptions& options, std::string& error)
{
    const BackendUrl b = ParseBackendUrl(url);
    if (const char* why = Party17Refusal(options, b.kind)) { error = why; return nullptr; }
    switch (b.kind) {
    case BackendKind::Sqlite: {
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            std::unique_ptr<deploy::FileDeployLock> lock;
            auto db16 = OpenExp16Sqlite(b.target, options, lock, error);
            if (!db16) return nullptr;
            std::unique_ptr<WorldStore> ws = options.party17 ? WorldStore::OpenParty17(*db16, error)
                                                             : WorldStore::Open(*db16, ExperienceProfile::Exp16, error);
            if (!ws) return nullptr;
            auto st = std::make_unique<OwnedSqliteStore>(std::move(db16), std::move(ws), std::move(lock));
            st->SetRequireRegistration(options.requireRegistration);
            return st;
        }
        if (options.experienceProfile != ExperienceProfile::Legacy) { error = "unknown experience profile"; return nullptr; }
        // R-07 L2 (S5): capped Legacy15 open, then the strict WorldStore::OpenCapped (refuses an uncapped / lost handle).
        std::unique_ptr<deploy::FileDeployLock> lock;
        auto db = OpenLegacySqlite(b.target, options, lock, error);
        if (!db) return nullptr;
        std::unique_ptr<WorldStore> ws = WorldStore::OpenCapped(*db, ExperienceProfile::Legacy, error);
        if (!ws) return nullptr;
        auto st = std::make_unique<OwnedSqliteStore>(std::move(db), std::move(ws), std::move(lock));
        st->SetRequireRegistration(options.requireRegistration);
        return st;
    }
    case BackendKind::Postgres:
#ifdef MMO_HAVE_POSTGRES
        if (ConninfoHasPassword(b.target)) {
            error = "postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)";
            return nullptr;
        }
    {
        std::string bounded;
        if (!pg::PrepareBoundedConninfo(b.target, bounded, error)) return nullptr;
        std::unique_ptr<PgWorldStore> st;
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            pg::CapExpect expected;
            auto connection = OpenExp16Pg(bounded, options, expected, error);
            if (!connection) return nullptr;
            st = options.party17 ? PgWorldStore::AdoptCappedParty17(std::move(connection), error, &expected)
                                 : PgWorldStore::AdoptCapped(std::move(connection), options.experienceProfile, error, &expected);
        } else st = PgWorldStore::Open(bounded, options.experienceProfile, error);  // schema16 E1: profile-validated
        if (st) st->SetRequireRegistration(options.requireRegistration);
        return st;
    }
#else
        error = "this build has no PostgreSQL backend (configure with libpq / MMO_WITH_POSTGRES=ON)";
        return nullptr;
#endif
    case BackendKind::Invalid:
        break;
    }
    error = "unknown backend url (expected a file path, sqlite:<path> or postgres:<conninfo>)";
    return nullptr;
}

std::unique_ptr<persist::IGameStore> OpenGameStore(const std::string& url, uint32_t kdfIterations, std::string& error)
{
    return OpenGameStore(url, kdfIterations, StoreOptions{}, error);
}

std::unique_ptr<persist::IGameStore> OpenGameStore(const std::string& url, uint32_t kdfIterations, const StoreOptions& options,
                                                   std::string& error)
{
    const BackendUrl b = ParseBackendUrl(url);
    if (const char* why = Party17Refusal(options, b.kind)) { error = why; return nullptr; }
    switch (b.kind) {
    case BackendKind::Sqlite: {
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            // Schema16 E3: same capped V16 open + the same validation as the world store (OpenProfile(Exp16)).
            std::unique_ptr<deploy::FileDeployLock> lock;
            auto db16 = OpenExp16Sqlite(b.target, options, lock, error);
            if (!db16) return nullptr;
            auto st = options.party17
                ? persist::SqliteGameStore::OpenParty17(std::move(db16), kdfIterations, error, std::move(lock))
                : persist::SqliteGameStore::OpenProfile(std::move(db16), ExperienceProfile::Exp16, kdfIterations, error, std::move(lock));
            if (!st) return nullptr;
            st->SetRequireRegistration(options.requireRegistration);
            return st;
        }
        if (options.experienceProfile != ExperienceProfile::Legacy) { error = "unknown experience profile"; return nullptr; }
        // R-07 L2 (S1): capped Legacy15 open adopted by the strict FromCapped (the store owns the lock).
        std::unique_ptr<deploy::FileDeployLock> lock;
        auto db = OpenLegacySqlite(b.target, options, lock, error);
        if (!db) return nullptr;
        auto st = persist::SqliteGameStore::FromCapped(std::move(db), kdfIterations, std::move(lock));
        if (!st) { error = "cannot open SQLite database: Io (FromCapped refused the Legacy15 handle)"; return nullptr; }
        st->SetRequireRegistration(options.requireRegistration);
        return st;
    }
    case BackendKind::Postgres:
#ifdef MMO_HAVE_POSTGRES
        if (ConninfoHasPassword(b.target)) {
            error = "postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)";
            return nullptr;
        }
    {
        std::string bounded;
        if (!pg::PrepareBoundedConninfo(b.target, bounded, error)) return nullptr;
        std::unique_ptr<PgGameStore> st;
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            pg::CapExpect expected;
            auto connection = OpenExp16Pg(bounded, options, expected, error);
            if (!connection) return nullptr;
            st = options.party17 ? PgGameStore::AdoptCappedParty17(std::move(connection), kdfIterations, error, &expected)
                                 : PgGameStore::AdoptCapped(std::move(connection), kdfIterations, 16, options.experienceProfile, error, &expected);
        } else st = PgGameStore::Open(bounded, kdfIterations, options.experienceProfile, error);  // schema16 E3: profile-validated
        if (st) st->SetRequireRegistration(options.requireRegistration);
        return st;
    }
#else
        (void)kdfIterations;
        error = "this build has no PostgreSQL backend (configure with libpq / MMO_WITH_POSTGRES=ON)";
        return nullptr;
#endif
    case BackendKind::Invalid:
        break;
    }
    error = "unknown backend url (expected a file path, sqlite:<path> or postgres:<conninfo>)";
    return nullptr;
}

std::unique_ptr<social::ISocialStore> OpenSocialStore(const std::string& url, const social::SocialConfig& config,
                                                      const StoreOptions& options, std::string& error)
{
    social::SocialConfig cfg = config;
    cfg.requireRegistration = options.requireRegistration;
    if (options.experienceProfile != ExperienceProfile::Legacy && options.experienceProfile != ExperienceProfile::Exp16) {
        error = "unknown experience profile";
        return nullptr;
    }
    if (!social::Validate(cfg)) { error = "invalid social store configuration"; return nullptr; }
    if (options.party17) { error = "party awards refused: the social store has no schema-17 open path"; return nullptr; }
    const BackendUrl b = ParseBackendUrl(url);
    switch (b.kind) {
    case BackendKind::Sqlite:
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            std::unique_ptr<deploy::FileDeployLock> lock;
            auto db = OpenExp16Sqlite(b.target, options, lock, error);
            if (!db) return nullptr;
            return SqliteSocialStore::OpenProfile(std::move(db), options.experienceProfile, cfg, error, std::move(lock));
        }
        {
            // R-07 L2 (S3): capped Legacy15 open adopted by the strict FromCapped (the store owns the lock).
            std::unique_ptr<deploy::FileDeployLock> lock;
            auto db = OpenLegacySqlite(b.target, options, lock, error);
            if (!db) return nullptr;
            return SqliteSocialStore::FromCapped(std::move(db), cfg, error, std::move(lock));
        }
    case BackendKind::Postgres:
#ifdef MMO_HAVE_POSTGRES
    {
        if (ConninfoHasPassword(b.target)) {
            error = "postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)";
            return nullptr;
        }
        std::string bounded;
        if (!pg::PrepareBoundedConninfo(b.target, bounded, error)) return nullptr;
        if (options.experienceProfile == ExperienceProfile::Exp16) {
            pg::CapExpect expected;
            auto connection = OpenExp16Pg(bounded, options, expected, error);
            if (!connection) return nullptr;
            return PgSocialStore::AdoptCapped(std::move(connection), options.experienceProfile, cfg, error, &expected);
        }
        return PgSocialStore::Open(bounded, options.experienceProfile, cfg, error);
    }
#else
        error = "this build has no PostgreSQL backend (configure with libpq / MMO_WITH_POSTGRES=ON)";
        return nullptr;
#endif
    case BackendKind::Invalid:
        break;
    }
    error = "unknown backend url (expected a file path, sqlite:<path> or postgres:<conninfo>)";
    return nullptr;
}

} // namespace mmo::store
