// Guild/economy reconciliation tests without sockets (owner: Claude). Usage: guild_reconcile_tests <scratch dir>
// Exercises the code GameServer delegates to: GuildReconcile (reply decisions + refund/fence/hold execution with a
// real SaveCoordinator) and GuildCache (GuildManager/PlayerManager cache corrections and guild chat recipients).
#include "GuildCache.h"
#include "service_factory_opener.h"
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

static std::vector<Reply> WaitReplies(PersistenceService& s, size_t)
{
    s.Flush();
    return s.DrainReplies();
}

// Guild admin: game-thread precheck (online-session -> durable id), reply planning, and the unfenced worker path
// (legacy single-process authorization) against a real SQLite store.
static void TestGuildAdmin(PersistenceService& svc)
{
    using core::GuildAdminCheck;
    auto& gm = GuildManager::GetInstance();
    // Cache: guild 30 = leader 301 (session 31), member 302 (session 32), offline 303; outsider 304 (session 34).
    GuildRecord rec = MakeGuild(30, "Admins", {{301, "Lead"}, {302, "Mem"}, {303, "Off"}});
    PlayerEntity* lead = Online(31, 301, 1);
    PlayerEntity* mem = Online(32, 302, 2);
    PlayerEntity* out = Online(34, 304, 4);
    core::SyncGuildCache(30, true, rec);
    CHECK(lead->guildId == 30 && mem->guildId == 30 && out->guildId == 0);

    auto pre = core::PrecheckGuildAdmin(*lead, 32, false, 1);
    CHECK(pre.check == GuildAdminCheck::Ok && pre.targetCharacter == 302 && pre.guildId == 30);
    pre = core::PrecheckGuildAdmin(*lead, 32, true, 0);
    CHECK(pre.check == GuildAdminCheck::Ok && pre.targetCharacter == 302);
    CHECK(core::PrecheckGuildAdmin(*lead, 32, false, 2).check == GuildAdminCheck::InvalidRank);
    CHECK(core::PrecheckGuildAdmin(*lead, 32, false, 3).check == GuildAdminCheck::InvalidRank);
    CHECK(core::PrecheckGuildAdmin(*lead, 31, false, 1).check == GuildAdminCheck::Self);
    CHECK(core::PrecheckGuildAdmin(*lead, 31, true, 0).check == GuildAdminCheck::Self);
    CHECK(core::PrecheckGuildAdmin(*lead, 33, false, 1).check == GuildAdminCheck::TargetOffline);  // 303 offline
    CHECK(core::PrecheckGuildAdmin(*lead, 0xFFFFFFFFu, true, 0).check == GuildAdminCheck::TargetOffline);
    CHECK(core::PrecheckGuildAdmin(*lead, 34, false, 1).check == GuildAdminCheck::TargetNotMember);
    CHECK(core::PrecheckGuildAdmin(*mem, 31, false, 1).check == GuildAdminCheck::NotLeader);
    CHECK(core::PrecheckGuildAdmin(*out, 32, false, 1).check == GuildAdminCheck::NotInGuild);
    // The session id is resolved at precheck time: a session that now holds another character resolves to it.
    mem->characterDbId = 399;  // session 32 now plays a non-member character
    CHECK(core::PrecheckGuildAdmin(*lead, 32, false, 1).check == GuildAdminCheck::TargetNotMember);
    mem->characterDbId = 302;

    // Reply plans: NotAuthorized is definitive (no hold), Io is unknown (hold + reload), lease loss definitive.
    for (Reply::Kind k : {Reply::Kind::GuildSetRank, Reply::Kind::GuildTransferLeader}) {
        Reply r = GuildReply(k, 301, Error::NotAuthorized, Error::Ok);
        r.guildId = 30;
        GuildReplyPlan p = core::PlanGuildReply(r, false);
        CHECK(!p.unknownOutcome && !p.holdAndReload && p.applyGuild && !p.refund && !p.endFence);
        r.error = Error::Io;
        p = core::PlanGuildReply(r, false);
        CHECK(p.unknownOutcome && p.holdAndReload && !p.applyGuild && !p.keepFence);
        r.error = Error::Ok;
        r.guildError = Error::Io;
        p = core::PlanGuildReply(r, false);
        CHECK(!p.unknownOutcome && p.holdAndReload && !p.applyGuild);
        for (Error e : {Error::NotOwner, Error::LeaseExpired, Error::NotInGuild, Error::NotFound, Error::InvalidInput}) {
            Reply d = GuildReply(k, 301, e, Error::Ok);
            CHECK(!core::NeedsHoldAndReload(d));
        }
    }
    CHECK(core::RefusedWhileReconciling(PacketType::C2S_GuildSetRank));
    CHECK(core::RefusedWhileReconciling(PacketType::C2S_GuildTransferLeader));
    CHECK(std::string(core::GuildAdminErrorMessage(Error::NotAuthorized)) == "Only the guild leader can do that");

    core::GuildAdminInflight inflight;
    CHECK(inflight.TryBegin(301) && inflight.Busy(301) && !inflight.TryBegin(301) && !inflight.Busy(302));
    inflight.End(301);
    CHECK(!inflight.Busy(301) && inflight.TryBegin(301));

    gm.Erase(30);
    for (uint32_t s : {31u, 32u, 34u}) PlayerManager::GetInstance().RemovePlayer(s);

    // Worker path (leases disabled): real DB authorization.
    CHECK(svc.PostRegister(900, "gadm1", "password1") && svc.PostRegister(901, "gadm2", "password1") &&
          svc.PostRegister(902, "gadm3", "password1"));
    auto r = WaitReplies(svc, 3);
    CHECK(r.size() == 3);
    if (r.size() != 3) return;
    CHECK(svc.PostSelectOrCreate(903, r[0].account, "AdmLead", 0) && svc.PostSelectOrCreate(904, r[1].account, "AdmMem", 0) &&
          svc.PostSelectOrCreate(905, r[2].account, "AdmOut", 0));
    r = WaitReplies(svc, 3);
    CHECK(r.size() == 3);
    if (r.size() != 3) return;
    const CharacterId L = r[0].character.id, M = r[1].character.id, O = r[2].character.id;
    CharacterRecord paid = r[0].character;
    paid.gold = 0;
    CHECK(svc.PostGuildCreate(906, paid, 0, "AdmGuild"));
    r = WaitReplies(svc, 1);
    CHECK(r.size() == 1 && r[0].error == Error::Ok);
    if (r.size() != 1) return;
    const GuildId g = r[0].guildId;
    CHECK(svc.PostGuildJoin(907, g, M, 50));
    WaitReplies(svc, 1);

    auto rankOf = [](const Reply& rep, CharacterId c) {
        for (const auto& m : rep.guild.members) if (m.characterId == c) return (int)m.rank;
        return -1;
    };
    CHECK(svc.PostGuildSetRank(910, g, M, L, persist::GuildRank::Member));     // member is not leader
    CHECK(svc.PostGuildSetRank(911, g, L, L, persist::GuildRank::Officer));    // self
    CHECK(svc.PostGuildSetRank(912, g, L, O, persist::GuildRank::Officer));    // not a member
    CHECK(svc.PostGuildSetRank(913, g, L, M, persist::GuildRank::Leader));     // leader rank refused
    CHECK(svc.PostGuildSetRank(914, g, L, M, persist::GuildRank::Officer));    // ok
    CHECK(svc.PostGuildTransferLeader(915, g, M, M));                          // officer may not transfer
    CHECK(svc.PostGuildTransferLeader(916, g, L, M));                          // ok
    CHECK(svc.PostGuildSetRank(917, g, L, M, persist::GuildRank::Member));     // former leader: refused
    r = WaitReplies(svc, 8);
    CHECK(r.size() == 8);
    if (r.size() != 8) return;
    CHECK(r[0].kind == Reply::Kind::GuildSetRank && r[0].error == Error::NotAuthorized && r[0].guildError == Error::Ok);
    CHECK(r[1].error == Error::NotAuthorized);
    CHECK(r[2].error == Error::NotInGuild);
    CHECK(r[3].error == Error::InvalidInput);
    CHECK(r[4].error == Error::Ok && r[4].target == M && r[4].character.id == L && rankOf(r[4], M) == 1);
    CHECK(r[5].kind == Reply::Kind::GuildTransferLeader && r[5].error == Error::NotAuthorized);
    CHECK(r[6].error == Error::Ok && r[6].guild.leaderId == M && rankOf(r[6], M) == 2 && rankOf(r[6], L) != 2);
    CHECK(r[7].error == Error::NotAuthorized && r[7].guild.leaderId == M);
}

// GAPS #3a/#3b: guild kick. Pure rank rule, cache precheck, reply plan, and the worker path (leases off).
static void TestGuildKick(PersistenceService& svc)
{
    using core::GuildKickCheck;
    // Pure rule (GuildKickRules.h): actor x target, ranks Member 0 / Officer 1 / Leader 2, -1 = not a member.
    const int Mm = 0, Of = 1, Ld = 2, No = -1;
    CHECK(persist::GuildKickDecision(Ld, Mm, false) == Error::Ok);
    CHECK(persist::GuildKickDecision(Ld, Of, false) == Error::Ok);
    CHECK(persist::GuildKickDecision(Of, Mm, false) == Error::Ok);
    CHECK(persist::GuildKickDecision(Of, Of, false) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Of, Ld, false) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Ld, Ld, false) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Mm, Mm, false) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Mm, No, false) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(No, Mm, false) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Ld, No, false) == Error::NotInGuild);
    CHECK(persist::GuildKickDecision(Of, No, false) == Error::NotInGuild);
    CHECK(persist::GuildKickDecision(Ld, Ld, true) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Of, Of, true) == Error::NotAuthorized);
    CHECK(persist::GuildKickDecision(Ld, Mm, true) == Error::NotAuthorized);  // self flag wins

    // Cache: guild 40 = leader 401 (s41), officer 402 (s42), officer 403 (s43), member 404 (s44), member 405 offline;
    // outsider 406 (s46).
    auto& gm = GuildManager::GetInstance();
    GuildRecord rec = MakeGuild(40, "Kickers", {{401, "KLead"}, {402, "KOffA"}, {403, "KOffB"}, {404, "KMem"}, {405, "KGone"}});
    rec.members[1].rank = persist::GuildRank::Officer;
    rec.members[2].rank = persist::GuildRank::Officer;
    PlayerEntity* lead = Online(41, 401, 1);
    PlayerEntity* offA = Online(42, 402, 2);
    Online(43, 403, 3);
    PlayerEntity* mem = Online(44, 404, 4);
    PlayerEntity* out = Online(46, 406, 6);
    core::SyncGuildCache(40, true, rec);
    auto pre = core::PrecheckGuildKick(*lead, 44);
    CHECK(pre.check == GuildKickCheck::Ok && pre.guildId == 40 && pre.targetCharacter == 404);
    CHECK(core::PrecheckGuildKick(*lead, 42).check == GuildKickCheck::Ok);
    CHECK(core::PrecheckGuildKick(*offA, 44).check == GuildKickCheck::Ok);
    CHECK(core::PrecheckGuildKick(*offA, 43).check == GuildKickCheck::TargetOutranks);
    CHECK(core::PrecheckGuildKick(*offA, 41).check == GuildKickCheck::TargetOutranks);
    CHECK(core::PrecheckGuildKick(*offA, 42).check == GuildKickCheck::Self);
    CHECK(core::PrecheckGuildKick(*lead, 41).check == GuildKickCheck::Self);
    CHECK(core::PrecheckGuildKick(*mem, 42).check == GuildKickCheck::NoPermission);
    CHECK(core::PrecheckGuildKick(*mem, 44).check == GuildKickCheck::NoPermission);
    CHECK(core::PrecheckGuildKick(*out, 44).check == GuildKickCheck::NotInGuild);
    CHECK(core::PrecheckGuildKick(*lead, 45).check == GuildKickCheck::TargetOffline);  // 405 offline: no session id
    CHECK(core::PrecheckGuildKick(*lead, 0).check == GuildKickCheck::TargetOffline);
    CHECK(core::PrecheckGuildKick(*lead, 46).check == GuildKickCheck::TargetNotMember);
    CHECK(core::RefusedWhileReconciling(PacketType::C2S_GuildKick));
    CHECK(std::string(core::GuildKickCheckMessage(GuildKickCheck::NoPermission)) == "Only the guild leader or an officer can kick");
    CHECK(std::string(core::GuildKickErrorMessage(Error::NotAuthorized)) == "You cannot kick that member");

    // Reply plan: NotAuthorized definitive, Io unknown (hold + reload).
    Reply kr = GuildReply(Reply::Kind::GuildKick, 401, Error::NotAuthorized, Error::Ok);
    kr.guildId = 40;
    GuildReplyPlan p = core::PlanGuildReply(kr, false);
    CHECK(!p.unknownOutcome && !p.holdAndReload && p.applyGuild && !p.refund && !p.endFence);
    kr.error = Error::Io;
    p = core::PlanGuildReply(kr, false);
    CHECK(p.unknownOutcome && p.holdAndReload && !p.applyGuild);

    // Applying the post-kick snapshot drops the kicked online player's guild binding.
    GuildRecord after = rec;
    after.members.erase(after.members.begin() + 3);  // 404 kicked
    core::SyncGuildCache(40, true, after);
    CHECK(mem->guildId == 0 && lead->guildId == 40 && offA->guildId == 40);
    CHECK(core::PrecheckGuildKick(*lead, 44).check == GuildKickCheck::TargetNotMember);

    gm.Erase(40);
    for (uint32_t s : {41u, 42u, 43u, 44u, 46u}) PlayerManager::GetInstance().RemovePlayer(s);

    // Worker path (leases disabled): authorization against a fresh LoadGuild.
    CHECK(svc.PostRegister(950, "gkick1", "password1") && svc.PostRegister(951, "gkick2", "password1") &&
          svc.PostRegister(952, "gkick3", "password1") && svc.PostRegister(953, "gkick4", "password1"));
    auto r = WaitReplies(svc, 4);
    CHECK(r.size() == 4);
    if (r.size() != 4) return;
    CHECK(svc.PostSelectOrCreate(954, r[0].account, "KkwLead", 0) && svc.PostSelectOrCreate(955, r[1].account, "KkwOff", 0) &&
          svc.PostSelectOrCreate(956, r[2].account, "KkwMem", 0) && svc.PostSelectOrCreate(957, r[3].account, "KkwOut", 0));
    r = WaitReplies(svc, 4);
    CHECK(r.size() == 4);
    if (r.size() != 4) return;
    const CharacterId L = r[0].character.id, O = r[1].character.id, M = r[2].character.id, X = r[3].character.id;
    CharacterRecord paid = r[0].character;
    paid.gold = 0;
    CHECK(svc.PostGuildCreate(958, paid, 0, "KickWork"));
    r = WaitReplies(svc, 1);
    CHECK(r.size() == 1 && r[0].error == Error::Ok);
    if (r.size() != 1) return;
    const GuildId g = r[0].guildId;
    CHECK(svc.PostGuildJoin(959, g, O, 50) && svc.PostGuildJoin(960, g, M, 50));
    WaitReplies(svc, 2);
    CHECK(svc.PostGuildSetRank(961, g, L, O, persist::GuildRank::Officer));
    WaitReplies(svc, 1);
    auto has = [](const Reply& rep, CharacterId c) {
        for (const auto& m : rep.guild.members) if (m.characterId == c) return true;
        return false;
    };
    CHECK(svc.PostGuildKick(962, g, M, O));   // member may not kick
    CHECK(svc.PostGuildKick(963, g, O, L));   // officer may not kick the leader
    CHECK(svc.PostGuildKick(964, g, O, O));   // self
    CHECK(svc.PostGuildKick(965, g, O, X));   // not a member
    CHECK(svc.PostGuildKick(966, g, X, M));   // outsider
    CHECK(svc.PostGuildKick(967, g, O, M));   // ok: officer kicks member
    CHECK(svc.PostGuildKick(968, g, O, M));   // already gone
    CHECK(svc.PostGuildKick(969, g, L, O));   // ok: leader kicks officer
    CHECK(svc.PostGuildKick(970, g + 9999, L, O));  // unknown guild
    r = WaitReplies(svc, 9);
    CHECK(r.size() == 9);
    if (r.size() != 9) return;
    CHECK(r[0].kind == Reply::Kind::GuildKick && r[0].error == Error::NotAuthorized && r[0].guildError == Error::Ok && has(r[0], O));
    CHECK(r[1].error == Error::NotAuthorized);
    CHECK(r[2].error == Error::NotAuthorized);
    CHECK(r[3].error == Error::NotInGuild);
    CHECK(r[4].error == Error::NotAuthorized);
    CHECK(r[5].error == Error::Ok && r[5].character.id == O && r[5].target == M && !has(r[5], M) && has(r[5], O));
    CHECK(r[6].error == Error::NotInGuild);
    CHECK(r[7].error == Error::Ok && !has(r[7], O) && has(r[7], L) && r[7].guild.members.size() == 1);
    CHECK(r[8].error == Error::NotFound);
}

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/guild_reconcile_test.db";
    for (const char* sfx : {"", "-wal", "-shm"}) std::remove((path + sfx).c_str());
    auto sr = PersistenceService::Start(WithFactoryOpener({path, 1000, 64, 32}));
    CHECK(sr.ok());
    if (!sr) { std::printf("guild_reconcile_tests: %d passed, %d failed\n", g_pass, g_fail); return 1; }
    auto svc = std::move(sr.value());
    {
        core::SaveCoordinator saves(*svc);
        TestGuildCreateUnknown(saves);
        TestSelectAndReloadGuildError(saves);
        TestReloadGuildCache();
        TestGuildCreateStale(saves);
        TestGuildAdmin(*svc);
        TestGuildKick(*svc);
        CHECK(saves.HoldCount() == 0 && saves.FenceCount() == 0);
    }
    std::printf("guild_reconcile_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
