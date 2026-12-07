// Guild/economy reconciliation tests without sockets (owner: Claude). Usage: guild_reconcile_tests <scratch dir>
// Exercises the code GameServer delegates to: GuildReconcile (reply decisions + refund/fence/hold execution with a
// real SaveCoordinator) and GuildCache (GuildManager/PlayerManager cache corrections and guild chat recipients).
#include "GuildCache.h"
#include "GuildReconcile.h"
#include "SaveCoordinator.h"

#include <algorithm>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <vector>

using namespace mmo;
using namespace mmo::persist;
using mmo::core::GuildReplyPlan;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { if (cond) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static bool Has(const std::vector<uint32_t>& v, uint32_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }
static bool HasId(const std::vector<int64_t>& v, int64_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }

static PlayerEntity* Online(uint32_t sid, int64_t characterDbId, int64_t accountId)
{
    PlayerEntity* p = PlayerManager::GetInstance().CreatePlayer(sid, sid);
    p->characterCreated = true;
    p->characterDbId = characterDbId;
    p->accountDbId = accountId;
    p->guildId = 0;
    return p;
}

static GuildRecord MakeGuild(GuildId id, const char* name, std::vector<std::pair<CharacterId, const char*>> members)
{
    GuildRecord g;
    g.id = id;
    g.name = name;
    bool first = true;
    for (auto& m : members) {
        persist::GuildMember r;
        r.characterId = m.first;
        r.name = m.second;
        r.rank = first ? persist::GuildRank::Leader : persist::GuildRank::Member;
        first = false;
        g.members.push_back(r);
    }
    return g;
}

static Reply GuildReply(Reply::Kind kind, CharacterId c, Error err, Error guildErr)
{
    Reply r;
    r.kind = kind;
    r.character.id = c;
    r.error = err;
    r.guildError = guildErr;
    return r;
}

// (a) GuildCreate answered Io (outcome unknown) or Ok with an unreadable guild: cache untouched, held, reload due.
static void TestGuildCreateUnknown(core::SaveCoordinator& saves)
{
    std::unordered_set<int64_t> unknown;
    const CharacterId c = 101;
    uint32_t gold = 900;  // 100 paid in memory
    {
        saves.BeginFence(c);
        Reply r = GuildReply(Reply::Kind::GuildCreate, c, Error::Io, Error::Ok);
        r.goldDelta = 100;
        GuildReplyPlan p = core::PlanGuildReply(r, saves.IsFenced(c));
        CHECK(p.unknownOutcome && p.keepFence && p.holdAndReload);
        CHECK(!p.refund && !p.endFence && !p.applyGuild);
        CHECK(core::ApplyGuildReplyEconomy(p, r, saves, 1, &gold, unknown));
        CHECK(gold == 900);                         // never refunded on an unknown outcome
        CHECK(saves.IsFenced(c) && unknown.count(c));  // fence released only by the applied reload
        CHECK(saves.IsHeld(c));
        CHECK(HasId(saves.TakeStale(), c));        // GameServer::ReconcileStale posts the reload from this
        saves.EndReload(c);
        saves.EndFence(c, true, 0);
        unknown.clear();
    }
    {
        // Committed, but the post-create guild read failed: no "no guild", no cache sync; held for reload.
        const uint32_t sid = 11;
        PlayerEntity* p0 = Online(sid, c, 1);
        saves.BeginFence(c);
        Reply r = GuildReply(Reply::Kind::GuildCreate, c, Error::Ok, Error::Io);
        r.goldDelta = 100;
        r.guildId = 77;
        r.guildExists = false;  // UNKNOWN here
        GuildReplyPlan p = core::PlanGuildReply(r, saves.IsFenced(c));
        CHECK(!p.unknownOutcome && p.endFence && p.committed && !p.refund);
        CHECK(!p.applyGuild && p.holdAndReload);
        CHECK(core::ApplyGuildReplyEconomy(p, r, saves, 1, &gold, unknown));
        CHECK(gold == 900 && !saves.IsFenced(c) && saves.IsHeld(c) && unknown.empty());
        CHECK(HasId(saves.TakeStale(), c));
        CHECK(GuildManager::GetInstance().GetGuild(77) == nullptr && p0->guildId == 0);  // cache untouched
        saves.EndReload(c);
        PlayerManager::GetInstance().RemovePlayer(sid);
    }
    {
        // Join/Leave with an unreadable guild: never applied to the cache, character held.
        Reply r = GuildReply(Reply::Kind::GuildLeave, c, Error::Ok, Error::Io);
        r.guildId = 5;
        GuildReplyPlan p = core::PlanGuildReply(r, false);
        CHECK(!p.applyGuild && p.holdAndReload && !p.endFence);
        Reply j = GuildReply(Reply::Kind::GuildJoin, c, Error::GuildFull, Error::Io);
        j.guildId = 5;
        p = core::PlanGuildReply(j, false);
        CHECK(!p.applyGuild && p.holdAndReload);
        Reply ok = GuildReply(Reply::Kind::GuildJoin, c, Error::GuildFull, Error::Ok);
        ok.guildId = 5;
        p = core::PlanGuildReply(ok, false);
        CHECK(p.applyGuild && !p.holdAndReload);  // definitive failure with a readable guild: plain resync
    }
}

// (b) SelectOrCreate / Reload with guildError: never "not in guild"; held; reload with guildError is not applied.
static void TestSelectAndReloadGuildError(core::SaveCoordinator& saves)
{
    Reply r;
    r.kind = Reply::Kind::SelectOrCreate;
    r.guildError = Error::Io;
    r.guildExists = false;
    CHECK(core::PlanSelectGuild(r) == core::SelectGuild::Unknown);
    r.guildError = Error::Ok;
    CHECK(core::PlanSelectGuild(r) == core::SelectGuild::None);
    r.guildId = 3;
    r.guildExists = true;
    CHECK(core::PlanSelectGuild(r) == core::SelectGuild::Member);

    // GameServer::CompleteSelectOrCreate: Unknown -> HoldUnknownOutcome(id, false) after EnterWorld.
    saves.HoldForReload(202, 2);
    CHECK(saves.IsHeld(202) && saves.AccountHasUnsafeSave(2) && HasId(saves.TakeStale(), 202));
    CHECK(core::RefusedWhileReconciling(PacketType::C2S_GuildJoin));
    CHECK(core::RefusedWhileReconciling(PacketType::C2S_GuildLeave));

    Reply rl;
    rl.kind = Reply::Kind::Reload;
    rl.error = Error::Ok;
    rl.guildError = Error::Io;
    CHECK(!core::ReloadApplicable(rl));  // keeps the hold, retried with backoff
    rl.guildError = Error::Ok;
    CHECK(core::ReloadApplicable(rl) && core::ReloadedGuildId(rl) == 0);
    rl.guildId = 9;
    rl.guildExists = true;
    CHECK(core::ReloadedGuildId(rl) == 9);
    rl.error = Error::Io;
    CHECK(!core::ReloadApplicable(rl));
    saves.EndReload(202);
    CHECK(!saves.IsHeld(202));
}

// (c) reload says the character left its guild; (d) reload says it moved to another guild.
static void TestReloadGuildCache()
{
    auto& gm = GuildManager::GetInstance();
    PlayerEntity* a = Online(1, 1001, 1);
    PlayerEntity* b = Online(2, 1002, 2);
    PlayerEntity* c = Online(3, 1003, 3);
    core::SyncGuildCache(10, true, MakeGuild(10, "Old", {{1002, "B"}, {1001, "A"}}));
    CHECK(a->guildId == 10 && b->guildId == 10);
    {
        auto rcp = gm.ChatRecipients(10, 1002);
        CHECK(rcp.size() == 2 && Has(rcp, 1) && Has(rcp, 2));
    }

    // (c) authoritative reload: A is in no guild.
    Reply rl;
    rl.kind = Reply::Kind::Reload;
    rl.character.id = 1001;
    auto ch = core::ApplyReloadedGuildCache(*a, rl);
    CHECK(ch.oldGuildId == 10 && ch.newGuildId == 0 && ch.leftGuilds.size() == 1 && Has(ch.leftGuilds, 10));
    CHECK(a->guildId == 0);
    {
        Guild* g = gm.GetGuild(10);
        CHECK(g && g->members.size() == 1 && g->members[0].characterDbId == 1002);
        auto rcp = gm.ChatRecipients(10, 1002);
        CHECK(rcp.size() == 1 && Has(rcp, 2) && !Has(rcp, 1));  // former member no longer receives
        CHECK(gm.ChatRecipients(10, 1001).empty());             // and cannot send into the old guild
    }

    // Stale player.guildId without a cache entry: no delivery either.
    a->guildId = 10;
    CHECK(gm.ChatRecipients(10, 1001).empty());

    // (d) A back in 10 (cache), then the reload says it is in guild 20 with C.
    core::SyncGuildCache(10, true, MakeGuild(10, "Old", {{1002, "B"}, {1001, "A"}}));
    CHECK(a->guildId == 10 && gm.ChatRecipients(10, 1002).size() == 2);
    rl.guildId = 20;
    rl.guildExists = true;
    rl.guild = MakeGuild(20, "New", {{1003, "C"}, {1001, "A"}});
    ch = core::ApplyReloadedGuildCache(*a, rl);
    CHECK(ch.oldGuildId == 10 && ch.newGuildId == 20 && Has(ch.leftGuilds, 10) && !Has(ch.leftGuilds, 20));
    CHECK(a->guildId == 20 && b->guildId == 10 && c->guildId == 20);
    {
        auto old = gm.ChatRecipients(10, 1002);
        CHECK(old.size() == 1 && Has(old, 2) && !Has(old, 1));
        auto nw = gm.ChatRecipients(20, 1001);
        CHECK(nw.size() == 2 && Has(nw, 1) && Has(nw, 3) && !Has(nw, 2));
    }

    // A definitive guild snapshot (e.g. a GuildJoin reply) moving A back to 10 detaches it from 20 as well.
    core::SyncGuildCache(10, true, MakeGuild(10, "Old", {{1002, "B"}, {1001, "A"}}));
    CHECK(a->guildId == 10 && Has(gm.ChatRecipients(10, 1002), 1));
    CHECK(!Has(gm.ChatRecipients(20, 1003), 1) && gm.ChatRecipients(20, 1001).empty());

    // Disbanded guild: cache entry and guildIds go away.
    core::SyncGuildCache(10, false, GuildRecord{});
    CHECK(gm.GetGuild(10) == nullptr && a->guildId == 0 && b->guildId == 0);

    gm.Erase(20);
    for (uint32_t s : {1u, 2u, 3u}) PlayerManager::GetInstance().RemovePlayer(s);
}

// (e) GuildCreate answered StaleSnapshot with no ordinary save pending: refund + fence released (nothing was
// written), then held and reloaded before any economy input is accepted.
static void TestGuildCreateStale(core::SaveCoordinator& saves)
{
    std::unordered_set<int64_t> unknown;
    const CharacterId c = 303;
    CHECK(saves.PendingCount() == 0);
    uint32_t gold = 900;
    saves.BeginFence(c);
    Reply r = GuildReply(Reply::Kind::GuildCreate, c, Error::StaleSnapshot, Error::Ok);
    r.goldDelta = 100;
    GuildReplyPlan p = core::PlanGuildReply(r, saves.IsFenced(c));
    CHECK(!p.unknownOutcome && p.endFence && !p.committed && p.refund && p.holdAndReload && !p.keepFence);
    CHECK(core::ApplyGuildReplyEconomy(p, r, saves, 3, &gold, unknown));
    CHECK(gold == 1000);
    CHECK(!saves.IsFenced(c) && unknown.empty());
    CHECK(saves.IsHeld(c));
    CHECK(HasId(saves.TakeStale(), c));  // reload posted by ReconcileStale (not fenced any more)
    // GameServer::OnReceive gate: economy/combat/item/guild refused while held; movement and chat pass.
    for (PacketType t : {PacketType::C2S_GuildCreate, PacketType::C2S_Attack, PacketType::C2S_UseItem,
                         PacketType::C2S_PickupItem, PacketType::C2S_EquipItem, PacketType::C2S_UseSkill})
        CHECK(core::RefusedWhileReconciling(t) && saves.IsHeld(c));
    CHECK(!core::RefusedWhileReconciling(PacketType::C2S_Move));
    CHECK(!core::RefusedWhileReconciling(PacketType::C2S_Chat));
    CHECK(!core::RefusedWhileReconciling(PacketType::C2S_GuildChat));
    saves.EndReload(c);  // FinishReconcile after the reload was applied
    CHECK(!saves.IsHeld(c));

    // Same rule for other replies that can be refused as stale.
    CHECK(core::NeedsHoldAndReload(GuildReply(Reply::Kind::AddGold, c, Error::StaleSnapshot, Error::Ok)));
    CHECK(core::NeedsHoldAndReload(GuildReply(Reply::Kind::AddGold, c, Error::Io, Error::Ok)));
    CHECK(!core::NeedsHoldAndReload(GuildReply(Reply::Kind::AddGold, c, Error::Ok, Error::Ok)));
    CHECK(!core::NeedsHoldAndReload(GuildReply(Reply::Kind::AddGold, c, Error::NotFound, Error::Ok)));
    p = core::PlanGuildReply(GuildReply(Reply::Kind::GuildJoin, c, Error::StaleSnapshot, Error::Ok), false);
    CHECK(p.holdAndReload && !p.refund && !p.endFence);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/guild_reconcile_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto sr = PersistenceService::Start({path, 1000, 64, 32});
    CHECK(sr.ok());
    if (!sr) { std::printf("guild_reconcile_tests: %d passed, %d failed\n", g_pass, g_fail); return 1; }
    auto svc = std::move(sr.value());
    {
        core::SaveCoordinator saves(*svc);
        TestGuildCreateUnknown(saves);
        TestSelectAndReloadGuildError(saves);
        TestReloadGuildCache();
        TestGuildCreateStale(saves);
        CHECK(saves.HoldCount() == 0 && saves.FenceCount() == 0);
    }
    std::printf("guild_reconcile_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
