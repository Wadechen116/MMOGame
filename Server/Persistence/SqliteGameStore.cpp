#include "SqliteGameStore.h"

#include "sqlite3.h"

namespace mmo::persist {

Result<std::unique_ptr<SqliteGameStore>> SqliteGameStore::Open(const std::string& path, uint32_t kdfIterations)
{
    auto db = Database::Open(path);
    if (!db) return db.error();
    return std::unique_ptr<SqliteGameStore>(new SqliteGameStore(std::move(db.value()), kdfIterations));
}

Result<GuildId> SqliteGameStore::SaveCharacterAndCreateGuild(const CharacterRecord& rec, const std::string& guildName)
{
    // The repos nest their own SAVEPOINTs inside this one; any failure rolls back both writes.
    sqlite3* h = db_->Handle();
    if (sqlite3_exec(h, "SAVEPOINT guild_create", nullptr, nullptr, nullptr) != SQLITE_OK) return Error::Io;
    auto saved = chars_.Save(rec);
    Result<GuildId> created = saved ? guilds_.Create(rec.id, guildName) : Result<GuildId>(saved.error());
    if (created && sqlite3_exec(h, "RELEASE guild_create", nullptr, nullptr, nullptr) == SQLITE_OK) return created;
    sqlite3_exec(h, "ROLLBACK TO guild_create", nullptr, nullptr, nullptr);
    sqlite3_exec(h, "RELEASE guild_create", nullptr, nullptr, nullptr);
    return created ? Error::Io : created.error();
}

} // namespace mmo::persist
