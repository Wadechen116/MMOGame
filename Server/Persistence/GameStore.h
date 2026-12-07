#pragma once
// IGameStore: backend-neutral game data (accounts, characters, guilds). Owner: Claude lane.
// Implementations: SqliteGameStore (single PC / tests) and PgGameStore (PostgreSQL, multi-PC).
// Every implementation has the SAME semantics and error codes as the SQLite repos in Persistence.h:
// - CreateAccount: InvalidInput (username 3..31 [A-Za-z0-9_], password 6..63 bytes), UsernameTaken (case-insensitive).
// - VerifyLogin: InvalidCredentials for unknown user AND wrong password (dummy-hash timing); weaker hashes are
//   upgraded best-effort on success; crypto failure -> Io.
// - CreateCharacter: InvalidInput, NameTaken (case-insensitive), ForeignKey (unknown account).
// - LoadCharacter / SaveCharacter / AddGold: NotFound; Save refuses snapshots older than the stored data_version
//   (StaleSnapshot); AddGold below zero -> InvalidInput.
// - Guilds: NameTaken, AlreadyInGuild, GuildFull, NotFound (guild), ForeignKey (character), NotInGuild.
// - OUTCOME UNKNOWN: Error::Io from any mutation (CreateAccount, CreateCharacter, SaveCharacter,
//   SaveCharacterAndCreateGuild, AddGold, CreateGuild, AddGuildMember, RemoveGuildMember, SetGuildRank,
//   TransferGuildLeader) means the write may or may not have committed (e.g. the COMMIT reply was lost).
//   Stores never retry internally. Callers must NOT compensate (e.g. refund gold); hold the character and
//   reload it from the DB instead.
// One instance = one connection = one thread.
#include "Persistence.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace mmo::persist {

class IGameStore {
public:
    virtual ~IGameStore() = default;

    virtual int SchemaVersion() const = 0;

    virtual Result<AccountId> CreateAccount(const std::string& username, const std::string& password) = 0;
    virtual Result<AccountId> VerifyLogin(const std::string& username, const std::string& password) = 0;

    virtual Result<CharacterId> CreateCharacter(AccountId account, const std::string& name, int32_t classId) = 0;
    virtual Result<std::vector<CharacterRecord>> ListCharacters(AccountId account) = 0;  // without inventory/equipment
    virtual Result<CharacterRecord> LoadCharacter(CharacterId id) = 0;
    virtual Result<Unit> SaveCharacter(const CharacterRecord& rec) = 0;
    virtual Result<Unit> AddGold(CharacterId id, int64_t delta) = 0;

    virtual Result<GuildId> CreateGuild(CharacterId leader, const std::string& name) = 0;
    // Saves `rec` and creates the guild led by rec.id in ONE transaction: both happen or neither.
    virtual Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName) = 0;
    virtual Result<Unit> AddGuildMember(GuildId guild, CharacterId member, size_t maxMembers = SIZE_MAX) = 0;
    virtual Result<Unit> RemoveGuildMember(GuildId guild, CharacterId member) = 0;  // leader -> disband
    virtual Result<Unit> SetGuildRank(GuildId guild, CharacterId member, GuildRank rank) = 0;
    virtual Result<Unit> TransferGuildLeader(GuildId guild, CharacterId newLeader) = 0;
    virtual Result<GuildRecord> LoadGuild(GuildId guild) = 0;
    virtual Result<GuildId> FindGuildByCharacter(CharacterId c) = 0;  // NotInGuild
};

} // namespace mmo::persist
