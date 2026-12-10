#pragma once
// Shared contract cases of IPartyAuthorityStore (schema v14) for every backend (owner: Claude).
// Run on SQLite by party_authority_store_tests and on PostgreSQL by pg_world_store_tests. Include after CHECK is
// defined. Most cases drive the store and a PartyAuthorityCore in lockstep ("Twin"): every Outcome (replayed flag
// included) and the full observable state (parties, members, epochs, generations, invites, presence, id counters,
// dedupe sizes) must be identical after every call, and the expected result codes are asserted explicitly too.
#include "IPartyAuthorityStore.h"
#include "PartyAuthorityCore.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace pa_cases {

using namespace mmo::core::partyauth;
using mmo::store::IPartyAuthorityStore;
using mmo::store::PaResult;
using mmo::store::PartyAuthoritySnapshot;
using mmo::store::StoreStatus;
using StorePtr = std::shared_ptr<IPartyAuthorityStore>;

struct Hooks {
    // A NEW connection + store on the same database (a reopened store / another process). Never nullptr.
    std::function<StorePtr(Config)> open;
    std::function<bool(const std::string& sql)> exec;       // raw SQL on a fixture connection
    std::function<int64_t(const std::string& sql)> scalar;  // one int64; INT64_MIN on error
    std::string dbNow;                                      // SQL expression: DB clock in ms
    // Arms/disarms a trigger that makes every INSERT into `table` fail with a statement error.
    std::function<bool(const std::string& table, bool on)> failInsert;
    // Arms/disarms a BEFORE <event> ROW trigger on `table` (event = INSERT, UPDATE or DELETE) that SILENTLY skips
    // the row: no error, 0 rows affected (SQLite: RAISE(IGNORE); PostgreSQL: the trigger function returns NULL).
    std::function<bool(const std::string& table, const std::string& event, bool on)> silentSkip;
};

constexpr int64_t kI64Max = std::numeric_limits<int64_t>::max();
constexpr uint64_t kU64Max = std::numeric_limits<uint64_t>::max();

inline bool Reset(Hooks& hk)
{
    return hk.exec("DELETE FROM party_auth_requests") && hk.exec("DELETE FROM party_auth_sessions") &&
           hk.exec("DELETE FROM party_auth_invites") && hk.exec("DELETE FROM party_auth_members") &&
           hk.exec("DELETE FROM party_auth_parties") && hk.exec("DELETE FROM party_auth_presence") &&
           hk.exec("UPDATE party_auth_counters SET next_party_id = 1, next_invite_id = 1, next_epoch = 1");
}

inline PartyAuthoritySnapshot CoreSnap(const PartyAuthorityCore& c)
{
    PartyAuthoritySnapshot s;
    s.parties = c.Parties();
    s.invites = c.Invites();
    s.presences = c.Presences();
    s.nextPartyId = c.NextPartyId();
    s.nextInviteId = c.NextInviteId();
    s.nextEpoch = c.NextEpoch();
    return s;
}

inline const char* Name(Result r)
{
    static const char* n[] = { "Ok", "InvalidId", "SelfTarget", "NotLeader", "NotMember", "TargetInParty", "PartyFull",
                               "InvitePending", "NoInvite", "Expired", "InviteStale", "CapReached", "IdsExhausted",
                               "InviteMismatch", "AlreadyInParty", "StaleGeneration", "RequestConflict",
                               "RequestExpired", "StaleSession", "InvalidTime", "NoSuchParty", "SenderNotMember",
                               "RecipientNotMember", "SenderEpochMismatch", "RecipientEpochMismatch", "NoPresence",
                               "SessionMismatch" };
    return std::size_t(r) < sizeof(n) / sizeof(n[0]) ? n[std::size_t(r)] : "?";
}

// Store + reference core in lockstep. now = the fixture clock of both.
struct Twin {
    Hooks& hk;
    Config cfg;
    StorePtr s;
    PartyAuthorityCore core;
    int64_t now = 1000000;
    std::map<CharId, uint64_t> sess, req;
    std::set<CharId> actors;
    int mismatches = 0;

    Twin(Hooks& h, Config c = {}) : hk(h), cfg(c), core(c)
    {
        CHECK(Reset(hk));
        Reopen();
    }
    void Reopen()
    {
        s.reset();
        s = hk.open(cfg);
        s->SetClockForTests([this] { return now; });
    }
    void Bad(const char* what)
    {
        ++mismatches;
        if (mismatches <= 10) std::printf("  twin mismatch: %s\n", what);
    }
    Outcome Cmp(const PaResult<Outcome>& r, const Outcome& c, const char* what)
    {
        CHECK(r.ok());
        if (!r.ok()) { Bad(what); return c; }
        const bool same = r.value == c && r.value.replayed == c.replayed;
        if (!same) {
            char buf[200];
            std::snprintf(buf, sizeof(buf), "%s store=%s core=%s", what, Name(r.value.result), Name(c.result));
            Bad(buf);
        }
        CHECK(same);
        return r.value;
    }
    // Same state as the core (also the dedupe sizes of every actor seen).
    bool Same()
    {
        auto snap = s->Snapshot();
        if (!snap.ok() || !(snap.value == CoreSnap(core))) return false;
        for (CharId a : actors) {
            auto d = s->Dedupe(a);
            if (!d.ok() || d.value.entries != core.DedupeSize(a) || d.value.sessions != core.DedupeSessions(a)) return false;
        }
        return true;
    }

    // ---- raw ops (explicit identity) ----
    Outcome Create(RequestIdentity rq, uint64_t g) { actors.insert(rq.actor); return Cmp(s->Create(rq, g), core.Create(rq, g), "Create"); }
    Outcome Invite(RequestIdentity rq, uint64_t g, CharId t) { actors.insert(rq.actor); return Cmp(s->Invite(rq, g, t), core.Invite(rq, g, t, now), "Invite"); }
    Outcome Accept(RequestIdentity rq, uint64_t g, uint64_t id) { actors.insert(rq.actor); return Cmp(s->Accept(rq, g, id), core.Accept(rq, g, id, now), "Accept"); }
    Outcome Decline(RequestIdentity rq, uint64_t g, uint64_t id) { actors.insert(rq.actor); return Cmp(s->Decline(rq, g, id), core.Decline(rq, g, id, now), "Decline"); }
    Outcome Leave(RequestIdentity rq, uint64_t g) { actors.insert(rq.actor); return Cmp(s->Leave(rq, g), core.Leave(rq, g), "Leave"); }
    Outcome Kick(RequestIdentity rq, uint64_t g, CharId t) { actors.insert(rq.actor); return Cmp(s->Kick(rq, g, t), core.Kick(rq, g, t), "Kick"); }
    Outcome Delegate(RequestIdentity rq, uint64_t g, CharId t) { actors.insert(rq.actor); return Cmp(s->Delegate(rq, g, t), core.Delegate(rq, g, t), "Delegate"); }
    Result Finalize(CharId c, uint32_t node, uint64_t boot, uint64_t sg)
    {
        actors.insert(c);
        auto r = s->FinalizePresence(c, node, boot, sg);
        const Result cr = core.FinalizePresence(c, node, boot, sg);
        CHECK(r.ok() && r.value == cr);
        if (!r.ok() || r.value != cr) Bad("Finalize");
        return cr;
    }
    Result Authorize(const Grant& g)
    {
        auto r = s->AuthorizeDelivery(g);
        const Result cr = core.AuthorizeDelivery(g);
        CHECK(r.ok() && r.value == cr);
        if (!r.ok() || r.value != cr) Bad("Authorize");
        return cr;
    }
    Grant CurGrant(CharId a, CharId b)
    {
        auto r = s->CurrentGrant(a, b);
        const Grant c = core.CurrentGrant(a, b);
        const bool same = r.ok() && r.value.party == c.party && r.value.partyGeneration == c.partyGeneration &&
                          r.value.sender.id == c.sender.id && r.value.sender.membershipEpoch == c.sender.membershipEpoch &&
                          r.value.sender.sessionGeneration == c.sender.sessionGeneration &&
                          r.value.recipient.id == c.recipient.id &&
                          r.value.recipient.membershipEpoch == c.recipient.membershipEpoch &&
                          r.value.recipient.sessionGeneration == c.recipient.sessionGeneration;
        CHECK(same);
        return c;
    }

    // ---- convenience driver (one session per character, next request id) ----
    void Login(CharId c, uint32_t node = 1)
    {
        const uint64_t sg = sess[c] + 1;
        CHECK(Finalize(c, node, 1, sg) == Result::Ok);
        sess[c] = sg;
        req[c] = 0;
    }
    RequestIdentity Rq(CharId c) { return { c, sess[c], ++req[c] }; }
    uint64_t G(CharId c) const { return core.Generation(core.PartyOf(c)); }
    uint64_t Inv(CharId c) const { auto* v = core.InviteFor(c); return v ? v->inviteId : 0; }
    Outcome Create(CharId a) { return Create(Rq(a), G(a)); }
    Outcome Invite(CharId a, CharId t) { return Invite(Rq(a), G(a), t); }
    Outcome Accept(CharId a) { return Accept(Rq(a), G(a), Inv(a)); }
    Outcome Decline(CharId a) { return Decline(Rq(a), G(a), Inv(a)); }
    Outcome Leave(CharId a) { return Leave(Rq(a), G(a)); }
    Outcome Kick(CharId a, CharId t) { return Kick(Rq(a), G(a), t); }
    Outcome Delegate(CharId a, CharId t) { return Delegate(Rq(a), G(a), t); }
    void Join(CharId leader, CharId t)
    {
        CHECK(Invite(leader, t).result == Result::Ok);
        CHECK(Accept(t).result == Result::Ok);
    }
};

// ---------------------------------------------------------------- lifecycle rules

inline void Lifecycle(Hooks& hk)
{
    Twin w(hk);
    for (CharId c = 1; c <= 12; ++c) w.Login(c);
    // invalid identity: not recorded, nothing touched
    CHECK(w.Create({ 0, 1, 1 }, 0).result == Result::InvalidId);
    CHECK(w.Create({ 1, 0, 1 }, 0).result == Result::InvalidId);
    CHECK(w.Create({ 1, 1, 0 }, 0).result == Result::InvalidId);
    CHECK(w.Create({ 99, 1, 1 }, 0).result == Result::StaleSession);  // no presence
    CHECK(w.Create({ 1, 2, 1 }, 0).result == Result::StaleSession);   // not the current session
    // Create
    Outcome o = w.Create(1);
    CHECK(o.result == Result::Ok && o.party == 1 && o.generation == 1 && o.epoch == 1);
    CHECK(w.Create(w.Rq(1), 0).result == Result::StaleGeneration);
    CHECK(w.Create(1).result == Result::AlreadyInParty);
    // Invite (auto-create)
    o = w.Invite(2, 3);
    CHECK(o.result == Result::Ok && o.party == 2 && o.inviteId == 1 && o.epoch == 2 && o.generation == 1);
    CHECK(w.Invite(2, 2).result == Result::SelfTarget);
    CHECK(w.Invite(2, 0).result == Result::InvalidId);
    CHECK(w.Invite(2, -5).result == Result::InvalidId);
    CHECK(w.Invite(2, 3).result == Result::InvitePending);
    CHECK(w.Invite(4, 3).result == Result::InvitePending);
    CHECK(w.Invite(2, 1).result == Result::TargetInParty);
    CHECK(w.Invite(w.Rq(2), 0, 4).result == Result::StaleGeneration);
    // Accept / Decline
    CHECK(w.Accept(4).result == Result::NoInvite);
    CHECK(w.Accept(w.Rq(3), 0, 777).result == Result::InviteMismatch && w.core.InviteFor(3));
    CHECK(w.Decline(w.Rq(3), 0, 777).result == Result::InviteMismatch && w.core.InviteFor(3));
    o = w.Accept(3);
    CHECK(o.result == Result::Ok && o.party == 2 && o.generation == 2 && o.epoch == 3);
    CHECK(w.Invite(3, 4).result == Result::NotLeader);
    CHECK(w.Invite(2, 4).result == Result::Ok);
    CHECK(w.Decline(4).result == Result::Ok && !w.core.InviteFor(4));
    CHECK(w.Decline(4).result == Result::NoInvite);
    // Kick
    CHECK(w.Kick(3, 2).result == Result::NotLeader);
    CHECK(w.Kick(2, 2).result == Result::SelfTarget);
    CHECK(w.Kick(2, 1).result == Result::NotMember);
    CHECK(w.Kick(2, 0).result == Result::InvalidId);
    CHECK(w.Kick(5, 2).result == Result::NotMember);  // kicker partyless
    // Delegate drops the old leader's invites
    CHECK(w.Invite(2, 4).result == Result::Ok);
    const uint64_t stale = w.Inv(4);
    CHECK(w.Delegate(3, 2).result == Result::NotLeader);
    CHECK(w.Delegate(2, 2).result == Result::SelfTarget);
    CHECK(w.Delegate(2, 1).result == Result::NotMember);
    CHECK(w.Delegate(2, 0).result == Result::InvalidId);
    o = w.Delegate(2, 3);
    CHECK(o.result == Result::Ok && o.generation == 3 && o.droppedInvites.size() == 1 && o.droppedInvites[0] == stale);
    CHECK(w.core.Leader(2) == 3 && !w.core.InviteFor(4));
    CHECK(w.Accept(w.Rq(4), 0, stale).result == Result::NoInvite);
    // InviteStale: the inviter lost the lead after inviting (invariant sweep keeps this unreachable via Delegate, so
    // build it through Leave of the leader with a member that becomes leader... the sweep drops it too). Verify the sweep.
    CHECK(w.Invite(3, 4).result == Result::Ok);
    CHECK(w.Leave(3).result == Result::Ok && w.core.Leader(2) == 2 && !w.core.InviteFor(4));
    // Leave: handover and deletion
    w.Join(2, 5);
    o = w.Leave(2);
    CHECK(o.result == Result::Ok && w.core.Leader(2) == 5);
    o = w.Leave(5);
    CHECK(o.result == Result::Ok && o.party == 2 && o.generation == 0 && !w.core.FindParty(2));
    CHECK(w.Leave(5).result == Result::NotMember);
    // Kick success, rejoin gets a new epoch
    w.Join(1, 6);
    const uint64_t e1 = w.core.EpochOf(6);
    o = w.Kick(1, 6);
    CHECK(o.result == Result::Ok && w.core.PartyOf(6) == 0);
    w.Join(1, 6);
    CHECK(w.core.EpochOf(6) != e1 && w.core.EpochOf(6) > e1);
    // Accept refusals that remove the dead invite: TargetInParty, Expired (TTL boundary below), PartyFull (cap case)
    CHECK(w.Invite(1, 7).result == Result::Ok);
    const uint64_t i7 = w.Inv(7);
    CHECK(w.Create(7).result == Result::Ok);  // 7 founds its own party: the sweep drops the invite to it
    CHECK(!w.core.InviteFor(7));
    CHECK(w.Accept(w.Rq(7), w.G(7), i7).result == Result::NoInvite);
    CHECK(w.Same());
    // replays of refusals are recorded too
    const RequestIdentity rr = w.Rq(8);
    CHECK(w.Kick(rr, 0, 1).result == Result::NotMember);
    Outcome rp = w.Kick(rr, 0, 1);
    CHECK(rp.result == Result::NotMember && rp.replayed);
    CHECK(w.mismatches == 0 && w.Same());
    // InviteStale: unreachable through the ops (every leader change sweeps the leader's invites), so a fixture row
    // with a non-leader inviter is forced in; Accept refuses it and removes it (store only, the core cannot be forced).
    CHECK(w.core.PartyOf(6) == 1 && w.core.Leader(1) != 6);
    CHECK(hk.exec("INSERT INTO party_auth_invites(target_id, invite_id, inviter_id, party_id, expires_ms)"
                  " VALUES (9, 9999, 6, 1, 9000000000000)"));
    auto st = w.s->Accept({ 9, w.sess[9], 1 }, 0, 9999);
    CHECK(st.ok() && st.value.result == Result::InviteStale);
    auto gone = w.s->InviteFor(9);
    CHECK(gone.ok() && !gone.value.has_value());
    CHECK(Reset(hk));
}

// ---------------------------------------------------------------- 7-member cap, counters, caps

inline void CapAndCounters(Hooks& hk)
{
    {
        Twin w(hk);
        for (CharId c = 1; c <= 10; ++c) w.Login(c);
        CHECK(w.Create(1).result == Result::Ok);
        for (CharId c = 2; c <= 7; ++c) w.Join(1, c);
        CHECK(w.core.Members(1).size() == kMaxPartySize);
        CHECK(w.Invite(1, 8).result == Result::PartyFull);
        // a pending invite becomes PartyFull at accept time (and is removed)
        CHECK(w.Kick(1, 7).result == Result::Ok);
        CHECK(w.Invite(1, 8).result == Result::Ok);
        CHECK(w.Invite(1, 9).result == Result::Ok);
        CHECK(w.Accept(8).result == Result::Ok);
        CHECK(w.Accept(9).result == Result::PartyFull && !w.core.InviteFor(9));
        CHECK(w.core.Members(1).size() == 7);
        auto snap = w.s->Snapshot();
        CHECK(snap.ok() && snap.value.parties.at(1).members.size() == 7);
        CHECK(w.Same() && w.mismatches == 0);
    }
    {   // party / invite caps (CapReached)
        Config c;
        c.maxParties = 2;
        c.maxInvites = 2;
        c.inviteTtlMs = 100;
        Twin w(hk, c);
        for (CharId x = 1; x <= 10; ++x) w.Login(x);
        CHECK(w.Create(1).result == Result::Ok);
        CHECK(w.Invite(2, 5).result == Result::Ok);  // party 2 auto-created
        CHECK(w.Create(3).result == Result::CapReached);
        CHECK(w.Invite(3, 6).result == Result::CapReached);
        CHECK(w.Invite(1, 6).result == Result::Ok);
        CHECK(w.Invite(1, 7).result == Result::CapReached);  // 2 live invites
        w.now += 100;                                        // both expired (now >= expiresAt)
        Outcome o = w.Invite(1, 7);                          // total >= cap: the expired ones are swept
        CHECK(o.result == Result::Ok && o.droppedInvites.size() == 2);
        CHECK(w.Same() && w.mismatches == 0);
    }
    {   // id exhaustion: refused explicitly, nothing consumed
        Twin w(hk);
        for (CharId x = 1; x <= 6; ++x) w.Login(x);
        CHECK(w.s->SetCountersForTest(0, 1, 1));
        w.core.SetNextPartyIdForTest(0);
        CHECK(w.Create(1).result == Result::IdsExhausted);
        CHECK(w.Invite(1, 2).result == Result::IdsExhausted);
        CHECK(w.s->SetCountersForTest(kI64Max, 1, 1));
        w.core.SetNextPartyIdForTest(kI64Max);
        Outcome o = w.Create(1);
        CHECK(o.result == Result::Ok && o.party == kI64Max);
        CHECK(w.core.NextPartyId() == 0 && w.Same());
        CHECK(w.Create(2).result == Result::IdsExhausted);
        // inviteId
        CHECK(w.s->SetCountersForTest(0, kU64Max, 5));
        w.core.SetNextInviteIdForTest(kU64Max);
        w.core.SetNextEpochForTest(5);
        o = w.Invite(1, 2);
        CHECK(o.result == Result::Ok && o.inviteId == kU64Max);
        CHECK(w.Invite(1, 3).result == Result::IdsExhausted);
        // epoch
        CHECK(w.s->SetCountersForTest(0, 0, kU64Max));
        w.core.SetNextEpochForTest(kU64Max);
        o = w.Accept(2);
        CHECK(o.result == Result::Ok && o.epoch == kU64Max);
        CHECK(w.core.NextEpoch() == 0);
        CHECK(w.s->SetCountersForTest(0, 7, 0));
        w.core.SetNextInviteIdForTest(7);
        CHECK(w.Invite(1, 3).result == Result::Ok);
        CHECK(w.Accept(3).result == Result::IdsExhausted && w.core.InviteFor(3));  // invite kept
        // generation exhausted
        CHECK(w.s->SetGenerationForTest(kI64Max, kU64Max));
        w.core.SetGenerationForTest(kI64Max, kU64Max);
        CHECK(w.Leave(2).result == Result::IdsExhausted);
        CHECK(w.Kick(1, 2).result == Result::IdsExhausted);
        CHECK(w.Delegate(1, 2).result == Result::IdsExhausted);
        CHECK(w.Same() && w.mismatches == 0);
    }
}

// ---------------------------------------------------------------- time: TTL clamp and boundaries, DB clock

inline void Time(Hooks& hk)
{
    for (int64_t ttl : { int64_t(-5), int64_t(0), int64_t(1), int64_t(30000), kMaxInviteTtlMs, kMaxInviteTtlMs + 1,
                         kI64Max }) {
        Config c;
        c.inviteTtlMs = ttl;
        Twin w(hk, c);
        const int64_t eff = ttl < kMinInviteTtlMs ? kMinInviteTtlMs : (ttl > kMaxInviteTtlMs ? kMaxInviteTtlMs : ttl);
        CHECK(w.s->GetConfig().inviteTtlMs == eff);
        for (CharId x = 1; x <= 5; ++x) w.Login(x);
        w.now = 5000;
        CHECK(w.Invite(1, 2).result == Result::Ok);
        CHECK(w.core.InviteFor(2)->expiresAtMs == 5000 + eff);
        w.now = 5000 + eff - 1;  // last valid ms
        CHECK(w.Invite(1, 2).result == Result::InvitePending);
        CHECK(w.Accept(2).result == Result::Ok);
        CHECK(w.Invite(1, 3).result == Result::Ok);
        w.now += eff;  // exactly expiresAt
        CHECK(w.Invite(1, 3).result == Result::Ok);  // the expired invite is replaced
        w.now += eff;
        Outcome o = w.Accept(3);
        CHECK(o.result == Result::Expired && !w.core.InviteFor(3));
        CHECK(w.Invite(1, 4).result == Result::Ok);
        w.now += eff;
        CHECK(w.Decline(4).result == Result::Expired && !w.core.InviteFor(4));
        // clock bounds of Invite
        w.now = -1;
        CHECK(w.Invite(1, 4).result == Result::InvalidTime);
        w.now = kI64Max - eff + 1;
        CHECK(w.Invite(1, 4).result == Result::InvalidTime);
        CHECK(w.core.NextInviteId() == 5);  // nothing allocated by the refusals
        w.now = kI64Max - eff;
        CHECK(w.Invite(1, 4).result == Result::Ok && w.core.InviteFor(4)->expiresAtMs == kI64Max);
        // InvalidTime is decided before the auto-create
        w.now = -7;
        CHECK(w.Invite(5, 3).result == Result::InvalidTime && w.core.PartyOf(5) == 0);
        CHECK(w.Same() && w.mismatches == 0);
    }
    {   // DB clock (no fixture clock): expiresAt = the DB time read inside the transaction + ttl
        CHECK(Reset(hk));
        StorePtr s = hk.open(Config{});
        CHECK(s->FinalizePresence(1, 1, 1, 1).ok() && s->FinalizePresence(2, 1, 1, 1).ok());
        const int64_t before = hk.scalar("SELECT " + hk.dbNow);
        auto o = s->Invite({ 1, 1, 1 }, 0, 2);
        const int64_t after = hk.scalar("SELECT " + hk.dbNow);
        auto v = s->InviteFor(2);
        CHECK(o.ok() && o.value.result == Result::Ok && v.ok() && v.value.has_value());
        if (v.ok() && v.value) {
            CHECK(v.value->expiresAtMs >= before + 30000 && v.value->expiresAtMs <= after + 30000);
        }
        CHECK(before > 1600000000000LL);
        auto a = s->Accept({ 2, 1, 1 }, 0, o.value.inviteId);
        CHECK(a.ok() && a.value.result == Result::Ok);
    }
}

// ---------------------------------------------------------------- dedupe: replay / conflict / expired, reopen

inline void Dedupe(Hooks& hk)
{
    Twin w(hk);
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    const RequestIdentity r1 = w.Rq(1);
    Outcome o = w.Create(r1, 0);
    CHECK(o.result == Result::Ok);
    const RequestIdentity r2 = w.Rq(1);
    Outcome inv = w.Invite(r2, 1, 2);
    CHECK(inv.result == Result::Ok);
    auto before = w.s->Snapshot();
    // exact replay: stored outcome, nothing changes
    Outcome rp = w.Create(r1, 0);
    CHECK(rp.replayed && rp == o);
    CHECK(w.Invite(r2, 1, 2).replayed);
    auto after = w.s->Snapshot();
    CHECK(before.ok() && after.ok() && before.value == after.value);
    // conflict: same id, other body (op, target, expectedGeneration)
    CHECK(w.Create(r1, 5).result == Result::RequestConflict);
    CHECK(w.Leave(r1, 0).result == Result::RequestConflict);
    CHECK(w.Invite(r2, 1, 3).result == Result::RequestConflict);
    CHECK(w.Invite(r2, 0, 2).result == Result::RequestConflict);
    // expired: a never-seen id at or below the high-water
    w.req[1] += 5;
    CHECK(w.Leave(w.Rq(1), 99).result == Result::StaleGeneration);  // recorded, high-water jumps
    CHECK(w.Leave({ 1, w.sess[1], w.req[1] - 2 }, 1).result == Result::RequestExpired);
    // the same, after the store (connection / process) is reopened
    w.Reopen();
    rp = w.Create(r1, 0);
    CHECK(rp.replayed && rp == o);
    CHECK(w.Invite(r2, 1, 2).replayed);
    CHECK(w.Create(r1, 5).result == Result::RequestConflict);
    CHECK(w.Leave({ 1, w.sess[1], w.req[1] - 2 }, 1).result == Result::RequestExpired);
    // eviction beyond kDedupePerActor: the lowest ids go, later replays of them are RequestExpired
    for (std::size_t i = 0; i < kDedupePerActor + 3; i++) w.Kick(4, 3);  // NotMember refusals, all recorded
    auto d = w.s->Dedupe(4);
    CHECK(d.ok() && d.value.entries == kDedupePerActor && d.value.sessions == 1);
    CHECK(w.Kick({ 4, w.sess[4], 1 }, 0, 3).result == Result::RequestExpired);
    CHECK(w.Kick({ 4, w.sess[4], 4 }, 0, 3).replayed);  // id 4 is the oldest kept
    w.Reopen();
    CHECK(w.Kick({ 4, w.sess[4], 3 }, 0, 3).result == Result::RequestExpired);
    CHECK(w.Kick({ 4, w.sess[4], w.req[4] }, 0, 3).replayed);
    CHECK(w.Same() && w.mismatches == 0);
}

// ---------------------------------------------------------------- sessions: fencing, retention, presence

inline void Sessions(Hooks& hk)
{
    Twin w(hk);
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    CHECK(w.Create(1).result == Result::Ok);
    w.Join(1, 2);
    const RequestIdentity oldLeave = w.Rq(2);
    const uint64_t oldG = w.G(2);
    CHECK(w.Leave(oldLeave, oldG).result == Result::Ok);  // 2 leaves in session 1
    // 2 reconnects (session 2), requestId restarts at 1, rejoins
    w.Login(2);
    CHECK(w.Invite(1, 2).result == Result::Ok);
    const RequestIdentity acc2 = w.Rq(2);
    const uint64_t iid = w.Inv(2);
    CHECK(w.Accept(acc2, 0, iid).result == Result::Ok && acc2.requestId == 1 && acc2.sessionGeneration == 2);
    const uint64_t epochNew = w.core.EpochOf(2);
    // old-session replay: stored answer only, the NEW membership is untouched
    Outcome rp = w.Leave(oldLeave, oldG);
    CHECK(rp.replayed && rp.result == Result::Ok && w.core.PartyOf(2) == 1 && w.core.EpochOf(2) == epochNew);
    // an old-session request that never ran never runs
    CHECK(w.Leave({ 2, 1, 50 }, w.G(2)).result == Result::StaleSession);
    CHECK(w.Leave({ 2, 3, 1 }, w.G(2)).result == Result::StaleSession);  // future session
    CHECK(w.core.PartyOf(2) == 1);
    // same requestId in the new session is a different request
    auto d = w.s->Dedupe(2);
    CHECK(d.ok() && d.value.sessions == 2);
    // session 3: session 1's table is dropped, session 2's kept
    w.Login(2);
    d = w.s->Dedupe(2);
    CHECK(d.ok() && d.value.sessions == 1);  // session 3 has no table yet; 2 kept; 1 dropped
    CHECK(w.Leave(oldLeave, oldG).result == Result::StaleSession);  // no longer cached, not current
    CHECK(w.Accept(acc2, 0, iid).replayed);                   // session 2's Accept is still answered
    w.Reopen();
    CHECK(w.Accept(acc2, 0, iid).replayed);
    CHECK(w.Leave(oldLeave, oldG).result == Result::StaleSession);
    // presence monotonicity and transfer keeps the membership
    CHECK(w.Finalize(2, 9, 9, 3) == Result::StaleSession);
    CHECK(w.Finalize(2, 9, 9, 2) == Result::StaleSession);
    CHECK(w.Finalize(2, 9, 9, 0) == Result::StaleSession);
    CHECK(w.Finalize(0, 9, 9, 7) == Result::InvalidId);
    CHECK(w.Finalize(5, 9, 9, 0) == Result::StaleSession);
    const uint64_t g = w.G(2);
    CHECK(w.Finalize(2, 77, 0xFFFFFFFFFFFFull, 10) == Result::Ok);  // portal transfer: new node/boot/session
    w.sess[2] = 10; w.req[2] = 0;
    CHECK(w.core.PartyOf(2) == 1 && w.core.EpochOf(2) == epochNew && w.G(2) == g);
    auto pr = w.s->PresenceOf(2);
    CHECK(pr.ok() && pr.value && pr.value->node == 77 && pr.value->boot == 0xFFFFFFFFFFFFull && pr.value->sessionGeneration == 10);
    CHECK(w.Finalize(2, 1, 1, kU64Max) == Result::Ok);
    w.sess[2] = kU64Max; w.req[2] = 0;
    CHECK(w.Finalize(2, 1, 1, kU64Max) == Result::StaleSession);
    CHECK(w.Kick(1, 2).result == Result::Ok);  // u64 session values round-trip
    CHECK(w.Create(2).result == Result::Ok);
    CHECK(w.Same() && w.mismatches == 0);
}

// ---------------------------------------------------------------- AuthorizeDelivery

inline void Delivery(Hooks& hk)
{
    Twin w(hk);
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    CHECK(w.Create(1).result == Result::Ok);
    w.Join(1, 2);
    Grant g = w.CurGrant(1, 2);
    CHECK(w.Authorize(g) == Result::Ok);
    Grant x = g; x.party = 0;                 CHECK(w.Authorize(x) == Result::InvalidId);
    x = g; x.sender.id = 0;                   CHECK(w.Authorize(x) == Result::InvalidId);
    x = g; x.recipient.id = -1;               CHECK(w.Authorize(x) == Result::InvalidId);
    x = g; x.party = 999;                     CHECK(w.Authorize(x) == Result::NoSuchParty);
    x = g; x.sender.id = 3;                   CHECK(w.Authorize(x) == Result::SenderNotMember);
    x = g; x.recipient.id = 3;                CHECK(w.Authorize(x) == Result::RecipientNotMember);
    x = g; x.sender.membershipEpoch++;        CHECK(w.Authorize(x) == Result::SenderEpochMismatch);
    x = g; x.recipient.membershipEpoch++;     CHECK(w.Authorize(x) == Result::RecipientEpochMismatch);
    x = g; x.partyGeneration++;               CHECK(w.Authorize(x) == Result::StaleGeneration);
    x = g; x.sender.sessionGeneration++;      CHECK(w.Authorize(x) == Result::SessionMismatch);
    x = g; x.recipient.sessionGeneration++;   CHECK(w.Authorize(x) == Result::SessionMismatch);
    // NoPresence: a member without presence (presence rows are removed only by fixtures)
    CHECK(hk.exec("DELETE FROM party_auth_presence WHERE character_id = 2"));
    CHECK(w.s->AuthorizeDelivery(g).ok() && w.s->AuthorizeDelivery(g).value == Result::NoPresence);
    // schema v15 row shape (state, lease_epoch, presence_seq): the v14 fixture form of FinalizePresence
    CHECK(hk.exec("INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen, presence_seq)"
                  " VALUES (2, 1, 1, 1, 1, 1, 1)"));
    CHECK(w.Authorize(g) == Result::Ok);
    // a transfer of the recipient invalidates the old grant, the new session's grant works
    w.Login(2, 5);
    CHECK(w.Authorize(g) == Result::SessionMismatch);
    g = w.CurGrant(1, 2);
    CHECK(w.Authorize(g) == Result::Ok);
    // any generation bump fails older grants closed
    w.Join(1, 3);
    CHECK(w.Authorize(g) == Result::StaleGeneration);
    g = w.CurGrant(1, 2);
    // kick blocks delivery both ways, immediately
    CHECK(w.Kick(1, 2).result == Result::Ok);
    CHECK(w.Authorize(g) == Result::RecipientNotMember);
    Grant rev = g; std::swap(rev.sender, rev.recipient);
    CHECK(w.Authorize(rev) == Result::SenderNotMember);
    // rejoin: new epoch, the pre-kick grant stays dead
    w.Join(1, 2);
    CHECK(w.Authorize(g) == Result::RecipientEpochMismatch);
    Grant g2 = w.CurGrant(1, 2);
    CHECK(g2.recipient.membershipEpoch != g.recipient.membershipEpoch && w.Authorize(g2) == Result::Ok);
    // last member leaves: NoSuchParty
    CHECK(w.Leave(2).result == Result::Ok && w.Leave(3).result == Result::Ok && w.Leave(1).result == Result::Ok);
    CHECK(w.Authorize(g2) == Result::NoSuchParty);
    CHECK(w.Same() && w.mismatches == 0);
}

// ---------------------------------------------------------------- fault injection (Io, rollback, nothing consumed)

inline void Faults(Hooks& hk)
{
    Twin w(hk);
    for (CharId c = 1; c <= 5; ++c) w.Login(c);
    auto snap0 = w.s->Snapshot();
    auto io = [](const PaResult<Outcome>& r) { return r.status == StoreStatus::Io; };
    // members insert fails: Create -> Io, no party id / epoch consumed, no dedupe row
    CHECK(hk.failInsert("party_auth_members", true));
    const RequestIdentity rc = w.Rq(1);
    CHECK(io(w.s->Create(rc, 0)));
    CHECK(io(w.s->Invite(w.Rq(2), 0, 3)));  // auto-create path
    CHECK(hk.failInsert("party_auth_members", false));
    auto snap1 = w.s->Snapshot();
    CHECK(snap0.ok() && snap1.ok() && snap0.value == snap1.value);
    auto d = w.s->Dedupe(1);
    CHECK(d.ok() && d.value.entries == 0);
    // retry of the same request executes now (it was never recorded) and gets the first id
    Outcome o = w.Create(rc, 0);
    CHECK(o.result == Result::Ok && o.party == 1 && o.epoch == 1 && !o.replayed);
    // invites insert fails: Invite -> Io, no invite id consumed
    auto snap2 = w.s->Snapshot();
    CHECK(hk.failInsert("party_auth_invites", true));
    CHECK(io(w.s->Invite({ 1, w.sess[1], 90 }, 1, 2)));
    CHECK(hk.failInsert("party_auth_invites", false));
    auto snap3 = w.s->Snapshot();
    CHECK(snap2.ok() && snap3.ok() && snap2.value == snap3.value);
    CHECK(w.Invite(1, 2).inviteId == 1);
    // dedupe insert fails (the LAST write of the transaction): the whole Accept rolls back
    auto snap4 = w.s->Snapshot();
    CHECK(hk.failInsert("party_auth_requests", true));
    CHECK(io(w.s->Accept({ 2, w.sess[2], 77 }, 0, 1)));
    CHECK(io(w.s->Leave({ 1, w.sess[1], 91 }, 1)));
    CHECK(hk.failInsert("party_auth_requests", false));
    auto snap5 = w.s->Snapshot();
    CHECK(snap4.ok() && snap5.ok() && snap4.value == snap5.value);
    CHECK(w.core.InviteFor(2) && snap5.ok() && snap5.value.invites.count(2) == 1);
    o = w.Accept(w.Rq(2), 0, 1);
    CHECK(o.result == Result::Ok && o.epoch == 2);
    // presence insert fails: FinalizePresence -> Io, nothing changed
    CHECK(hk.failInsert("party_auth_presence", true));
    auto fr = w.s->FinalizePresence(9, 1, 1, 1);
    CHECK(fr.status == StoreStatus::Io);
    CHECK(hk.failInsert("party_auth_presence", false));
    auto p9 = w.s->PresenceOf(9);
    CHECK(p9.ok() && !p9.value.has_value());
    CHECK(w.Same() && w.mismatches == 0);
}

// ---------------------------------------------------------------- silent zero-row writes (Io, rollback, replay)

using SkipStoreOp = std::function<PaResult<Outcome>(Twin&, const RequestIdentity&, uint64_t g, uint64_t inv)>;
using SkipTwinOp = std::function<Outcome(Twin&, const RequestIdentity&, uint64_t g, uint64_t inv)>;

// One mandatory write silently skipped: the request must fail with Io, leave the snapshot, the id counters and the
// dedupe state untouched, then (fault removed) the SAME request executes and replays durably with the same outcome.
inline void SkipOne(Hooks& hk, const std::string& table, const std::string& ev, const std::function<void(Twin&)>& setup,
                    CharId actor, const SkipStoreOp& sop, const SkipTwinOp& top, Result expect)
{
    Twin w(hk);
    for (CharId c = 1; c <= 4; ++c) w.Login(c);
    setup(w);
    CHECK(w.Same());
    const auto before = w.s->Snapshot();
    const auto d0 = w.s->Dedupe(actor);
    const RequestIdentity rq = w.Rq(actor);
    const uint64_t g = w.G(actor), inv = w.Inv(2);  // fixed request body: retry and replays send the same one
    CHECK(hk.silentSkip(table, ev, true));
    const auto r = sop(w, rq, g, inv);
    CHECK(hk.silentSkip(table, ev, false));
    const bool io = r.status == StoreStatus::Io;
    if (!io) std::printf("  silent skip %s %s: not Io\n", table.c_str(), ev.c_str());
    CHECK(io);
    const auto after = w.s->Snapshot();
    CHECK(before.ok() && after.ok() && before.value == after.value);  // incl. nextPartyId/nextInviteId/nextEpoch
    const auto d1 = w.s->Dedupe(actor);
    CHECK(d0.ok() && d1.ok() && d0.value.entries == d1.value.entries && d0.value.sessions == d1.value.sessions);
    CHECK(w.Same());
    const Outcome o1 = top(w, rq, g, inv);  // retry: executes now (twin-checked against the core)
    CHECK(o1.result == expect && !o1.replayed);
    const Outcome o2 = top(w, rq, g, inv);  // replay
    CHECK(o2.replayed && o2 == o1);
    w.Reopen();                     // durable replay from a new connection
    const Outcome o3 = top(w, rq, g, inv);
    CHECK(o3.replayed && o3 == o1);
    const bool ok = w.Same() && w.mismatches == 0;
    if (!ok) std::printf("  silent skip %s %s: diverged\n", table.c_str(), ev.c_str());
    CHECK(ok);
}

// FinalizePresence with the presence upsert silently skipped: Io (never a "successful" lost presence), then the
// retry stores it and the next legal Create of that session is Ok (not StaleSession) and replays.
inline void SkipPresence(Hooks& hk, const std::string& ev)
{
    Twin w(hk);
    w.Login(1);
    const CharId who = ev == "INSERT" ? 5 : 1;
    const uint64_t sg = w.sess[who] + 1;
    const auto before = w.s->Snapshot();
    CHECK(hk.silentSkip("party_auth_presence", ev, true));
    const auto r = w.s->FinalizePresence(who, 2, 7, sg);
    CHECK(hk.silentSkip("party_auth_presence", ev, false));
    CHECK(r.status == StoreStatus::Io);
    if (r.status == StoreStatus::Ok && r.value == Result::Ok) {  // never "Ok" without the row
        auto p = w.s->PresenceOf(who);
        CHECK(p.ok() && p.value.has_value() && p.value->sessionGeneration == sg);
    }
    const auto after = w.s->Snapshot();
    CHECK(before.ok() && after.ok() && before.value == after.value);
    CHECK(w.Finalize(who, 2, 7, sg) == Result::Ok);
    w.sess[who] = sg;
    w.req[who] = 0;
    const RequestIdentity rq = w.Rq(who);
    const Outcome o1 = w.Create(rq, 0);
    CHECK(o1.result == Result::Ok && !o1.replayed);
    const Outcome o2 = w.Create(rq, 0);
    CHECK(o2.replayed && o2 == o1);
    const bool ok = w.Same() && w.mismatches == 0;
    if (!ok) std::printf("  silent skip party_auth_presence %s: diverged\n", ev.c_str());
    CHECK(ok);
}

// FinalizePresence whose retention DELETE (obsolete session's requests or session row) is silently skipped: Io with
// the snapshot and dedupe stats unchanged (never Ok with the retention bound broken), then the same call (fault
// removed) succeeds and only the kept sessions (<= 2) remain; the dropped session's request is refused.
inline void SkipRetention(Hooks& hk, const std::string& table)
{
    Twin w(hk);
    w.Login(1);                                     // session 1
    const RequestIdentity old = w.Rq(1);
    CHECK(w.Create(old, 0).result == Result::Ok);   // a receipt in session 1
    w.Login(1);                                     // session 2 (1 kept as previous)
    CHECK(w.Kick(1, 3).result == Result::NotMember);  // a receipt in session 2
    CHECK(w.Same());
    const auto before = w.s->Snapshot();
    const auto d0 = w.s->Dedupe(1);
    CHECK(d0.ok() && d0.value.sessions == 2 && d0.value.entries == 2);
    const uint64_t sg = w.sess[1] + 1;              // session 3: session 1 becomes obsolete
    CHECK(hk.silentSkip(table, "DELETE", true));
    const auto r = w.s->FinalizePresence(1, 1, 1, sg);
    CHECK(hk.silentSkip(table, "DELETE", false));
    const bool io = r.status == StoreStatus::Io;
    if (!io) std::printf("  silent skip %s DELETE (retention): not Io\n", table.c_str());
    CHECK(io);
    const auto after = w.s->Snapshot();
    CHECK(before.ok() && after.ok() && before.value == after.value);
    const auto d1 = w.s->Dedupe(1);
    const bool same = d1.ok() && d1.value.entries == d0.value.entries && d1.value.sessions == d0.value.sessions;
    if (!same && d1.ok())
        std::printf("  silent skip %s DELETE (retention): dedupe %zu/%zu -> %zu/%zu\n", table.c_str(),
                    d0.value.entries, d0.value.sessions, d1.value.entries, d1.value.sessions);
    CHECK(same);
    // fault removed: the same FinalizePresence succeeds (twin-checked), only session 2's receipt and row remain
    CHECK(w.Finalize(1, 1, 1, sg) == Result::Ok);
    w.sess[1] = sg;
    w.req[1] = 0;
    const auto d2 = w.s->Dedupe(1);
    CHECK(d2.ok() && d2.value.sessions <= 2 && d2.value.sessions == 1 && d2.value.entries == 1);
    CHECK(w.Kick(1, 3).result == Result::NotMember);  // session 3 gets its own row: 2 sessions, 2 entries
    const auto d3 = w.s->Dedupe(1);
    CHECK(d3.ok() && d3.value.sessions == 2 && d3.value.entries == 2);
    CHECK(w.Create(old, 0).result == Result::StaleSession);  // dropped session: refused, never re-executed
    const bool ok = w.Same() && w.mismatches == 0;
    if (!ok) std::printf("  silent skip %s DELETE (retention): diverged\n", table.c_str());
    CHECK(ok);
}

inline void SilentSkips(Hooks& hk)
{
    auto none = [](Twin&) {};
    auto made = [](Twin& w) { CHECK(w.Create(1).result == Result::Ok); };
    auto invited = [](Twin& w) { CHECK(w.Create(1).result == Result::Ok && w.Invite(1, 2).result == Result::Ok); };
    auto joined = [](Twin& w) { CHECK(w.Create(1).result == Result::Ok); w.Join(1, 2); };
    const SkipStoreOp sCreate = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.s->Create(rq, 0); };
    const SkipTwinOp tCreate = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.Create(rq, 0); };
    const SkipStoreOp sInvite = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.s->Invite(rq, g, 2); };
    const SkipTwinOp tInvite = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.Invite(rq, g, 2); };
    const SkipStoreOp sAccept = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.s->Accept(rq, g, inv); };
    const SkipTwinOp tAccept = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.Accept(rq, g, inv); };
    const SkipStoreOp sDecline = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.s->Decline(rq, g, inv); };
    const SkipTwinOp tDecline = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.Decline(rq, g, inv); };
    const SkipStoreOp sLeave = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.s->Leave(rq, g); };
    const SkipTwinOp tLeave = [](Twin& w, const RequestIdentity& rq, uint64_t g, uint64_t inv) { return w.Leave(rq, g); };
    // dedupe tables: receipt insert, session insert (first request of a session), session update (later request)
    SkipOne(hk, "party_auth_requests", "INSERT", none, 1, sCreate, tCreate, Result::Ok);
    SkipOne(hk, "party_auth_sessions", "INSERT", none, 1, sCreate, tCreate, Result::Ok);
    SkipOne(hk, "party_auth_sessions", "UPDATE", made, 1, sInvite, tInvite, Result::Ok);
    // party rows: insert (Create), update (Accept / Leave of a member), delete (last member leaves)
    SkipOne(hk, "party_auth_parties", "INSERT", none, 1, sCreate, tCreate, Result::Ok);
    SkipOne(hk, "party_auth_parties", "UPDATE", invited, 2, sAccept, tAccept, Result::Ok);
    SkipOne(hk, "party_auth_parties", "UPDATE", joined, 2, sLeave, tLeave, Result::Ok);
    SkipOne(hk, "party_auth_parties", "DELETE", made, 1, sLeave, tLeave, Result::Ok);
    // member rows: insert (Create, Accept rewrite), delete (Leave rewrite, party delete)
    SkipOne(hk, "party_auth_members", "INSERT", none, 1, sCreate, tCreate, Result::Ok);
    SkipOne(hk, "party_auth_members", "INSERT", invited, 2, sAccept, tAccept, Result::Ok);
    SkipOne(hk, "party_auth_members", "DELETE", joined, 2, sLeave, tLeave, Result::Ok);
    SkipOne(hk, "party_auth_members", "DELETE", made, 1, sLeave, tLeave, Result::Ok);
    // invites: insert (Invite), delete (Decline)
    SkipOne(hk, "party_auth_invites", "INSERT", made, 1, sInvite, tInvite, Result::Ok);
    SkipOne(hk, "party_auth_invites", "DELETE", invited, 2, sDecline, tDecline, Result::Ok);
    // id counters (party id + epoch on Create, invite id on Invite)
    SkipOne(hk, "party_auth_counters", "UPDATE", none, 1, sCreate, tCreate, Result::Ok);
    SkipOne(hk, "party_auth_counters", "UPDATE", made, 1, sInvite, tInvite, Result::Ok);
    // presence upsert: insert path (new character) and update path (existing character, newer session)
    SkipPresence(hk, "INSERT");
    SkipPresence(hk, "UPDATE");
    // retention deletes of FinalizePresence: obsolete session's receipts and session row
    SkipRetention(hk, "party_auth_requests");
    SkipRetention(hk, "party_auth_sessions");
}

// ---------------------------------------------------------------- two-connection races

inline bool Invariants(IPartyAuthorityStore& s)
{
    auto snap = s.Snapshot();
    if (!snap.ok()) return false;
    std::set<CharId> seen;
    std::set<uint64_t> epochs;
    for (auto& kv : snap.value.parties) {
        const Party& p = kv.second;
        if (p.members.empty() || p.members.size() > kMaxPartySize || p.generation == 0) return false;
        if (snap.value.nextPartyId != 0 && kv.first >= snap.value.nextPartyId) return false;
        for (const Member& m : p.members) {
            if (!seen.insert(m.id).second || !epochs.insert(m.epoch).second) return false;
            if (snap.value.nextEpoch != 0 && m.epoch >= snap.value.nextEpoch) return false;
        }
    }
    for (auto& kv : snap.value.invites) {
        auto it = snap.value.parties.find(kv.second.party);
        if (it == snap.value.parties.end() || it->second.members.front().id != kv.second.inviter) return false;
        if (seen.count(kv.first)) return false;
    }
    return true;
}

template <class A, class B> void Race(A&& a, B&& b)
{
    std::atomic<int> ready{ 0 };
    std::thread t1([&] { ready++; while (ready.load() < 2) {} a(); });
    std::thread t2([&] { ready++; while (ready.load() < 2) {} b(); });
    t1.join();
    t2.join();
}

inline void Races(Hooks& hk, int rounds)
{
    int okKick = 0, okSlot = 0, okJoin = 0, okSame = 0;
    for (int round = 0; round < rounds; round++) {
        CHECK(Reset(hk));
        StorePtr A = hk.open(Config{}), B = hk.open(Config{});
        for (CharId c = 1; c <= 12; c++) CHECK(A->FinalizePresence(c, 1, 1, 1).ok());
        uint64_t rid = 1;
        auto join = [&](CharId leader, CharId t) {
            const uint64_t g = A->FindParty(A->PartyOf(leader).value).value->generation;
            auto i = A->Invite({ leader, 1, rid++ }, g, t);
            auto a = A->Accept({ t, 1, rid++ }, 0, i.value.inviteId);
            return i.ok() && a.ok() && a.value.result == Result::Ok;
        };
        // 1. two simultaneous kicks with the same expected generation: exactly one wins
        CHECK(A->Create({ 1, 1, rid++ }, 0).value.result == Result::Ok);
        CHECK(join(1, 2) && join(1, 3));
        const uint64_t g = A->FindParty(1).value->generation;
        PaResult<Outcome> k1, k2;
        const uint64_t q1 = rid++, q2 = rid++;
        Race([&] { k1 = A->Kick({ 1, 1, q1 }, g, 2); }, [&] { k2 = B->Kick({ 1, 1, q2 }, g, 3); });
        CHECK(k1.ok() && k2.ok());
        const int wins = (k1.value.result == Result::Ok) + (k2.value.result == Result::Ok);
        CHECK(wins == 1);
        // Same actor and session: if the lower id ran first the higher one sees the bumped generation
        // (StaleGeneration); if the higher id ran first the lower one is below the high-water (RequestExpired).
        const bool firstWon = k1.value.result == Result::Ok;
        const Outcome& lose = firstWon ? k2.value : k1.value;
        CHECK(lose.result == (firstWon ? Result::StaleGeneration : Result::RequestExpired));
        auto p1 = A->FindParty(1);
        CHECK(p1.ok() && p1.value && p1.value->members.size() == 2 && p1.value->generation == g + 1);
        okKick += wins == 1;
        CHECK(Invariants(*A));
        // 2. two accepts racing for the last slot of a party: exactly one joins, the other is PartyFull
        for (CharId c = 4; c <= 8; c++) CHECK(join(1, c));  // 1,(2|3),4..8 = 7? keep 6: kick one
        CHECK(A->FindParty(1).value->members.size() == 7);
        CHECK(A->Kick({ 1, 1, rid++ }, A->FindParty(1).value->generation, 8).value.result == Result::Ok);
        auto i9 = A->Invite({ 1, 1, rid++ }, A->FindParty(1).value->generation, 9);
        auto i10 = A->Invite({ 1, 1, rid++ }, A->FindParty(1).value->generation, 10);
        CHECK(i9.ok() && i10.ok() && i9.value.result == Result::Ok && i10.value.result == Result::Ok);
        const uint64_t epochBefore = A->Snapshot().value.nextEpoch;
        PaResult<Outcome> a9, a10;
        const uint64_t q9 = rid++, q10 = rid++;
        Race([&] { a9 = A->Accept({ 9, 1, q9 }, 0, i9.value.inviteId); },
             [&] { a10 = B->Accept({ 10, 1, q10 }, 0, i10.value.inviteId); });
        CHECK(a9.ok() && a10.ok());
        const int w2 = (a9.value.result == Result::Ok) + (a10.value.result == Result::Ok);
        CHECK(w2 == 1);
        CHECK((a9.value.result == Result::Ok ? a10.value : a9.value).result == Result::PartyFull);
        CHECK(A->FindParty(1).value->members.size() == 7);
        CHECK(A->Snapshot().value.nextEpoch == epochBefore + 1);  // exactly one epoch consumed
        okSlot += w2 == 1;
        CHECK(Invariants(*A));
        // 3. two joins of one character into two different parties (Accept into party 1 vs Create of its own)
        CHECK(A->Kick({ 1, 1, rid++ }, A->FindParty(1).value->generation, 4).value.result == Result::Ok);
        auto i11 = A->Invite({ 1, 1, rid++ }, A->FindParty(1).value->generation, 11);
        CHECK(i11.ok() && i11.value.result == Result::Ok);
        const auto pre = A->Snapshot().value;
        PaResult<Outcome> ja, jc;
        const uint64_t qa = rid++, qc = rid++;
        Race([&] { ja = A->Accept({ 11, 1, qa }, 0, i11.value.inviteId); }, [&] { jc = B->Create({ 11, 1, qc }, 0); });
        CHECK(ja.ok() && jc.ok());
        const int w3 = (ja.value.result == Result::Ok) + (jc.value.result == Result::Ok);
        CHECK(w3 == 1);
        {
            const bool acceptWon = ja.value.result == Result::Ok;  // qa < qc, same actor/session (see the kick race)
            CHECK((acceptWon ? jc.value : ja.value).result == (acceptWon ? Result::StaleGeneration : Result::RequestExpired));
        }
        const auto post = A->Snapshot().value;
        CHECK(post.nextPartyId == pre.nextPartyId + (jc.value.result == Result::Ok ? 1 : 0));
        CHECK(post.nextEpoch == pre.nextEpoch + 1);
        CHECK(A->PartyOf(11).value == (ja.value.result == Result::Ok ? 1 : pre.nextPartyId));
        okJoin += w3 == 1;
        CHECK(Invariants(*A));
        // 4. the same request on two connections: one executes, the other replays the stored outcome
        PaResult<Outcome> s1, s2;
        Race([&] { s1 = A->Create({ 12, 1, 5 }, 0); }, [&] { s2 = B->Create({ 12, 1, 5 }, 0); });
        CHECK(s1.ok() && s2.ok() && s1.value == s2.value && s1.value.result == Result::Ok);
        CHECK(s1.value.replayed != s2.value.replayed);
        okSame += (s1.value.replayed != s2.value.replayed);
        CHECK(Invariants(*A));
    }
    std::printf("  races: %d rounds, kick %d, last-slot %d, two-party join %d, same-request %d\n", rounds, okKick,
                okSlot, okJoin, okSame);
}

// ---------------------------------------------------------------- differential run against PartyAuthorityCore

inline void Differential(Hooks& hk, int ops, uint32_t seed)
{
    Config c;
    c.inviteTtlMs = 40;
    c.maxParties = 4;
    c.maxInvites = 3;
    Twin w(hk, c);
    std::mt19937 rng(seed);
    auto R = [&](int n) { return int(rng() % uint32_t(n)); };
    const int N = 10;
    for (CharId x = 1; x <= N; ++x) w.Login(x);
    struct Sent { RequestIdentity rq; int op; uint64_t g; CharId t; uint64_t inv; };
    std::vector<Sent> sent;  // for replays (exact) and conflicts (same identity, other body)
    int compared = 0;
    int hist[32][2] = {};
    for (int i = 0; i < ops; i++) {
        w.now += R(25);
        const CharId a = 1 + R(N), t = 1 + R(N);
        const int k = R(100);
        if (k < 3) { w.Login(a); continue; }  // reconnect: new session, requestId restarts
        if (k < 5) { w.Finalize(a, 1, 1, w.sess[a] - (R(2))); continue; }  // stale / duplicate presence
        if (k < 6) { w.Reopen(); continue; }  // a new connection / process mid-run
        // expected generation: usually right, sometimes stale
        uint64_t g = w.G(a);
        if (R(10) == 0) g = R(3);
        RequestIdentity rq = w.Rq(a);
        CharId tt = R(12) == 0 ? 0 : t;
        int op = R(7);
        uint64_t inv = R(6) == 0 ? uint64_t(R(4)) : (w.core.InviteFor(rq.actor) ? w.core.InviteFor(rq.actor)->inviteId : 0);
        if (k < 14 && !sent.empty()) {  // replay or conflict of an earlier identity, possibly of an old session
            const Sent& e = sent[std::size_t(R(int(sent.size())))];
            rq = e.rq;
            if (R(10) < 7) { op = e.op; g = e.g; tt = e.t; inv = e.inv; }  // exact replay
        } else if (k < 16) {
            rq.sessionGeneration = w.sess[a] > 1 ? w.sess[a] - 1 : w.sess[a] + 1;  // old / future session
        } else if (k < 19 && w.req[a] > 2) {
            rq.requestId = w.req[a] - 2;  // below the high-water
        } else {
            sent.push_back({ rq, op, g, tt, inv });
            if (sent.size() > 200) sent.erase(sent.begin());
        }
        Outcome o;
        switch (op) {
        case 0: o = w.Create(rq, g); break;
        case 1: o = w.Invite(rq, g, tt); break;
        case 2: o = w.Accept(rq, g, inv); break;
        case 3: o = w.Decline(rq, g, inv); break;
        case 4: o = w.Leave(rq, g); break;
        case 5: o = w.Kick(rq, g, tt); break;
        default: o = w.Delegate(rq, g, tt); break;
        }
        hist[std::size_t(o.result)][o.replayed ? 1 : 0]++;
        if (R(8) == 0) w.Authorize(w.CurGrant(a, t));
        if (i % 3 == 0) {
            ++compared;
            if (!w.Same()) { w.Bad("state"); CHECK(false); }
        }
        if (w.mismatches > 10) break;
    }
    CHECK(w.Same());
    CHECK(Invariants(*w.s));
    CHECK(w.mismatches == 0);
    std::printf("  differential: %d ops (seed %u), %d state comparisons, %zu parties at end, %d mismatches\n", ops,
                seed, compared, w.core.Parties().size(), w.mismatches);
    std::printf("  differential results (fresh/replayed):");
    for (int r = 0; r < 32; r++)
        if (hist[r][0] || hist[r][1]) std::printf(" %s=%d/%d", Name(Result(r)), hist[r][0], hist[r][1]);
    std::printf("\n");
}

// Fresh v14 tables on an upgraded database.
inline void CheckUpgraded(IPartyAuthorityStore& s)
{
    auto snap = s.Snapshot();
    CHECK(snap.ok() && snap.value.parties.empty() && snap.value.invites.empty() && snap.value.nextPartyId == 1 &&
          snap.value.nextInviteId == 1 && snap.value.nextEpoch == 1);
    CHECK(s.FinalizePresence(1, 1, 1, 1).ok());
    auto o = s.Create({ 1, 1, 1 }, 0);
    CHECK(o.ok() && o.value.result == Result::Ok && o.value.party == 1 && o.value.epoch == 1);
}

inline void Run(Hooks& hk, int differentialOps, int raceRounds)
{
    std::printf("  lifecycle\n");
    Lifecycle(hk);
    std::printf("  cap and counters\n");
    CapAndCounters(hk);
    std::printf("  time\n");
    Time(hk);
    std::printf("  dedupe\n");
    Dedupe(hk);
    std::printf("  sessions\n");
    Sessions(hk);
    std::printf("  delivery\n");
    Delivery(hk);
    std::printf("  faults\n");
    Faults(hk);
    std::printf("  silent zero-row writes\n");
    SilentSkips(hk);
    Races(hk, raceRounds);
    Differential(hk, differentialOps, 20261210u);
    CHECK(Reset(hk));
}

}  // namespace pa_cases
