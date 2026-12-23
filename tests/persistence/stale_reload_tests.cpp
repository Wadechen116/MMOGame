// End-to-end stale snapshot reconciliation (owner: Claude). Usage: stale_reload_tests <scratch dir>
// Drives PersistenceService + SaveCoordinator against a real SQLite file the way GameServer does:
// save at data_version 0, a DB-side grant bumps data_version, the next save is refused as StaleSnapshot, the
// character is reloaded, and the following save succeeds with the new version while the grant is preserved.
#include "SaveCoordinator.h"
#include "service_factory_opener.h"

#include "sqlite3.h"

#include <cstdio>
#include <string>

using namespace mmo;
using namespace mmo::persist;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void Exec(const std::string& path, const std::string& sql)
{
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    sqlite3_busy_timeout(db, 5000);
    char* err = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        std::printf("sql error: %s\n", err ? err : "?");
        sqlite3_free(err);
    }
    sqlite3_close(db);
}

// One game-loop pass: drain replies, route saves to the coordinator, return reload replies.
static std::vector<Reply> Loop(PersistenceService& s, core::SaveCoordinator& c, int& saveReplies)
{
    s.Flush();
    std::vector<Reply> reloads;
    for (auto& r : s.DrainReplies()) {
        if (r.kind == Reply::Kind::Save) { c.OnSaveReply(r, 0); ++saveReplies; }
        if (r.kind == Reply::Kind::Reload) reloads.push_back(std::move(r));
    }
    return reloads;
}

static CharacterRecord LoadRow(PersistenceService& s, CharacterId id)
{
    CHECK(s.PostReload(0, id));
    s.Flush();
    for (auto& r : s.DrainReplies())
        if (r.kind == Reply::Kind::Reload && r.error == Error::Ok) return r.character;
    return CharacterRecord{};
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/stale_reload_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto sr = PersistenceService::Start(WithFactoryOpener({path, 1000, 64, 32}));
    CHECK(sr.ok());
    if (!sr) { std::printf("stale_reload_tests: %d passed, %d failed\n", g_pass, g_fail); return 1; }
    auto& svc = *sr.value();
    core::SaveCoordinator saves(svc);

    CHECK(svc.PostRegister(1, "reloaduser", "password1"));
    svc.Flush();
    const AccountId acc = svc.DrainReplies()[0].account;
    CHECK(svc.PostSelectOrCreate(2, acc, "ReloadHero", 0));
    svc.Flush();
    CharacterRecord mem = svc.DrainReplies()[0].character;  // the "in-memory" character

    // 1. Save at data_version 0.
    int n = 0;
    mem.gold = 100;
    mem.x = 10; mem.y = 11;
    saves.Save(mem);
    Loop(svc, saves, n);
    CHECK(n == 1 && saves.PendingCount() == 0);
    CHECK(LoadRow(svc, mem.id).gold == 100);

    // 2. A DB-side grant (as WorldStore CommitKill/CommitPickup would): gold, exp and an item, data_version bumped.
    const std::string id = std::to_string(mem.id);
    Exec(path, "UPDATE characters SET gold = gold + 250, exp = exp + 40, data_version = data_version + 1 WHERE id = " + id);
    Exec(path, "INSERT INTO inventory(character_id, slot, item_id, count) VALUES (" + id + ", 7, 1001, 3)");

    // 3. The stale in-memory state moves on and is saved: refused, dropped, held.
    mem.x = 20; mem.y = 21;
    mem.gold = 90;  // spent 10 in memory: must NOT overwrite the DB grant
    saves.Save(mem);
    n = 0;
    Loop(svc, saves, n);
    CHECK(n == 1 && saves.PendingCount() == 0 && saves.IsHeld(mem.id));
    auto stale = saves.TakeStale();
    CHECK(stale.size() == 1 && stale[0] == mem.id);
    saves.Save(mem);  // autosave while held: not posted
    CHECK(svc.Inflight() == 0);

    // 4. Reload (GameServer::ReconcileStale / OnReloadReply): DB fields authoritative, live position kept.
    CHECK(svc.PostReload(0, mem.id));
    auto rel = Loop(svc, saves, n);
    CHECK(rel.size() == 1 && rel[0].error == Error::Ok);
    if (rel.size() == 1) {
        CharacterRecord db = rel[0].character;
        CHECK(db.dataVersion == 1 && db.gold == 350 && db.exp == mem.exp + 40);
        db.x = mem.x; db.y = mem.y;
        mem = db;
    }
    saves.EndReload(mem.id);
    CHECK(!saves.IsHeld(mem.id) && saves.PendingCount() == 0);

    // 5. Next save carries the new version and succeeds; the grant is preserved.
    mem.exp += 5;  // live progress after the reload
    saves.Save(mem);
    n = 0;
    Loop(svc, saves, n);
    CHECK(n == 1 && saves.PendingCount() == 0 && saves.TakeStale().empty());
    CharacterRecord row = LoadRow(svc, mem.id);
    CHECK(row.dataVersion == 1 && row.gold == 350 && row.x == 20 && row.y == 21 && row.exp == mem.exp);
    bool item = false;
    for (const auto& s : row.inventory) item = item || (s.slot == 7 && s.itemId == 1001 && s.count == 3);
    CHECK(item);

    // 6. Guild create answered Io (outcome unknown; here it really committed). GameServer::OnGuildReply must not
    //    refund: it keeps the fence, holds the character and reloads. The reload shows the deducted DB gold and the
    //    guild membership; only then the fence is released (FinishReconcile = EndReload + EndFence).
    {
        const int64_t cost = 100;
        CharacterRecord paid = mem;
        paid.gold -= cost;
        CHECK(svc.PostGuildCreate(10, paid, cost, "IoGuild"));
        saves.BeginFence(mem.id);
        svc.Flush();
        auto gr = svc.DrainReplies();
        CHECK(gr.size() == 1 && gr[0].kind == Reply::Kind::GuildCreate && gr[0].error == Error::Ok);
        // Pretend the reply was Io: no refund, hold for reload with the fence kept.
        saves.HoldForReload(mem.id, acc);
        CHECK(saves.IsHeld(mem.id) && saves.IsFenced(mem.id) && saves.AccountHasUnsafeSave(acc));
        auto st = saves.TakeStale();
        CHECK(st.size() == 1 && st[0] == mem.id);
        saves.Save(paid);  // autosave while held + fenced: not posted
        CHECK(svc.Inflight() == 0);
        CHECK(svc.PostReload(0, mem.id));
        svc.Flush();
        auto rr = svc.DrainReplies();
        CHECK(rr.size() == 1 && rr[0].kind == Reply::Kind::Reload && rr[0].error == Error::Ok);
        if (rr.size() == 1) {
            CHECK(rr[0].character.gold == 350 - cost);  // the DB charged the guild
            CHECK(rr[0].guildId != 0 && rr[0].guildExists && rr[0].guild.name == "IoGuild");
            mem = rr[0].character;
        }
        saves.EndReload(mem.id);
        saves.EndFence(mem.id, true, 0);
        CHECK(saves.Idle());
        saves.Save(mem);
        n = 0;
        Loop(svc, saves, n);
        CHECK(n == 1 && saves.Idle() && LoadRow(svc, mem.id).gold == 350 - cost);
    }

    // 7. Guild create with a definitive failure (NameTaken): refund as before (EndFence failed adds the cost back
    //    to snapshots taken after paying); no hold.
    {
        CHECK(svc.PostRegister(11, "otheruser", "password1"));
        svc.Flush();
        const AccountId acc2 = svc.DrainReplies()[0].account;
        CHECK(svc.PostSelectOrCreate(12, acc2, "OtherHero", 0));
        svc.Flush();
        CharacterRecord other = svc.DrainReplies()[0].character;
        Exec(path, "UPDATE characters SET gold = 300 WHERE id = " + std::to_string(other.id));
        other = LoadRow(svc, other.id);
        const int64_t before = other.gold;
        CHECK(before == 300);
        CharacterRecord paid = other;
        paid.gold -= 100;
        CHECK(svc.PostGuildCreate(13, paid, 100, "IoGuild"));
        saves.BeginFence(other.id);
        saves.Save(paid);  // taken after paying
        svc.Flush();
        auto gr = svc.DrainReplies();
        CHECK(gr.size() == 1 && gr[0].error == Error::NameTaken);
        saves.EndFence(other.id, false, 100);
        CHECK(!saves.IsHeld(other.id) && saves.TakeStale().empty());
        n = 0;
        Loop(svc, saves, n);
        CHECK(n == 1 && saves.Idle() && LoadRow(svc, other.id).gold == before);
    }

    // 8. Reload reports the absence of a guild as no guild (not an error).
    {
        CHECK(svc.PostReload(0, 2));
        svc.Flush();
        auto rr = svc.DrainReplies();
        CHECK(rr.size() == 1 && rr[0].error == Error::Ok && rr[0].guildId == 0 && !rr[0].guildExists);
    }

    std::printf("stale_reload_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
