#pragma once
// SQLite backend of IGameStore: owns a Database and delegates to the repos in Persistence.h.
#include "GameStore.h"

#include <memory>
#include <string>

namespace mmo::persist {

class SqliteGameStore final : public IGameStore {
public:
    // Opens (creates/migrates) the database file. kdfIterations: PBKDF2 work factor for new/rehashed passwords.
    static Result<std::unique_ptr<SqliteGameStore>> Open(const std::string& path, uint32_t kdfIterations = 600000);

    int SchemaVersion() const override { return db_->SchemaVersion(); }
    Result<AccountId> CreateAccount(const std::string& u, const std::string& p) override { return accounts_.Create(u, p); }
    Result<AccountId> VerifyLogin(const std::string& u, const std::string& p) override { return accounts_.VerifyLogin(u, p); }
    Result<CharacterId> CreateCharacter(AccountId a, const std::string& n, int32_t c) override { return chars_.Create(a, n, c); }
    Result<std::vector<CharacterRecord>> ListCharacters(AccountId a) override { return chars_.ListByAccount(a); }
    Result<CharacterRecord> LoadCharacter(CharacterId id) override { return chars_.Load(id); }
    Result<Unit> SaveCharacter(const CharacterRecord& r) override { return chars_.Save(r); }
    Result<Unit> AddGold(CharacterId id, int64_t d) override { return chars_.AddGold(id, d); }
    Result<GuildId> CreateGuild(CharacterId l, const std::string& n) override { return guilds_.Create(l, n); }
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName) override;
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t max) override { return guilds_.AddMember(g, m, max); }
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m) override { return guilds_.RemoveMember(g, m); }
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r) override { return guilds_.SetRank(g, m, r); }
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m) override { return guilds_.TransferLeader(g, m); }
    Result<GuildRecord> LoadGuild(GuildId g) override { return guilds_.Load(g); }
    Result<GuildId> FindGuildByCharacter(CharacterId c) override { return guilds_.FindByCharacter(c); }

    Database& Db() { return *db_; }  // tests only

private:
    SqliteGameStore(std::unique_ptr<Database> db, uint32_t kdf)
        : db_(std::move(db)), accounts_(*db_, kdf), chars_(*db_), guilds_(*db_) {}
    std::unique_ptr<Database> db_;
    AccountRepo accounts_;  // caches the dummy hash for login timing
    CharacterRepo chars_;
    GuildRepo guilds_;
};

} // namespace mmo::persist
