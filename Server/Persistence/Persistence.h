#pragma once
// Public persistence API for the game server (SQLite-backed DAL).
// Owner: Claude lane (Server/Persistence/**). C++17, no Windows dependencies.
// Thread model: one Database per thread; repos borrow the Database and must not outlive it.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <variant>
#include <vector>

struct sqlite3;

namespace mmo::persist {

enum class Error {
    Ok = 0,
    InvalidInput,
    UsernameTaken,
    InvalidCredentials,
    NameTaken,
    NotFound,
    ForeignKey,
    AlreadyInGuild,
    NotInGuild,
    GuildFull,
    StaleSnapshot,  // character snapshot older than a grant committed in the DB: reload, do not retry as-is
    Io,
    // Character lease fencing (schema v5). Appended: existing values keep their numbering.
    NotOwner,       // the character lease belongs to another node/boot/epoch (taken over): stop writing it
    LeaseExpired,   // this owner's character lease has expired by the DB clock: stop writing it
    LeaseHeld,      // acquire refused: another owner's character lease is still valid (online elsewhere)
    // Registration enforcement (StoreOptions::requireRegistration). Appended: existing values keep their numbering.
    Unregistered,   // lease acquire/renew refused: the owner boot is not the active registration of an enabled Map node
    // Guild actor authorization (fenced SetGuildRank / TransferGuildLeader). Appended: existing values keep their numbering.
    NotAuthorized,  // the fenced actor is not (or no longer) permitted to perform this guild change: nothing changed
    // Durable operation ids (schema v9). Appended: existing values keep their numbering.
    OpConflict,     // CharacterOp id already applied for this character with a DIFFERENT fingerprint: nothing changed
    // Op id counter (PersistenceService). Appended: existing values keep their numbering.
    OpIdsExhausted, // this process used all 2^32-1 op ids: the write was NOT attempted; the process must fail-stop
    // Map-transfer handoff tickets (schema v12). Appended: existing values keep their numbering. Deliberately generic.
    TicketInvalid,  // unknown / wrong / invalidated ticket, or not valid for this destination or character state
    TicketExpired,  // the ticket's DB-clock expiry has passed
    TicketConsumed, // the ticket was already claimed by another client attempt (or finalized)
    // Capped open (v15 phase 3 C1). Appended: existing values keep their numbering. NOT a domain refusal: the
    // per-transaction guard of a capped handle saw a schema version or db identity that no longer matches the
    // CapToken (or the handle is already poisoned). Nothing was written; the process must stop using the DB.
    OwnershipLost,
    // Production schema gate (C3f, R-09). Appended: existing values keep their numbering. Both are returned by a
    // DEFAULT (production) open BEFORE any write (no journal-mode change, no PRAGMA/schema write, no DDL).
    SchemaTooNew,           // kProductionSchemaVersion < schema <= build latest (a db above the build latest stays Io)
    SchemaUpgradeRequired,  // 0 < schema < kProductionSchemaVersion: never auto-migrated; run
                            // `MMOGameServer --upgrade-schema <db> --backup-dir <dir>` (backup + explicit migration)
    // R-34. Appended: existing values keep their numbering. Returned by an open (PersistenceService::Start) whose capped
    // open was refused because a lock was busy: the deployment lock / key is held in a conflicting mode, or the PG
    // schema serializer S was not granted within lock_timeout (SQLSTATE 55P03). Nothing was opened or written; retry
    // later. Distinct from Io (a real I/O / connection failure).
    LockBusy,
};

// Production schema (C3f, R-09): a default open creates a FRESH database at this version and opens a database at
// exactly this version; an existing older database is refused (SchemaUpgradeRequired), never silently upgraded.
constexpr int kProductionSchemaVersion = 15;
// Schema16 step B: the EXP64 schema (mmo_exp_profile, mmo_exp16_migration, characters.exp_curve_version + level
// 1..1000, world_kills after-values + legacy_v15 marker). The build KNOWS it (latest = 16) but never reaches it by
// itself: Database::Open / Migrate / OpenAtVersionForTest stop at kProductionSchemaVersion and refuse a v16 file
// (SchemaTooNew). Only the explicit offline seam (CappedOpen.h offline::MigrateV15ToV16 / InitFresh(16)) writes 16.
constexpr int kExp64SchemaVersion = 16;
static_assert(kExp64SchemaVersion == kProductionSchemaVersion + 1, "EXP64 schema is the step after production");
const char* ToString(Error e);

template <typename T>
class Result {
public:
    Result(T value) : v_(std::move(value)) {}
    Result(Error e) : v_(e) {}
    bool ok() const { return std::holds_alternative<T>(v_); }
    explicit operator bool() const { return ok(); }
    const T& value() const { return std::get<T>(v_); }
    T& value() { return std::get<T>(v_); }
    Error error() const { return ok() ? Error::Ok : std::get<Error>(v_); }

private:
    std::variant<T, Error> v_;
};

using AccountId = int64_t;
using CharacterId = int64_t;
using GuildId = int64_t;
struct Unit {};

// R-07 L2: tag of the raw-handle (uncapped) constructors of WorldStore / PartyAuthorityStore / RegistryStore. Tests
// only: production opens through OpenCappedAcquire and the strict adopters (WorldStore::OpenCapped,
// PartyAuthorityStore::FromCapped, RegistryStore::FromCapped), which refuse uncapped / ownership-lost handles.
struct RawHandleForTest { explicit RawHandleForTest() = default; };
inline constexpr RawHandleForTest kRawHandleForTest{};

class Database {
public:
    // Opens (creates if missing) the file, enables WAL + foreign_keys. A fresh/empty file is created at
    // kProductionSchemaVersion; an existing file must already be at it: 0 < v < production -> SchemaUpgradeRequired,
    // production < v <= latest -> SchemaTooNew, v > latest -> Io. Refusals happen in a header probe BEFORE
    // sqlite3_open, so nothing is written.
    static Result<std::unique_ptr<Database>> Open(const std::string& path);
    // Tests only: like Open but applies migrations only up to schema `version` (upgrade tests build old schemas).
    // version <= kProductionSchemaVersion (16 -> InvalidInput); an existing file above production -> SchemaTooNew.
    static Result<std::unique_ptr<Database>> OpenAtVersionForTest(const std::string& path, int version);
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    int SchemaVersion() const;
    sqlite3* Handle() const { return db_; }
    std::string LastErrorMessage() const;
    // True once the per-transaction cap guard of this handle failed (sticky). Always false for uncapped handles.
    bool OwnershipLost() const;
    // R-07: true iff a CapToken is installed on this handle (persist::OpenCapped*), lost or not. Offline-seam and
    // default-open handles are uncapped. FromCapped adopters require IsCapped() && !OwnershipLost().
    bool IsCapped() const;

private:
    friend class CapOpenAccess;  // CappedOpen.cpp: OpenCapped + offline seam construct handles directly
    explicit Database(sqlite3* db) : db_(db) {}
    // -1 = production (fresh 0 -> kProductionSchemaVersion; other versions refused). An explicit target above
    // kProductionSchemaVersion is InvalidInput and a file above it is SchemaTooNew: Migrate NEVER writes schema 16.
    Error Migrate(int target = -1);
    static Result<std::unique_ptr<Database>> OpenImpl(const std::string& path, int target);
    sqlite3* db_;
};

namespace detail {
// Per-transaction cap guard (v15 phase 3 R1 §3.1). Call right after a TOP-LEVEL BEGIN / outermost SAVEPOINT on h.
// Uncapped handle (no CapToken installed): true, no query. Capped handle: reads PRAGMA user_version and the
// mmo_db_identity row inside that transaction and compares them with the CapToken; any mismatch or read error marks
// the handle lost (sticky) and returns false. A lost handle returns false without querying. The caller must then
// roll back and report OwnershipLost (never a domain error, never a retry on the same handle).
bool CapGuardCheck(sqlite3* h);
bool CapOwnershipLost(sqlite3* h);  // sticky flag only, no query
bool CapInstalled(sqlite3* h);      // R-07: a CapToken is installed (lost or not), no query
}  // namespace detail

class AccountRepo {
public:
    // kdfIterations: PBKDF2 work factor for new/rehashed passwords (default crypto::kDefaultIterations).
    explicit AccountRepo(Database& db, uint32_t kdfIterations = 600000) : db_(db), iterations_(kdfIterations) {}
    // Username: 3..31 chars [A-Za-z0-9_], unique case-insensitive. Password: 6..63 bytes.
    Result<AccountId> Create(const std::string& username, const std::string& password);
    // Same error (InvalidCredentials) for unknown user and wrong password.
    // On success, a hash weaker than kdfIterations is transparently upgraded.
    // Crypto backend failure -> Io (fail closed). Expensive: call from the persistence worker, never the game tick.
    Result<AccountId> VerifyLogin(const std::string& username, const std::string& password);
    // Split auth (lane loginpool): the DB-only halves of Create / VerifyLogin; KDF done by the caller.
    struct Lookup { bool found = false; AccountId id = 0; std::string hash; };
    Result<Lookup> LookupLogin(const std::string& username);
    Result<Unit> ReplaceHash(AccountId id, const std::string& expected, const std::string& fresh);
    Result<AccountId> CreateWithHash(const std::string& username, const std::string& hash);
    uint32_t Iterations() const { return iterations_; }
    // Test seam only: runs after the password is verified and the new hash computed, before the rehash Txn.
    void SetBeforeRehashHookForTest(std::function<void()> f) { beforeRehashForTest_ = std::move(f); }

private:
    Database& db_;
    uint32_t iterations_;
    std::function<void()> beforeRehashForTest_;
    std::string dummyHash_;
};

struct InventorySlot {
    int32_t slot = 0;
    int32_t itemId = 0;
    int32_t count = 0;
    bool operator==(const InventorySlot& o) const { return slot == o.slot && itemId == o.itemId && count == o.count; }
};

struct EquipmentSlot {
    int32_t equipSlot = 0;
    int32_t itemId = 0;
    bool operator==(const EquipmentSlot& o) const { return equipSlot == o.equipSlot && itemId == o.itemId; }
};

struct CharacterRecord {
    CharacterId id = 0;
    AccountId accountId = 0;
    std::string name;
    int32_t classId = 0;
    int32_t level = 1;
    int64_t exp = 0;
    int32_t hp = 0;
    int32_t mp = 0;
    int64_t gold = 0;
    int32_t mapId = 0;
    float x = 0, y = 0;
    int32_t str = 0, dex = 0, intel = 0, vit = 0;
    std::vector<InventorySlot> inventory;   // ordered by slot
    std::vector<EquipmentSlot> equipment;   // ordered by equipSlot
    int64_t dataVersion = 0;                // see characters.data_version; Save refuses older snapshots
    // Lane outbox (R-64): town Buy / Sell op ids whose delivery (gold + inventory) this snapshot carries. Save flips
    // their town_outbox.delivered flag in the SAME transaction (TownOutboxMark.h); empty = no town SQL at all.
    // Never loaded (Load leaves it empty); PostgreSQL refuses a non-empty list (town is SQLite-only).
    std::vector<std::string> townDeliveredOps;
};

class CharacterRepo {
public:
    explicit CharacterRepo(Database& db) : db_(db) {}
    // Name: 2..15 chars [A-Za-z0-9_], unique case-insensitive. classId 0..15.
    Result<CharacterId> Create(AccountId account, const std::string& name, int32_t classId);
    Result<std::vector<CharacterRecord>> ListByAccount(AccountId account);  // rows without inventory/equipment
    Result<CharacterRecord> Load(CharacterId id);
    // Atomic: character row + full replacement of inventory and equipment, all or nothing.
    Result<Unit> Save(const CharacterRecord& rec);
    // Atomic gold += delta; InvalidInput if the result would be negative.
    Result<Unit> AddGold(CharacterId id, int64_t delta);
    // Schema16 E3: set ONCE by SqliteGameStore::OpenProfile(Exp16) after the v16 validation, never per request.
    // Exp16: Load / ListByAccount also read characters.exp_curve_version and refuse (Io, nothing returned) a row that
    // is not curve 16, level 1..1000, exp 0..INT64_MAX stored as INTEGER (no REAL/TEXT coercion, no truncation).
    // Legacy (default): the SQL and behaviour are unchanged.
    void SetExp16Profile(bool on) { exp16_ = on; }
    bool Exp16Profile() const { return exp16_; }

private:
    Database& db_;
    bool exp16_ = false;
};

enum class GuildRank : int32_t { Member = 0, Officer = 1, Leader = 2 };

struct GuildMember {
    CharacterId characterId = 0;
    std::string name;
    GuildRank rank = GuildRank::Member;
};

struct GuildRecord {
    GuildId id = 0;
    std::string name;
    CharacterId leaderId = 0;
    std::vector<GuildMember> members;  // ordered by rank desc, then characterId
};

class GuildRepo {
public:
    explicit GuildRepo(Database& db) : db_(db) {}
    // Name: 2..15 chars [A-Za-z0-9_], unique case-insensitive. Leader joins as GuildRank::Leader.
    Result<GuildId> Create(CharacterId leader, const std::string& name);  // AlreadyInGuild, NameTaken, ForeignKey
    Result<Unit> AddMember(GuildId guild, CharacterId member, size_t maxMembers = SIZE_MAX);  // AlreadyInGuild, GuildFull, NotFound, ForeignKey
    // R-31: AddMember that also requires `inviter` to be a current Leader/Officer of `guild`, in the same write
    // transaction (inviter not a member -> NotInGuild, rank Member -> NotAuthorized).
    Result<Unit> AddMemberByInvite(GuildId guild, CharacterId member, CharacterId inviter, size_t maxMembers);
    // Removing the leader disbands the guild (all members removed). Character not in that guild -> NotInGuild.
    Result<Unit> RemoveMember(GuildId guild, CharacterId member);
    // Rank change for non-leader to Member/Officer. Leadership transfer: TransferLeader.
    Result<Unit> SetRank(GuildId guild, CharacterId member, GuildRank rank);
    Result<Unit> TransferLeader(GuildId guild, CharacterId newLeader);
    Result<GuildRecord> Load(GuildId guild);
    Result<GuildId> FindByCharacter(CharacterId c);                         // NotInGuild

private:
    Database& db_;
};

} // namespace mmo::persist
