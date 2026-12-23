#pragma once
// Durable SocialStore contract (schema v7) shared by social_store_tests (SQLite) and pg_social_store_tests
// (PostgreSQL). Owner: Claude. Stores come from the StoreFactory, so the factory wiring is covered too.
// Timing: TTL / retention values >= 150 ms and every sleep is at least 2.5x the TTL it waits out.
#include "GameStore.h"
#include "SocialStore.h"
#include "SocialStoreCommon.h"  // SocialEngine::SetPreCommitHookForTest
#include "StoreFactory.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace sstest {

using namespace mmo;
using namespace mmo::store;
using namespace mmo::store::social;
using services::ControlRole;
using services::SocialRequestId;

inline int g_pass = 0, g_fail = 0;
#define SS_CHECK(c) do { if (c) ++sstest::g_pass; else { ++sstest::g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Env {
    persist::IGameStore* game = nullptr;  // same database, registration enforcement OFF
    // Opens a social store on the database (factory); requireRegistration via StoreOptions.
    std::function<std::unique_ptr<ISocialStore>(const SocialConfig&, bool requireRegistration)> open;
    std::function<bool(const std::string&)> exec;        // raw SQL on a separate connection
    std::function<int64_t(const std::string&)> scalar;   // first column of first row, -1 on error / no row
    // Optional (PG): on = a pg_sleep(kSlowMs) BEFORE INSERT trigger on social_outbox; off = dropped again.
    std::function<void(bool)> slowOutboxInsert;
};
constexpr int kSlowMs = 1000;

constexpr uint64_t W = 7;
const AuthenticatedPeer kMap{11, 1, ControlRole::Map};
const NodeIdentity kSelf{21, 1};
const SocialRequestId kReq{1, 1};

inline void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

inline SocialConfig Config(SocialLimits l = {})
{
    SocialConfig c;
    c.self = kSelf;
    c.world = W;
    c.limits = l;
    return c;
}

inline SocialPublish Msg(uint64_t sender, uint64_t epoch, uint64_t clientLo, ChatScope scope, uint64_t target,
                         const std::string& text)
{
    SocialPublish p;
    p.world = W; p.sender = sender; p.senderLeaseEpoch = epoch; p.client = {epoch, clientLo};  // hi = creation lease epoch
    p.scope = scope; p.target = target; p.text = text;
    return p;
}

inline SocialAck AckOf(const SocialDelivery& d)
{
    SocialAck a;
    a.world = d.world; a.recipient = d.recipient; a.recipientLeaseEpoch = d.recipientLeaseEpoch;
    a.server = d.server; a.recipientSequence = d.recipientSequence;
    return a;
}

struct Actor {
    persist::CharacterId id = 0;
    uint64_t epoch = 0;
};

inline Actor MakeActor(Env& e, persist::AccountId acct, const std::string& name, uint32_t ttlMs = 60000)
{
    Actor a;
    auto c = e.game->CreateCharacter(acct, name, 0);
    SS_CHECK(c.ok());
    if (!c.ok()) return a;
    a.id = c.value();
    auto l = e.game->AcquireCharacterLease(a.id, {kMap.node, kMap.boot}, ttlMs);
    SS_CHECK(l.ok());
    if (l.ok()) a.epoch = l.value().epoch;
    return a;
}

inline int64_t Pending(Env& e, uint64_t recipient)
{
    return e.scalar("SELECT pending_count FROM social_mailboxes WHERE world_id=" + std::to_string(W) +
                    " AND recipient_id=" + std::to_string(recipient));
}

inline void SetNode(Env& e, uint64_t node, uint64_t boot, int role, bool enabled)
{
    const std::string n = std::to_string(node);
    SS_CHECK(e.exec("DELETE FROM registry_nodes WHERE node_id=" + n));
    SS_CHECK(e.exec("DELETE FROM registry_node_policy WHERE node_id=" + n));
    SS_CHECK(e.exec("INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(" + n + "," +
                    std::to_string(role) + "," + (enabled ? "TRUE" : "FALSE") + ")"));
    SS_CHECK(e.exec("INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(" + n + "," +
                    std::to_string(boot) + ",1," + std::to_string(role) + ")"));
}

inline void Run(Env& e)
{
    SS_CHECK(e.game->SchemaVersion() == 15);
    auto acct = e.game->CreateAccount("social_acct", "secret1");
    SS_CHECK(acct.ok());
    if (!acct.ok()) return;
    const auto A = acct.value();

    // ---- configuration validation (factory refuses inconsistent limits)
    {
        std::string err;
        SocialLimits bad;
        bad.dedupHorizonMs = bad.retentionMs - 1;
        SS_CHECK(e.open(Config(bad), false) == nullptr);
        SocialConfig noWorld = Config();
        noWorld.world = 0;
        SS_CHECK(e.open(noWorld, false) == nullptr);
    }

    auto S = e.open(Config(), false);
    SS_CHECK(S != nullptr);
    if (!S) return;
    ISocialStore& s = *S;

    Actor a = MakeActor(e, A, "SoAlice"), b = MakeActor(e, A, "SoBob"), c = MakeActor(e, A, "SoCarl");

    // ---- input / scope / identity refusals
    {
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch, 1, ChatScope::Party, 5, "hi")).status == SocialStatus::Unsupported);
        auto bad = Msg(a.id, a.epoch, 1, ChatScope::Whisper, b.id, std::string("bad\ntext"));
        SS_CHECK(s.Publish(kMap, kReq, bad).status == SocialStatus::InvalidInput);
        auto otherWorld = Msg(a.id, a.epoch, 1, ChatScope::Whisper, b.id, "hi");
        otherWorld.world = W + 1;
        SS_CHECK(s.Publish(kMap, kReq, otherWorld).status == SocialStatus::Unauthorized);
        AuthenticatedPeer social{11, 1, ControlRole::Social};
        SS_CHECK(s.Publish(social, kReq, Msg(a.id, a.epoch, 1, ChatScope::Whisper, b.id, "hi")).status == SocialStatus::Unauthorized);
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch, 1, ChatScope::Whisper, 0x7fffffff0ULL, "hi")).status == SocialStatus::NotFound);
        // Ids above INT64_MAX are refused at the API boundary (BIGINT keys: SQL and C++ lock orders must agree).
        SS_CHECK(s.Publish(kMap, kReq, Msg(0x8000000000000001ULL, a.epoch, 1, ChatScope::Whisper, b.id, "hi")).status == SocialStatus::InvalidInput);
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch, 1, ChatScope::Whisper, 0x8000000000000001ULL, "hi")).status == SocialStatus::InvalidInput);
        SS_CHECK(s.PollPending(kMap, W, 0x8000000000000001ULL, 1, 10, 1024).status == SocialStatus::InvalidInput);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == 0);
    }

    // ---- lease refusal: wrong epoch, wrong boot, expired lease (DB clock)
    {
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch + 1, 2, ChatScope::Whisper, b.id, "x")).status == SocialStatus::NotOwner);
        AuthenticatedPeer otherBoot{kMap.node, 2, ControlRole::Map};
        SS_CHECK(s.Publish(otherBoot, kReq, Msg(a.id, a.epoch, 2, ChatScope::Whisper, b.id, "x")).status == SocialStatus::NotOwner);
        Actor shortLived = MakeActor(e, A, "SoShort", 150);
        Sleep(400);
        SS_CHECK(s.Publish(kMap, kReq, Msg(shortLived.id, shortLived.epoch, 2, ChatScope::Whisper, b.id, "x")).status ==
                 SocialStatus::ExpiredLease);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == 0);
    }

    // ---- publish dedup / conflict: same content -> same receipt, no new ID, no rate charge
    SocialReceipt r1 = s.Publish(kMap, kReq, Msg(a.id, a.epoch, 10, ChatScope::Whisper, b.id, "hello bob"));
    SS_CHECK(r1.status == SocialStatus::Ok && r1.server && r1.recipientCount && *r1.recipientCount == 1);
    {
        const int64_t charged = e.scalar("SELECT publishes FROM social_sender_limits WHERE sender_id=" + std::to_string(a.id));
        SS_CHECK(charged == 1);
        SocialReceipt again = s.Publish(kMap, SocialRequestId{9, 9}, Msg(a.id, a.epoch, 10, ChatScope::Whisper, b.id, "hello bob"));
        SS_CHECK(again.status == SocialStatus::Ok && again.server && r1.server && *again.server == *r1.server &&
                 again.recipientCount == r1.recipientCount);
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch, 10, ChatScope::Whisper, b.id, "hello BOB")).status == SocialStatus::Conflict);
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch, 10, ChatScope::Whisper, c.id, "hello bob")).status == SocialStatus::Conflict);
        // A replay is still authorized first: a wrong epoch is refused even for the identical message.
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch + 5, 10, ChatScope::Whisper, b.id, "hello bob")).status == SocialStatus::NotOwner);
        SS_CHECK(e.scalar("SELECT publishes FROM social_sender_limits WHERE sender_id=" + std::to_string(a.id)) == charged);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == 1);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_outbox") == 1);
        SS_CHECK(Pending(e, b.id) == 1);
    }

    // ---- delivery, inbox dedup and ack exactness
    {
        SS_CHECK(s.PollPending(kMap, W, b.id, b.epoch, 0, 1024).status == SocialStatus::InvalidInput);
        SS_CHECK(s.PollPending(kMap, W, b.id, b.epoch, 10, 100).status == SocialStatus::InvalidInput);
        SS_CHECK(s.PollPending(kMap, W, b.id, b.epoch + 1, 10, 1024).status == SocialStatus::NotOwner);
        PollResult p = s.PollPending(kMap, W, b.id, b.epoch, 10, 1024);
        SS_CHECK(p.status == SocialStatus::Ok && p.deliveries.size() == 1);
        if (p.deliveries.size() == 1) {
            const SocialDelivery d = p.deliveries[0];
            SS_CHECK(d.sender == a.id && d.text == "hello bob" && r1.server && d.server == *r1.server && d.recipientSequence == 1);
            // Ack before the durable inbox accept: nothing to acknowledge.
            SS_CHECK(s.Ack(kMap, kReq, AckOf(d)).status == SocialStatus::NotFound);
            InboxResult in = s.InboxAccept(kMap, d);
            SS_CHECK(in.status == SocialStatus::Ok && in.outcome == InboxOutcome::Accepted);
            in = s.InboxAccept(kMap, d);
            SS_CHECK(in.status == SocialStatus::Ok && in.outcome == InboxOutcome::Duplicate);
            SocialDelivery changed = d;
            changed.text = "hello bot";
            SS_CHECK(s.InboxAccept(kMap, changed).status == SocialStatus::Conflict);
            changed = d;
            changed.recipientSequence = 2;
            SS_CHECK(s.InboxAccept(kMap, changed).status == SocialStatus::Conflict);
            changed = d;
            changed.recipientLeaseEpoch = d.recipientLeaseEpoch + 1;  // not the current owner epoch
            SS_CHECK(s.InboxAccept(kMap, changed).status == SocialStatus::NotOwner);
            // Exact ack only.
            SocialAck wrong = AckOf(d);
            wrong.recipientSequence = 2;
            SS_CHECK(s.Ack(kMap, kReq, wrong).status == SocialStatus::NotFound);
            wrong = AckOf(d);
            wrong.server.hi ^= 1;
            SS_CHECK(s.Ack(kMap, kReq, wrong).status == SocialStatus::NotFound);
            wrong = AckOf(d);
            wrong.recipientSequence = 0x8000000000000001ULL;
            SS_CHECK(s.Ack(kMap, kReq, wrong).status == SocialStatus::NotFound);
            wrong = AckOf(d);
            wrong.recipient = a.id;
            wrong.recipientLeaseEpoch = a.epoch;
            SS_CHECK(s.Ack(kMap, kReq, wrong).status == SocialStatus::NotFound);
            SS_CHECK(Pending(e, b.id) == 1);
            SocialAckResult ok = s.Ack(kMap, kReq, AckOf(d));
            SS_CHECK(ok.status == SocialStatus::Ok);
            SS_CHECK(s.Ack(kMap, kReq, AckOf(d)).status == SocialStatus::Ok);  // lost reply: identical retry
            SS_CHECK(Pending(e, b.id) == 0);
            SS_CHECK(s.PollPending(kMap, W, b.id, b.epoch, 10, 1024).deliveries.empty());
        }
    }

    // ---- recipient sequence: strictly increasing per recipient over several senders
    {
        SS_CHECK(s.Publish(kMap, kReq, Msg(c.id, c.epoch, 1, ChatScope::Whisper, b.id, "from carl")).status == SocialStatus::Ok);
        SS_CHECK(s.Publish(kMap, kReq, Msg(a.id, a.epoch, 11, ChatScope::Whisper, b.id, "again")).status == SocialStatus::Ok);
        PollResult p = s.PollPending(kMap, W, b.id, b.epoch, 10, 1024);
        SS_CHECK(p.status == SocialStatus::Ok && p.deliveries.size() == 2);
        if (p.deliveries.size() == 2)
            SS_CHECK(p.deliveries[0].recipientSequence == 2 && p.deliveries[1].recipientSequence == 3 &&
                     p.deliveries[0].text == "from carl");
        // byte budget bounds the batch (512 >= first text, second still fits; limit 1 stops after one)
        SS_CHECK(s.PollPending(kMap, W, b.id, b.epoch, 1, 1024).deliveries.size() == 1);
        for (const auto& d : p.deliveries) {
            SS_CHECK(s.InboxAccept(kMap, d).outcome == InboxOutcome::Accepted);
            SS_CHECK(s.Ack(kMap, kReq, AckOf(d)).status == SocialStatus::Ok);
        }
        SS_CHECK(Pending(e, b.id) == 0);
    }

    // ---- guild scope: membership, generation invalidation after leave + rejoin, kick, disband
    {
        Actor g1 = MakeActor(e, A, "SoGuildLead"), g2 = MakeActor(e, A, "SoGuildMem"), g3 = MakeActor(e, A, "SoGuildThird");
        Actor outsider = MakeActor(e, A, "SoOutsider");
        auto gid = e.game->CreateGuild(g1.id, "SoGuild");
        SS_CHECK(gid.ok());
        if (!gid.ok()) return;
        const uint64_t G = uint64_t(gid.value());
        SS_CHECK(e.game->AddGuildMember(gid.value(), g2.id).ok());
        SS_CHECK(e.game->AddGuildMember(gid.value(), g3.id).ok());
        SS_CHECK(s.Publish(kMap, kReq, Msg(outsider.id, outsider.epoch, 1, ChatScope::Guild, G, "let me in")).status ==
                 SocialStatus::Unauthorized);
        SS_CHECK(s.Publish(kMap, kReq, Msg(g1.id, g1.epoch, 1, ChatScope::Guild, 0x7ffffff0ULL, "x")).status == SocialStatus::NotFound);
        SocialReceipt gr = s.Publish(kMap, kReq, Msg(g1.id, g1.epoch, 1, ChatScope::Guild, G, "guild hello"));
        SS_CHECK(gr.status == SocialStatus::Ok && gr.recipientCount && *gr.recipientCount == 3);  // sender included

        // g2 takes a delivery candidate, then leaves and rejoins before accepting it.
        PollResult before = s.PollPending(kMap, W, g2.id, g2.epoch, 10, 1024);
        SS_CHECK(before.status == SocialStatus::Ok && before.deliveries.size() == 1);
        const int64_t gen1 = e.scalar("SELECT generation FROM guild_members WHERE character_id=" + std::to_string(g2.id));
        SS_CHECK(e.game->RemoveGuildMember(gid.value(), g2.id).ok());
        SS_CHECK(e.game->AddGuildMember(gid.value(), g2.id).ok());
        const int64_t gen2 = e.scalar("SELECT generation FROM guild_members WHERE character_id=" + std::to_string(g2.id));
        SS_CHECK(gen1 > 0 && gen2 > gen1);  // rejoin never reuses the old generation
        if (before.deliveries.size() == 1) {
            InboxResult in = s.InboxAccept(kMap, before.deliveries[0]);
            SS_CHECK(in.status == SocialStatus::Ok && in.outcome == InboxOutcome::Cancelled);
            SS_CHECK(s.Ack(kMap, kReq, AckOf(before.deliveries[0])).status == SocialStatus::NotFound);
        }
        SS_CHECK(Pending(e, g2.id) == 0);  // quota reclaimed once
        SS_CHECK(s.PollPending(kMap, W, g2.id, g2.epoch, 10, 1024).deliveries.empty());
        // A message published after the rejoin is delivered under the new generation.
        SS_CHECK(s.Publish(kMap, kReq, Msg(g1.id, g1.epoch, 2, ChatScope::Guild, G, "welcome back")).status == SocialStatus::Ok);
        PollResult after = s.PollPending(kMap, W, g2.id, g2.epoch, 10, 1024);
        SS_CHECK(after.deliveries.size() == 1 && after.deliveries[0].text == "welcome back");
        if (after.deliveries.size() == 1)
            SS_CHECK(s.InboxAccept(kMap, after.deliveries[0]).outcome == InboxOutcome::Accepted);

        // Kick of g3 (fenced path) with two pending entries: Poll cancels both lazily, nothing delivered.
        SS_CHECK(Pending(e, g3.id) == 2);
        SS_CHECK(e.game->RemoveGuildMember(gid.value(), g3.id, persist::CharacterFence{g3.id, {kMap.node, kMap.boot}, g3.epoch}).ok());
        PollResult kicked = s.PollPending(kMap, W, g3.id, g3.epoch, 10, 1024);
        SS_CHECK(kicked.status == SocialStatus::Ok && kicked.deliveries.empty());
        SS_CHECK(Pending(e, g3.id) == 0);
        SS_CHECK(e.scalar("SELECT reclaimed_count FROM social_mailboxes WHERE recipient_id=" + std::to_string(g3.id)) == 2);
        SS_CHECK(s.Publish(kMap, kReq, Msg(g3.id, g3.epoch, 1, ChatScope::Guild, G, "still here?")).status == SocialStatus::Unauthorized);

        // Disband (leader leaves): pending guild entries are cancelled, guild publishes find no guild.
        SS_CHECK(s.Publish(kMap, kReq, Msg(g1.id, g1.epoch, 3, ChatScope::Guild, G, "last words")).status == SocialStatus::Ok);
        PollResult last = s.PollPending(kMap, W, g2.id, g2.epoch, 10, 1024);
        SS_CHECK(e.game->RemoveGuildMember(gid.value(), g1.id).ok());
        SocialDelivery lastWords;
        for (const auto& d : last.deliveries) if (d.text == "last words") lastWords = d;
        SS_CHECK(lastWords.recipientSequence != 0);
        if (lastWords.recipientSequence) SS_CHECK(s.InboxAccept(kMap, lastWords).outcome == InboxOutcome::Cancelled);
        // The accepted entry of g2 stays in the inbox: a redelivery is a Duplicate, never revoked history.
        if (after.deliveries.size() == 1) SS_CHECK(s.InboxAccept(kMap, after.deliveries[0]).outcome == InboxOutcome::Duplicate);
        SS_CHECK(s.Publish(kMap, kReq, Msg(g1.id, g1.epoch, 4, ChatScope::Guild, G, "anyone?")).status == SocialStatus::NotFound);
    }

    // ---- quotas: per-recipient pending count, all-or-nothing guild fanout, fanout limit, sender rate
    {
        SocialLimits l;
        l.maxPendingPerRecipient = 2;
        l.maxFanout = 3;
        l.rateWindowMs = 0x7fffffff;  // one window for the whole test
        l.publishesPerWindow = 1000;
        auto Q = e.open(Config(l), false);
        SS_CHECK(Q != nullptr);
        if (!Q) return;
        Actor q1 = MakeActor(e, A, "SoQuotaA"), q2 = MakeActor(e, A, "SoQuotaB"), q3 = MakeActor(e, A, "SoQuotaC");
        Actor q4 = MakeActor(e, A, "SoQuotaD");
        SS_CHECK(Q->Publish(kMap, kReq, Msg(q1.id, q1.epoch, 1, ChatScope::Whisper, q3.id, "one")).status == SocialStatus::Ok);
        SS_CHECK(Q->Publish(kMap, kReq, Msg(q1.id, q1.epoch, 2, ChatScope::Whisper, q3.id, "two")).status == SocialStatus::Ok);
        const int64_t msgs = e.scalar("SELECT COUNT(*) FROM social_messages");
        SS_CHECK(Q->Publish(kMap, kReq, Msg(q1.id, q1.epoch, 3, ChatScope::Whisper, q3.id, "three")).status == SocialStatus::Overloaded);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == msgs);
        auto gid = e.game->CreateGuild(q1.id, "SoQuotaG");
        SS_CHECK(gid.ok());
        if (!gid.ok()) return;
        SS_CHECK(e.game->AddGuildMember(gid.value(), q2.id).ok());
        SS_CHECK(e.game->AddGuildMember(gid.value(), q3.id).ok());
        // q3's mailbox is full: the whole guild publish is refused, no partial outbox / sequence for q1 / q2.
        const int64_t seqQ2 = e.scalar("SELECT COALESCE(MAX(last_seq), 0) FROM social_mailboxes WHERE recipient_id=" + std::to_string(q2.id));
        const int64_t charged = e.scalar("SELECT publishes FROM social_sender_limits WHERE sender_id=" + std::to_string(q1.id));
        SS_CHECK(Q->Publish(kMap, kReq, Msg(q1.id, q1.epoch, 4, ChatScope::Guild, uint64_t(gid.value()), "all")).status ==
                 SocialStatus::Overloaded);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == msgs);
        SS_CHECK(e.scalar("SELECT COALESCE(MAX(last_seq), 0) FROM social_mailboxes WHERE recipient_id=" + std::to_string(q2.id)) == seqQ2);
        SS_CHECK(e.scalar("SELECT publishes FROM social_sender_limits WHERE sender_id=" + std::to_string(q1.id)) == charged);
        // Fanout limit (3): a fourth member makes every guild publish Overloaded.
        SS_CHECK(e.game->AddGuildMember(gid.value(), q4.id).ok());
        SS_CHECK(Q->Publish(kMap, kReq, Msg(q2.id, q2.epoch, 1, ChatScope::Guild, uint64_t(gid.value()), "big")).status ==
                 SocialStatus::Overloaded);

        SocialLimits r;
        r.rateWindowMs = 0x7fffffff;
        r.publishesPerWindow = 2;
        auto R = e.open(Config(r), false);
        SS_CHECK(R != nullptr);
        if (!R) return;
        Actor rs = MakeActor(e, A, "SoRate");
        SS_CHECK(R->Publish(kMap, kReq, Msg(rs.id, rs.epoch, 1, ChatScope::Whisper, q4.id, "r1")).status == SocialStatus::Ok);
        SS_CHECK(R->Publish(kMap, kReq, Msg(rs.id, rs.epoch, 1, ChatScope::Whisper, q4.id, "r1")).status == SocialStatus::Ok);  // replay: free
        SS_CHECK(R->Publish(kMap, kReq, Msg(rs.id, rs.epoch, 2, ChatScope::Whisper, q4.id, "r2")).status == SocialStatus::Ok);
        SS_CHECK(R->Publish(kMap, kReq, Msg(rs.id, rs.epoch, 3, ChatScope::Whisper, q4.id, "r3")).status == SocialStatus::Overloaded);
    }

    // ---- expiry: CancelExpired (DB clock), quota reclaimed exactly once; dedup horizon -> ResyncRequired
    {
        SocialLimits l;
        l.retentionMs = 400;  // the two publishes + poll below must finish well inside it
        l.dedupHorizonMs = 400;
        auto X = e.open(Config(l), false);
        SS_CHECK(X != nullptr);
        if (!X) return;
        Actor x1 = MakeActor(e, A, "SoExpA"), x2 = MakeActor(e, A, "SoExpB");
        SS_CHECK(X->Publish(kMap, kReq, Msg(x1.id, x1.epoch, 1, ChatScope::Whisper, x2.id, "soon gone")).status == SocialStatus::Ok);
        SS_CHECK(X->Publish(kMap, kReq, Msg(x1.id, x1.epoch, 2, ChatScope::Whisper, x2.id, "also gone")).status == SocialStatus::Ok);
        PollResult p = X->PollPending(kMap, W, x2.id, x2.epoch, 10, 1024);
        SS_CHECK(p.deliveries.size() == 2);
        SS_CHECK(Pending(e, x2.id) == 2);
        Sleep(1000);
        // The client-ID tombstone outlived its retry horizon: an old retry is never a new message while it exists.
        SS_CHECK(X->Publish(kMap, kReq, Msg(x1.id, x1.epoch, 1, ChatScope::Whisper, x2.id, "soon gone")).status ==
                 SocialStatus::ResyncRequired);
        const int64_t msgsBefore = e.scalar("SELECT COUNT(*) FROM social_messages");
        // limit 1: cancels the entry of message 1 and purges message 1 only (message 2 still has a Pending entry).
        CancelResult cr = X->CancelExpired(1);
        SS_CHECK(cr.status == SocialStatus::Ok && cr.cancelled == 1 && cr.purged == 1);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == msgsBefore - 1);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + std::to_string(x1.id) +
                          " AND client_lo=2") == 1);
        cr = X->CancelExpired(10);
        SS_CHECK(cr.status == SocialStatus::Ok && cr.cancelled == 1 && cr.purged == 1);
        cr = X->CancelExpired(10);
        SS_CHECK(cr.status == SocialStatus::Ok && cr.cancelled == 0 && cr.purged == 0);
        SS_CHECK(X->CancelExpired(0).status == SocialStatus::InvalidInput);
        SS_CHECK(Pending(e, x2.id) == 0);
        SS_CHECK(e.scalar("SELECT reclaimed_count FROM social_mailboxes WHERE recipient_id=" + std::to_string(x2.id)) == 2);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + std::to_string(x1.id)) == 0);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_outbox WHERE recipient_id=" + std::to_string(x2.id)) == 0);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages") == msgsBefore - 2);  // other horizons untouched
        if (!p.deliveries.empty()) {
            // Purged entry: a late redelivery finds nothing (never re-accepted).
            InboxResult in = X->InboxAccept(kMap, p.deliveries[0]);
            SS_CHECK(in.status == SocialStatus::NotFound);
        }
        // After the purge the sender's dedup floor covers the purged IDs: a retry is ResyncRequired, never recreated.
        SS_CHECK(e.scalar("SELECT floor_lo FROM social_sender_dedup_floor WHERE sender_id=" + std::to_string(x1.id)) == 2);
        SS_CHECK(X->Publish(kMap, kReq, Msg(x1.id, x1.epoch, 1, ChatScope::Whisper, x2.id, "soon gone")).status ==
                 SocialStatus::ResyncRequired);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + std::to_string(x1.id)) == 0);
        // Sequence keeps increasing after cancellations and purges (gaps allowed).
        SS_CHECK(X->Publish(kMap, kReq, Msg(x1.id, x1.epoch, 3, ChatScope::Whisper, x2.id, "fresh")).status == SocialStatus::Ok);
        PollResult q = X->PollPending(kMap, W, x2.id, x2.epoch, 10, 1024);
        SS_CHECK(q.deliveries.size() == 1 && q.deliveries[0].recipientSequence == 3);
        // A pending (not yet expired) entry keeps its message even when the horizon check would pass: nothing purged.
        SS_CHECK(X->CancelExpired(10).purged == 0);
    }

    // ---- purge bound: at most `limit` tombstones per call; Acked entries do not keep a message alive
    // R-30: horizon 1500 ms (not 400) so that 3 publishes + poll + 3 accept/ack finish inside it under ctest -j4 load.
    {
        SocialLimits l;
        l.retentionMs = 1500;
        l.dedupHorizonMs = 1500;
        auto X = e.open(Config(l), false);
        SS_CHECK(X != nullptr);
        if (!X) return;
        // Drain the short-horizon leftovers of the block above first (they expire / pass their horizon too).
        Sleep(1000);
        for (int i = 0; i < 10; ++i) {
            CancelResult d = X->CancelExpired(10);
            if (d.status == SocialStatus::Ok && d.cancelled == 0 && d.purged == 0) break;
        }
        Actor y1 = MakeActor(e, A, "SoPurgeA"), y2 = MakeActor(e, A, "SoPurgeB");
        for (uint64_t i = 1; i <= 3; ++i)
            SS_CHECK(X->Publish(kMap, kReq, Msg(y1.id, y1.epoch, i, ChatScope::Whisper, y2.id, "p" + std::to_string(i))).status ==
                     SocialStatus::Ok);
        PollResult p = X->PollPending(kMap, W, y2.id, y2.epoch, 10, 1024);
        SS_CHECK(p.deliveries.size() == 3);
        for (const auto& d : p.deliveries) {  // all acked: no pending entry left, nothing to cancel later
            SS_CHECK(X->InboxAccept(kMap, d).outcome == InboxOutcome::Accepted);
            SS_CHECK(X->Ack(kMap, kReq, AckOf(d)).status == SocialStatus::Ok);
        }
        SS_CHECK(X->CancelExpired(10).purged == 0);  // horizon not reached yet
        Sleep(3750);  // 2.5x the 1500 ms horizon
        const std::string mine = "SELECT COUNT(*) FROM social_messages WHERE sender_id=" + std::to_string(y1.id);
        CancelResult cr = X->CancelExpired(2);
        SS_CHECK(cr.status == SocialStatus::Ok && cr.cancelled == 0 && cr.purged == 2);
        SS_CHECK(e.scalar(mine) == 1);
        cr = X->CancelExpired(2);
        SS_CHECK(cr.status == SocialStatus::Ok && cr.purged == 1);
        SS_CHECK(e.scalar(mine) == 0);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_outbox WHERE recipient_id=" + std::to_string(y2.id)) == 0);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_inbox WHERE recipient_id=" + std::to_string(y2.id)) == 0);  // inbox rows purged with their entries
        SS_CHECK(Pending(e, y2.id) == 0);
    }

    // ---- client-ID contract + sender dedup floor (v10)
    {
        SocialLimits l;
        l.retentionMs = 400;
        l.dedupHorizonMs = 400;
        l.rateWindowMs = 0x7fffffff;
        l.publishesPerWindow = 1000;
        auto X = e.open(Config(l), false);
        auto X2 = e.open(Config(l), false);
        SS_CHECK(X != nullptr && X2 != nullptr);
        if (!X || !X2) return;
        Actor f1 = MakeActor(e, A, "SoFloorA"), f2 = MakeActor(e, A, "SoFloorB");
        const std::string fs = std::to_string(f1.id);
        auto floorHi = [&] { return e.scalar("SELECT floor_hi FROM social_sender_dedup_floor WHERE sender_id=" + fs); };
        auto floorLo = [&] { return e.scalar("SELECT floor_lo FROM social_sender_dedup_floor WHERE sender_id=" + fs); };
        auto rows = [&](uint64_t lo) {
            return e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + fs + " AND client_lo=" + std::to_string(lo));
        };
        auto charged = [&] { return e.scalar("SELECT COALESCE(SUM(publishes), 0) FROM social_sender_limits WHERE sender_id=" + fs); };
        auto drain = [&] {  // accept + ack every pending entry of f2 (nothing left Pending)
            PollResult p = X->PollPending(kMap, W, f2.id, f2.epoch, 50, 1024 * 64);
            for (const auto& d : p.deliveries) {
                SS_CHECK(X->InboxAccept(kMap, d).status == SocialStatus::Ok);
                SS_CHECK(X->Ack(kMap, kReq, AckOf(d)).status == SocialStatus::Ok);
            }
        };
        auto purgeAll = [&] { for (int i = 0; i < 20 && X->CancelExpired(50).purged > 0; ++i) {} };
        // Invalid IDs (after a passing fence): hi = 0, lo = 0, hi above the current epoch.
        SocialPublish bad = Msg(f1.id, f1.epoch, 1, ChatScope::Whisper, f2.id, "bad");
        bad.client = {0, 1};
        SS_CHECK(X->Publish(kMap, kReq, bad).status == SocialStatus::InvalidInput);
        bad.client = {f1.epoch, 0};
        SS_CHECK(X->Publish(kMap, kReq, bad).status == SocialStatus::InvalidInput);
        bad.client = {f1.epoch + 1, 1};
        SS_CHECK(X->Publish(kMap, kReq, bad).status == SocialStatus::InvalidInput);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + fs) == 0);

        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 1, ChatScope::Whisper, f2.id, "f1")).status == SocialStatus::Ok);
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 2, ChatScope::Whisper, f2.id, "f2")).status == SocialStatus::Ok);
        drain();
        Sleep(1000);
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 2, ChatScope::Whisper, f2.id, "f2")).status == SocialStatus::ResyncRequired);
        purgeAll();
        SS_CHECK(rows(1) == 0 && rows(2) == 0);
        SS_CHECK(floorHi() == int64_t(f1.epoch) && floorLo() == 2);  // raised by the purge
        const int64_t c0 = charged();
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 2, ChatScope::Whisper, f2.id, "f2")).status == SocialStatus::ResyncRequired);
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 1, ChatScope::Whisper, f2.id, "other")).status == SocialStatus::ResyncRequired);
        SS_CHECK(rows(1) == 0 && rows(2) == 0 && charged() == c0);  // no new row, no rate charge
        // Above the floor still works (also an out-of-order smaller unseen ID that is still above the floor).
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 10, ChatScope::Whisper, f2.id, "f10")).status == SocialStatus::Ok);
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 5, ChatScope::Whisper, f2.id, "f5")).status == SocialStatus::Ok);
        drain();
        Sleep(1000);
        SS_CHECK(X->CancelExpired(1).purged == 1);  // oldest horizon first: lo 10
        SS_CHECK(floorLo() == 10 && rows(5) == 1);
        SS_CHECK(X->CancelExpired(1).purged == 1);  // lo 5: the floor never lowers
        SS_CHECK(floorHi() == int64_t(f1.epoch) && floorLo() == 10 && rows(5) == 0);
        SS_CHECK(X->Publish(kMap, kReq, Msg(f1.id, f1.epoch, 7, ChatScope::Whisper, f2.id, "f7")).status == SocialStatus::ResyncRequired);
        SS_CHECK(rows(7) == 0);

        // New owner: an old message keeps its original hi and dedups to the same receipt under the new epoch.
        {
            auto Y = e.open(Config(), false);  // default (long) horizon
            SS_CHECK(Y != nullptr);
            if (!Y) return;
            Actor f3 = MakeActor(e, A, "SoFloorOwner", 300);
            SocialReceipt old = Y->Publish(kMap, kReq, Msg(f3.id, f3.epoch, 20, ChatScope::Whisper, f2.id, "f20"));
            SS_CHECK(old.status == SocialStatus::Ok);
            Sleep(800);  // lease expires -> reacquire with epoch + 1
            auto l2 = e.game->AcquireCharacterLease(f3.id, {kMap.node, kMap.boot}, 60000);
            SS_CHECK(l2.ok() && l2.value().epoch == f3.epoch + 1);
            const uint64_t e2 = l2.ok() ? l2.value().epoch : f3.epoch + 1;
            SocialPublish retry = Msg(f3.id, e2, 20, ChatScope::Whisper, f2.id, "f20");
            retry.client = {f3.epoch, 20};
            SocialReceipt again = Y->Publish(kMap, kReq, retry);
            SS_CHECK(again.status == SocialStatus::Ok && again.server && old.server && *again.server == *old.server);
            SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + std::to_string(f3.id)) == 1);
            retry.client = {e2 + 1, 1};  // above the new current epoch
            SS_CHECK(Y->Publish(kMap, kReq, retry).status == SocialStatus::InvalidInput);
            SS_CHECK(Y->Publish(kMap, kReq, Msg(f3.id, e2, 1, ChatScope::Whisper, f2.id, "e2 first")).status == SocialStatus::Ok);
            drain();
        }

        // Concurrent purge (connection 1) vs publish of the same expired ID (connection 2): never recreated.
        for (uint64_t round = 1; round <= 4; ++round) {
            const SocialPublish m = Msg(f1.id, f1.epoch, 100 + round, ChatScope::Whisper, f2.id, "race" + std::to_string(round));
            SS_CHECK(X->Publish(kMap, kReq, m).status == SocialStatus::Ok);
            drain();
            Sleep(1000);
            SocialReceipt pr;
            CancelResult cr;
            std::atomic<int> ready{0};
            std::thread ta([&] { ready.fetch_add(1); while (ready.load() < 2) std::this_thread::yield(); cr = X->CancelExpired(50); });
            std::thread tb([&] { ready.fetch_add(1); while (ready.load() < 2) std::this_thread::yield(); pr = X2->Publish(kMap, kReq, m); });
            ta.join();
            tb.join();
            SS_CHECK(pr.status == SocialStatus::ResyncRequired || pr.status == SocialStatus::RetryLater);
            SS_CHECK(cr.status == SocialStatus::Ok || cr.status == SocialStatus::RetryLater);
            purgeAll();
            SS_CHECK(rows(100 + round) == 0);
            SS_CHECK(X2->Publish(kMap, kReq, m).status == SocialStatus::ResyncRequired && rows(100 + round) == 0);
            SS_CHECK(floorHi() == int64_t(f1.epoch) && floorLo() == int64_t(100 + round));
        }
    }

    // ---- final pre-COMMIT fence recheck: a transaction that outlives the actor's lease writes nothing
    {
        auto F = e.open(Config(), false);
        auto* eng = dynamic_cast<SocialEngine*>(F.get());
        SS_CHECK(eng != nullptr);
        if (!eng) return;
        Actor longB = MakeActor(e, A, "SoFenceB");
        auto counts = [&e] {
            return std::to_string(e.scalar("SELECT COUNT(*) FROM social_messages")) + "/" +
                   std::to_string(e.scalar("SELECT COUNT(*) FROM social_outbox")) + "/" +
                   std::to_string(e.scalar("SELECT COUNT(*) FROM social_inbox")) + "/" +
                   std::to_string(e.scalar("SELECT COALESCE(SUM(last_seq + pending_count + pending_bytes), 0) FROM social_mailboxes")) +
                   "/" + std::to_string(e.scalar("SELECT COALESCE(SUM(publishes), 0) FROM social_sender_limits"));
        };
        // Sender side: Publish passes the first fence check, then stalls past the 300 ms lease before COMMIT.
        {
            Actor shortA = MakeActor(e, A, "SoFenceA", 300);
            const std::string before = counts();
            eng->SetPreCommitHookForTest([] { Sleep(800); });
            SocialReceipt r = F->Publish(kMap, kReq, Msg(shortA.id, shortA.epoch, 1, ChatScope::Whisper, longB.id, "late"));
            eng->SetPreCommitHookForTest(nullptr);
            SS_CHECK(r.status == SocialStatus::ExpiredLease && !r.server);
            SS_CHECK(counts() == before);
        }
        // Recipient side: InboxAccept / Ack / PollPending stall past the recipient's 600 ms lease -> nothing written.
        {
            Actor shortR = MakeActor(e, A, "SoFenceR", 600);
            SS_CHECK(F->Publish(kMap, kReq, Msg(longB.id, longB.epoch, 50, ChatScope::Whisper, shortR.id, "to short")).status ==
                     SocialStatus::Ok);
            PollResult p = F->PollPending(kMap, W, shortR.id, shortR.epoch, 10, 1024);
            SS_CHECK(p.status == SocialStatus::Ok && p.deliveries.size() == 1);
            if (p.deliveries.size() == 1) {
                const std::string before = counts();
                eng->SetPreCommitHookForTest([] { Sleep(1500); });
                InboxResult in = F->InboxAccept(kMap, p.deliveries[0]);
                eng->SetPreCommitHookForTest(nullptr);
                SS_CHECK(in.status == SocialStatus::ExpiredLease);
                SS_CHECK(counts() == before);
                SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_inbox WHERE recipient_id=" + std::to_string(shortR.id)) == 0);
                SS_CHECK(Pending(e, shortR.id) == 1);
            }
        }
        // PG only: the slow statement itself (pg_sleep trigger on social_outbox) outlives the sender's lease.
        if (e.slowOutboxInsert) {
            Actor shortA = MakeActor(e, A, "SoFenceSlow", 300);
            const std::string before = counts();
            e.slowOutboxInsert(true);
            SocialReceipt r = F->Publish(kMap, kReq, Msg(shortA.id, shortA.epoch, 1, ChatScope::Whisper, longB.id, "slow"));
            e.slowOutboxInsert(false);
            SS_CHECK(r.status == SocialStatus::ExpiredLease && !r.server);
            SS_CHECK(counts() == before);
        }
    }

    // ---- registration enforcement: Social self (role Social) and the Map peer (role Map), every call
    {
        auto Rg = e.open(Config(), true);
        SS_CHECK(Rg != nullptr);
        if (!Rg) return;
        Actor r1a = MakeActor(e, A, "SoRegA"), r1b = MakeActor(e, A, "SoRegB");
        auto pub = [&](uint64_t lo) { return Rg->Publish(kMap, kReq, Msg(r1a.id, r1a.epoch, lo, ChatScope::Whisper, r1b.id, "reg")).status; };
        SS_CHECK(pub(1) == SocialStatus::Unauthorized);  // no registry rows at all
        SetNode(e, kSelf.node, kSelf.boot, 4, true);
        SS_CHECK(pub(1) == SocialStatus::Unauthorized);  // Map peer still unregistered
        SetNode(e, kMap.node, kMap.boot, 4, true);       // registered with the wrong role
        SS_CHECK(pub(1) == SocialStatus::Unauthorized);
        SetNode(e, kMap.node, kMap.boot, 3, true);
        SS_CHECK(pub(1) == SocialStatus::Ok);
        SetNode(e, kMap.node, kMap.boot, 3, false);       // policy disabled: even the identical retry is refused
        SS_CHECK(pub(1) == SocialStatus::Unauthorized);
        SS_CHECK(Rg->PollPending(kMap, W, r1b.id, r1b.epoch, 10, 1024).status == SocialStatus::Unauthorized);
        SetNode(e, kMap.node, kMap.boot, 3, true);
        SetNode(e, kSelf.node, kSelf.boot + 1, 4, true);  // Social boot rotated: this instance is retired
        SS_CHECK(pub(1) == SocialStatus::Unauthorized);
        SS_CHECK(Rg->CancelExpired(10).status == SocialStatus::Unauthorized);
        SetNode(e, kSelf.node, kSelf.boot, 4, true);
        SS_CHECK(pub(1) == SocialStatus::Ok);
        SS_CHECK(Rg->CancelExpired(10).status == SocialStatus::Ok);
        AuthenticatedPeer selfAsMap{kSelf.node, kSelf.boot, ControlRole::Map};
        SS_CHECK(Rg->Publish(selfAsMap, kReq, Msg(r1a.id, r1a.epoch, 2, ChatScope::Whisper, r1b.id, "x")).status ==
                 SocialStatus::Unauthorized);
    }

    // ---- concurrent publish of one client ID on two connections: one logical message
    {
        auto S2 = e.open(Config(), false);
        SS_CHECK(S2 != nullptr);
        if (!S2) return;
        Actor k1 = MakeActor(e, A, "SoRaceA"), k2 = MakeActor(e, A, "SoRaceB");
        for (uint64_t round = 1; round <= 5; ++round) {
            const SocialPublish m = Msg(k1.id, k1.epoch, round, ChatScope::Whisper, k2.id, "race");
            SocialReceipt ra, rb;
            std::atomic<int> ready{0};
            auto go = [&](ISocialStore* st, SocialReceipt* out) {
                return std::thread([&ready, st, out, &m] {
                    ready.fetch_add(1);
                    while (ready.load() < 2) std::this_thread::yield();
                    *out = st->Publish(kMap, kReq, m);
                });
            };
            std::thread ta = go(S.get(), &ra), tb = go(S2.get(), &rb);
            ta.join();
            tb.join();
            SS_CHECK(ra.status == SocialStatus::Ok || ra.status == SocialStatus::RetryLater);
            SS_CHECK(rb.status == SocialStatus::Ok || rb.status == SocialStatus::RetryLater);
            SocialReceipt fa = s.Publish(kMap, kReq, m), fb = S2->Publish(kMap, kReq, m);
            SS_CHECK(fa.status == SocialStatus::Ok && fb.status == SocialStatus::Ok && fa.server && fb.server && *fa.server == *fb.server);
            if (ra.status == SocialStatus::Ok && fa.server) SS_CHECK(ra.server && *ra.server == *fa.server);
            if (rb.status == SocialStatus::Ok && fa.server) SS_CHECK(rb.server && *rb.server == *fa.server);
        }
        SS_CHECK(Pending(e, k2.id) == 5);
        SS_CHECK(e.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=" + std::to_string(k1.id)) == 5);
    }
}

// ---- v6 -> v7 upgrade of an EXISTING database (guilds / members / characters / leases already present).
struct UpgradeEnv {
    std::function<bool(const std::string&)> exec;       // raw SQL on the v6 database (connection opened before upgrade)
    std::function<int64_t(const std::string&)> scalar;
    std::function<std::unique_ptr<persist::IGameStore>()> openGame;  // current code (migrates to v7)
    std::function<std::unique_ptr<ISocialStore>()> openSocial;
    std::string schemaVersionSql;                        // reads the stored schema version
    std::function<std::string(const std::string&)> blob;  // bytes -> SQL literal (v9 upgrade test)
};

inline std::string Hex(const std::string& b)
{
    static const char* d = "0123456789abcdef";
    std::string h;
    for (unsigned char c : b) { h.push_back(d[c >> 4]); h.push_back(d[c & 15]); }
    return h;
}

inline void RunUpgradeFromV6(UpgradeEnv& u)
{
    SS_CHECK(u.scalar(u.schemaVersionSql) == 6);
    const std::string far = "4102444800000";  // year 2100 (DB-clock ms): leases stay valid
    SS_CHECK(u.exec("INSERT INTO accounts(id, username, password_hash) VALUES(1001, 'up_acct', 'x')"));
    SS_CHECK(u.exec("INSERT INTO characters(id, account_id, name, class_id, level) VALUES"
                    " (1001, 1001, 'UpLead', 0, 5), (1002, 1001, 'UpMem', 1, 6), (1003, 1001, 'UpThird', 2, 7),"
                    " (1004, 1001, 'UpLone', 3, 8)"));
    SS_CHECK(u.exec("INSERT INTO guilds(id, name, leader_id) VALUES(2001, 'UpGuild', 1001)"));
    // Inserted out of character order on purpose (generation must not depend on it being sorted).
    SS_CHECK(u.exec("INSERT INTO guild_members(guild_id, character_id, rank) VALUES (2001, 1003, 0), (2001, 1001, 2), (2001, 1002, 1)"));
    SS_CHECK(u.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES"
                    " (1001, 11, 1, 3, " + far + "), (1002, 11, 1, 4, " + far + "), (1003, 11, 1, 5, " + far + ")"));

    auto game = u.openGame();
    SS_CHECK(game != nullptr);
    if (!game) return;
    SS_CHECK(game->SchemaVersion() == 15 && u.scalar(u.schemaVersionSql) == 15);
    // Existing members: every row got a valid, distinct generation.
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM guild_members WHERE guild_id=2001") == 3);
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM guild_members WHERE generation > 0") == 3);
    SS_CHECK(u.scalar("SELECT COUNT(DISTINCT generation) FROM guild_members") == 3);
    // Existing data intact.
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM characters WHERE account_id=1001") == 4);
    SS_CHECK(u.scalar("SELECT level FROM characters WHERE id=1003") == 7);
    SS_CHECK(u.scalar("SELECT leader_id FROM guilds WHERE id=2001") == 1001);
    SS_CHECK(u.scalar("SELECT rank FROM guild_members WHERE character_id=1002") == 1);
    SS_CHECK(u.scalar("SELECT epoch FROM character_leases WHERE character_id=1003") == 5);
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM character_leases") == 3);
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM social_messages") == 0);

    // Second open: a no-op (same version, same generations).
    const int64_t sumGen = u.scalar("SELECT SUM(generation) FROM guild_members");
    const int64_t maxGen = u.scalar("SELECT MAX(generation) FROM guild_members");
    {
        auto again = u.openGame();
        SS_CHECK(again != nullptr && again->SchemaVersion() == 15);
        SS_CHECK(u.scalar("SELECT SUM(generation) FROM guild_members") == sumGen);
        SS_CHECK(u.scalar("SELECT COUNT(*) FROM guild_members") == 3);
    }

    // The upgraded guild works with the social store: all three pre-existing members are recipients.
    auto s = u.openSocial();
    SS_CHECK(s != nullptr);
    if (!s) return;
    SocialPublish m = Msg(1001, 3, 1, ChatScope::Guild, 2001, "after upgrade");
    SocialReceipt r = s->Publish(kMap, kReq, m);
    SS_CHECK(r.status == SocialStatus::Ok && r.recipientCount && *r.recipientCount == 3);
    PollResult p = s->PollPending(kMap, W, 1003, 5, 10, 1024);
    SS_CHECK(p.status == SocialStatus::Ok && p.deliveries.size() == 1);
    if (p.deliveries.size() == 1) SS_CHECK(s->InboxAccept(kMap, p.deliveries[0]).outcome == InboxOutcome::Accepted);

    // Leave + rejoin of a pre-existing member: strictly larger generation than any migrated one.
    const int64_t oldGen = u.scalar("SELECT generation FROM guild_members WHERE character_id=1002");
    SS_CHECK(s->Publish(kMap, kReq, Msg(1001, 3, 2, ChatScope::Guild, 2001, "before rejoin")).status == SocialStatus::Ok);
    PollResult stale = s->PollPending(kMap, W, 1002, 4, 10, 1024);
    SS_CHECK(game->RemoveGuildMember(2001, 1002).ok());
    SS_CHECK(game->AddGuildMember(2001, 1002).ok());
    const int64_t newGen = u.scalar("SELECT generation FROM guild_members WHERE character_id=1002");
    SS_CHECK(oldGen > 0 && newGen > maxGen && newGen > oldGen);
    // A brand-new member also gets a fresh generation.
    SS_CHECK(game->AddGuildMember(2001, 1004).ok());
    const int64_t loneGen = u.scalar("SELECT generation FROM guild_members WHERE character_id=1004");
    SS_CHECK(loneGen > newGen);
    // Entries published to the old generation are cancelled, not delivered.
    for (const auto& d : stale.deliveries)
        SS_CHECK(s->InboxAccept(kMap, d).outcome == InboxOutcome::Cancelled);
    SS_CHECK(stale.deliveries.size() == 2);

    // Third open after use: still a no-op.
    const int64_t sumAfter = u.scalar("SELECT SUM(generation) FROM guild_members");
    {
        auto again = u.openGame();
        SS_CHECK(again != nullptr && again->SchemaVersion() == 15);
        SS_CHECK(u.scalar("SELECT SUM(generation) FROM guild_members") == sumAfter);
        SS_CHECK(u.scalar(u.schemaVersionSql) == 15);
    }
}

// ---- v9 -> v10 upgrade of an EXISTING database with social data: the dedup floor table starts empty and the
// existing tombstones keep their dedup; a purge after the upgrade raises the floor.
inline void RunUpgradeFromV9(UpgradeEnv& u)
{
    SS_CHECK(u.scalar(u.schemaVersionSql) == 9);
    const std::string far = "4102444800000";
    SS_CHECK(u.exec("INSERT INTO accounts(id, username, password_hash) VALUES(1101, 'up9_acct', 'x')"));
    SS_CHECK(u.exec("INSERT INTO characters(id, account_id, name, class_id, level) VALUES (1101, 1101, 'Up9A', 0, 1),"
                    " (1102, 1101, 'Up9B', 0, 1)"));
    SS_CHECK(u.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES"
                    " (1101, 11, 1, 3, " + far + "), (1102, 11, 1, 2, " + far + ")"));
    // Two pre-existing tombstones of sender 1101: (3,5) past its horizon, (3,6) far in the future. No outbox rows.
    const SocialPublish m5 = Msg(1101, 3, 5, ChatScope::Whisper, 1102, "old five");
    const SocialPublish m6 = Msg(1101, 3, 6, ChatScope::Whisper, 1102, "old six");
    auto ins = [&](const SocialPublish& m, const std::string& until) {
        return u.exec("INSERT INTO social_messages(world_id, sender_id, client_hi, client_lo, server_hi, scope, target_id, body,"
                      " fingerprint, recipient_count, created_db_ms, expires_db_ms, dedup_until_db_ms) VALUES(" +
                      std::to_string(W) + ",1101,3," + std::to_string(m.client.lo) + ",1,1,1102," + u.blob(m.text) + "," +
                      u.blob(PublishFingerprint(m)) + ",1,1,2," + until + ")");
    };
    SS_CHECK(ins(m5, "3"));
    SS_CHECK(ins(m6, far));
    auto game = u.openGame();
    SS_CHECK(game != nullptr);
    if (!game) return;
    SS_CHECK(game->SchemaVersion() == 15 && u.scalar(u.schemaVersionSql) == 15);
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM social_sender_dedup_floor") == 0);
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=1101") == 2);
    auto s = u.openSocial();
    SS_CHECK(s != nullptr);
    if (!s) return;
    SS_CHECK(s->Publish(kMap, kReq, m5).status == SocialStatus::ResyncRequired);
    SocialReceipt r6 = s->Publish(kMap, kReq, m6);
    SS_CHECK(r6.status == SocialStatus::Ok && r6.recipientCount && *r6.recipientCount == 1);
    CancelResult cr = s->CancelExpired(10);
    SS_CHECK(cr.status == SocialStatus::Ok && cr.purged == 1);
    SS_CHECK(u.scalar("SELECT floor_hi FROM social_sender_dedup_floor WHERE sender_id=1101") == 3);
    SS_CHECK(u.scalar("SELECT floor_lo FROM social_sender_dedup_floor WHERE sender_id=1101") == 5);
    SS_CHECK(s->Publish(kMap, kReq, m5).status == SocialStatus::ResyncRequired);
    SS_CHECK(u.scalar("SELECT COUNT(*) FROM social_messages WHERE sender_id=1101") == 1);
    SS_CHECK(s->Publish(kMap, kReq, Msg(1101, 3, 7, ChatScope::Whisper, 1102, "new seven")).status == SocialStatus::Ok);
    {
        auto again = u.openGame();
        SS_CHECK(again != nullptr && again->SchemaVersion() == 15);
        SS_CHECK(u.scalar("SELECT floor_lo FROM social_sender_dedup_floor WHERE sender_id=1101") == 5);
    }
}

} // namespace sstest
