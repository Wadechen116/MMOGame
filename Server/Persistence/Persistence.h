#pragma once
// Public persistence API for the game server (SQLite-backed DAL).
// Owner: Claude lane (Server/Persistence/**). C++17, no Windows dependencies.
// Thread model: one Database per thread; repos borrow the Database and must not outlive it.
#include <cstddef>
#include <cstdint>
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
};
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

class Database {
public:
    // Opens (creates if missing) the file, enables WAL + foreign_keys, applies migrations.
    static Result<std::unique_ptr<Database>> Open(const std::string& path);
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    int SchemaVersion() const;
    sqlite3* Handle() const { return db_; }
    std::string LastErrorMessage() const;

private:
    explicit Database(sqlite3* db) : db_(db) {}
    Error Migrate();
    sqlite3* db_;
};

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

private:
    Database& db_;
    uint32_t iterations_;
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

private:
    Database& db_;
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
