#pragma once
// PostgreSQL backend of IGameStore (owner: Claude lane). Same semantics and error codes as SqliteGameStore.
// - Unique violations are mapped by constraint/index name (ux_accounts_username, ux_characters_name,
//   ux_guilds_name, guild_members_character_id_key); 23503 -> ForeignKey, 23514 -> InvalidInput, else Io.
// - Case-insensitive names via lower(); reads of a character/guild run in REPEATABLE READ READ ONLY.
// - SaveCharacter locks the character row (FOR UPDATE) before the data_version check; AddGuildMember locks the
//   guild row before counting members, so concurrent joins cannot exceed maxMembers.
// One instance = one connection = one thread.
#include "GameStore.h"
#include "PgConn.h"

#include <memory>
#include <string>

namespace mmo::store {

class PgGameStore final : public persist::IGameStore {
public:
    // conninfo without password (libpq takes it from PGPASSWORD / PGPASSFILE). Applies the PG schema if needed.
    static std::unique_ptr<PgGameStore> Open(const std::string& conninfo, uint32_t kdfIterations, std::string& error);

    int SchemaVersion() const override { return schemaVersion_; }
    persist::Result<persist::AccountId> CreateAccount(const std::string& username, const std::string& password) override;
    persist::Result<persist::AccountId> VerifyLogin(const std::string& username, const std::string& password) override;
    persist::Result<persist::CharacterId> CreateCharacter(persist::AccountId account, const std::string& name, int32_t classId) override;
    persist::Result<std::vector<persist::CharacterRecord>> ListCharacters(persist::AccountId account) override;
    persist::Result<persist::CharacterRecord> LoadCharacter(persist::CharacterId id) override;
    persist::Result<persist::Unit> SaveCharacter(const persist::CharacterRecord& rec) override;
    persist::Result<persist::Unit> AddGold(persist::CharacterId id, int64_t delta) override;
    persist::Result<persist::GuildId> CreateGuild(persist::CharacterId leader, const std::string& name) override;
    persist::Result<persist::GuildId> SaveCharacterAndCreateGuild(const persist::CharacterRecord& rec, const std::string& guildName) override;
    persist::Result<persist::Unit> AddGuildMember(persist::GuildId guild, persist::CharacterId member, size_t maxMembers) override;
    persist::Result<persist::Unit> RemoveGuildMember(persist::GuildId guild, persist::CharacterId member) override;
    persist::Result<persist::Unit> SetGuildRank(persist::GuildId guild, persist::CharacterId member, persist::GuildRank rank) override;
    persist::Result<persist::Unit> TransferGuildLeader(persist::GuildId guild, persist::CharacterId newLeader) override;
    persist::Result<persist::GuildRecord> LoadGuild(persist::GuildId guild) override;
    persist::Result<persist::GuildId> FindGuildByCharacter(persist::CharacterId c) override;

    pg::Conn& Connection() { return *conn_; }  // tests only

private:
    PgGameStore(std::unique_ptr<pg::Conn> c, uint32_t kdf, int version) : conn_(std::move(c)), iterations_(kdf), schemaVersion_(version) {}
    std::unique_ptr<pg::Conn> conn_;
    uint32_t iterations_;
    int schemaVersion_;
    std::string dummyHash_;
};

} // namespace mmo::store
