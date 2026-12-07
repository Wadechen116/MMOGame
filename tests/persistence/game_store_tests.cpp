// IGameStore contract on SQLite (owner: Claude). Usage: game_store_tests <scratch dir>
#include "game_store_contract.h"

#include "SqliteGameStore.h"
#include "StoreFactory.h"
#include "Crypto.h"
#include "PersistenceService.h"

#include "sqlite3.h"

#include <cstdio>
#include <string>

using namespace mmo::persist;

// Delegating store whose guild reads can be forced to fail with Io.
class FlakyGuildReads final : public IGameStore {
public:
    FlakyGuildReads(std::unique_ptr<IGameStore> in, bool* fail) : s_(std::move(in)), fail_(fail) {}
    int SchemaVersion() const override { return s_->SchemaVersion(); }
    Result<AccountId> CreateAccount(const std::string& u, const std::string& p) override { return s_->CreateAccount(u, p); }
    Result<AccountId> VerifyLogin(const std::string& u, const std::string& p) override { return s_->VerifyLogin(u, p); }
    Result<CharacterId> CreateCharacter(AccountId a, const std::string& n, int32_t c) override { return s_->CreateCharacter(a, n, c); }
    Result<std::vector<CharacterRecord>> ListCharacters(AccountId a) override { return s_->ListCharacters(a); }
    Result<CharacterRecord> LoadCharacter(CharacterId id) override { return s_->LoadCharacter(id); }
    Result<Unit> SaveCharacter(const CharacterRecord& r) override { return s_->SaveCharacter(r); }
    Result<Unit> AddGold(CharacterId id, int64_t d) override { return s_->AddGold(id, d); }
    Result<GuildId> CreateGuild(CharacterId l, const std::string& n) override { return s_->CreateGuild(l, n); }
    Result<GuildId> SaveCharacterAndCreateGuild(const CharacterRecord& r, const std::string& n) override { return s_->SaveCharacterAndCreateGuild(r, n); }
    Result<Unit> AddGuildMember(GuildId g, CharacterId m, size_t x) override { return s_->AddGuildMember(g, m, x); }
    Result<Unit> RemoveGuildMember(GuildId g, CharacterId m) override { return s_->RemoveGuildMember(g, m); }
    Result<Unit> SetGuildRank(GuildId g, CharacterId m, GuildRank r) override { return s_->SetGuildRank(g, m, r); }
    Result<Unit> TransferGuildLeader(GuildId g, CharacterId m) override { return s_->TransferGuildLeader(g, m); }
    Result<GuildRecord> LoadGuild(GuildId g) override { if (*fail_) return Error::Io; return s_->LoadGuild(g); }
    Result<GuildId> FindGuildByCharacter(CharacterId c) override { if (*fail_) return Error::Io; return s_->FindGuildByCharacter(c); }
private:
    std::unique_ptr<IGameStore> s_;
    bool* fail_;
};

// PersistenceService with a custom opener: guild read failures are reported as guildError, never as "no guild".
static void TestServiceGuildReadErrors(const std::string& dir)
{
    const std::string path = dir + "/game_store_service.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    static bool fail = false;
    PersistenceService::Config cfg;
    cfg.kdfIterations = 1000;
    cfg.maxInflight = 64;
    cfg.saveReserve = 32;
    cfg.opener = [path](std::string& error) -> std::unique_ptr<IGameStore> {
        auto st = SqliteGameStore::Open(path, 1000);
        if (!st) { error = ToString(st.error()); return nullptr; }
        return std::make_unique<FlakyGuildReads>(std::move(st.value()), &fail);
    };
    auto sr = PersistenceService::Start(cfg);
    GS_CHECK(sr.ok());
    if (!sr) return;
    PersistenceService& svc = *sr.value();
    auto one = [&svc]() { svc.Flush(); auto r = svc.DrainReplies(); return r.empty() ? Reply{} : r.back(); };
    GS_CHECK(svc.PostRegister(1, "SvcUser", "secret1"));
    Reply reg = one();
    GS_CHECK(reg.error == Error::Ok);
    GS_CHECK(svc.PostSelectOrCreate(2, reg.account, "SvcHero", 1));
    Reply sel = one();
    GS_CHECK(sel.error == Error::Ok && sel.guildError == Error::Ok && !sel.guildExists);  // definitive: no guild
    fail = true;
    GS_CHECK(svc.PostSelectOrCreate(3, reg.account, "SvcHero", 1));
    Reply sel2 = one();
    GS_CHECK(sel2.error == Error::Ok && sel2.guildError == Error::Io);  // unknown, not "no guild"
    GS_CHECK(svc.PostGuildJoin(4, 12345, sel.character.id, 10));
    Reply join = one();
    GS_CHECK(join.error == Error::NotFound && join.guildError == Error::Io && !join.guildExists);
    fail = false;
    GS_CHECK(svc.PostGuildJoin(5, 12345, sel.character.id, 10));
    Reply join2 = one();
    GS_CHECK(join2.error == Error::NotFound && join2.guildError == Error::Ok && !join2.guildExists);

    PersistenceService::Config bad;
    bad.opener = [](std::string& error) -> std::unique_ptr<IGameStore> { error = "x"; return nullptr; };
    GS_CHECK(PersistenceService::Start(bad).error() == Error::Io);
}

static std::string StoredHash(Database& db, const char* user)
{
    sqlite3_stmt* s = nullptr;
    std::string out;
    if (sqlite3_prepare_v2(db.Handle(), "SELECT password_hash FROM accounts WHERE username = ?1", -1, &s, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(s, 1, user, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(s) == SQLITE_ROW) out = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
    }
    sqlite3_finalize(s);
    return out;
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/game_store_test.db";
    std::remove(path.c_str());
    std::remove((path + "-wal").c_str());
    std::remove((path + "-shm").c_str());
    {
        auto st = SqliteGameStore::Open(path, 1000);
        GS_CHECK(st.ok());
        if (st) {
            SqliteGameStore& s = *st.value();
            gs_contract::Hooks h;
            h.bumpDataVersion = [&s](CharacterId id) {
                const std::string sql = "UPDATE characters SET data_version = data_version + 1 WHERE id = " + std::to_string(id);
                GS_CHECK(sqlite3_exec(s.Db().Handle(), sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK);
            };
            gs_contract::Run(s, h);

            // Best-effort rehash on login with a stronger work factor.
            const std::string before = StoredHash(s.Db(), "Alice_1");
            GS_CHECK(crypto::NeedsRehash(before, 2000));
            auto strong = SqliteGameStore::Open(path, 2000);
            GS_CHECK(strong.ok());
            if (strong) {
                GS_CHECK(strong.value()->VerifyLogin("alice_1", "secret1").ok());
                const std::string after = StoredHash(s.Db(), "Alice_1");
                GS_CHECK(after != before && !crypto::NeedsRehash(after, 2000));
                GS_CHECK(strong.value()->VerifyLogin("Alice_1", "secret1").ok());
            }
        }
    }
    // Factory: same url rules as OpenWorldStore; password in conninfo always refused.
    {
        std::string err;
        auto f = mmo::store::OpenGameStore("sqlite:" + path, 1000, err);
        GS_CHECK(f != nullptr);
        if (f) GS_CHECK(f->VerifyLogin("Alice_1", "secret1").ok());
        err.clear();
        GS_CHECK(mmo::store::OpenGameStore("postgres:host=127.0.0.1 password=x", 1000, err) == nullptr && !err.empty());
        GS_CHECK(err.find("password=x") == std::string::npos);
        err.clear();
        GS_CHECK(mmo::store::OpenGameStore("mysql:x", 1000, err) == nullptr && !err.empty());
        GS_CHECK(mmo::store::OpenGameStore(dir + "/no_such_dir/x.db", 1000, err) == nullptr);
    }
    TestServiceGuildReadErrors(dir);
    std::printf("game_store_tests: %d passed, %d failed\n", gs_contract::g_pass, gs_contract::g_fail);
    return gs_contract::g_fail == 0 ? 0 : 1;
}
