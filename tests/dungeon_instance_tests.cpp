// Tests for Server/World/DungeonInstance (pure, unwired). Built normally and as must-fail mutants
// (DUNGEON_MUTANT_SEQ_REUSE, DUNGEON_MUTANT_REPLAY_READMITS, DUNGEON_MUTANT_IGNORE_GRACE) registered WILL_FAIL.
#include "DungeonInstance.h"

#include <cstdint>
#include <cstdio>
#include <random>
#include <set>
#include <vector>

using namespace mmo::world::dungeon;

static int g_checks = 0, g_fail = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

struct Party : IPartyView {
    std::uint64_t id = 0, gen = 0, leader = 0;
    std::set<std::uint64_t> members;
    bool IsMember(std::uint64_t p, std::uint64_t g, std::uint64_t c) const override {
        return p == id && g == gen && members.count(c) != 0;
    }
    bool IsLeader(std::uint64_t p, std::uint64_t g, std::uint64_t c) const override {
        return p == id && g == gen && c == leader;
    }
};

constexpr Ms kDay = 24LL * 60 * 60 * 1000;
constexpr Ms kT0 = 10 * kDay + 1000;

struct Env {
    Ms now = kT0;
    Party party;
    Env() { party.id = 77; party.gen = 3; party.leader = 1; party.members = {1, 2, 3, 4, 5, 6, 7, 8}; }
    InstanceManager Make(Config c = {}, std::uint32_t next = 1) {
        return InstanceManager([this] { return now; }, party, c, next);
    }
};

static CreateRequest PartyReq(std::uint64_t acct = 100) {
    CreateRequest r; r.accountId = acct; r.leaderCharacterId = 1; r.partyId = 77; r.partyGeneration = 3;
    r.templateMap = 1066; r.assignmentGen = 9; return r;
}
static CreateRequest SoloReq(std::uint64_t c, std::uint64_t acct) {
    CreateRequest r; r.accountId = acct; r.leaderCharacterId = c; r.templateMap = 1066; r.assignmentGen = 1; return r;
}
static std::uint32_t OpenParty(Env&, InstanceManager& m) {
    auto r = m.Create(PartyReq());
    CHECK(r.status == Status::Ok);
    CHECK(m.MarkReady(r.instanceSeq, 9) == Status::Ok);
    return r.instanceSeq;
}
static Status Admit(InstanceManager& m, std::uint32_t seq, std::uint64_t c, std::uint64_t ticket) {
    Status s = m.IssueTicket(seq, c, ticket);
    if (s != Status::Ok) return s;
    return m.Enter(seq, ticket, 1, c);
}

static void TestIdsAndCreate() {
    Env e; auto m = e.Make({}, 41);
    auto a = m.Create(PartyReq());
    CHECK(a.status == Status::Ok && a.instanceSeq == 41);
    CHECK(m.Create(PartyReq()).status == Status::PartyHasInstance);  // §3.2 3d
    CHECK(m.NextSeq() == 42);  // failed create does not consume a seq
    auto b = m.Create(SoloReq(50, 200));
    CHECK(b.status == Status::Ok && b.instanceSeq == 42);
    CreateRequest nl = PartyReq(); nl.leaderCharacterId = 2;
    e.party.gen = 4;  // new generation: key differs, but 2 is not leader
    CHECK(m.Create(nl).status == Status::NotLeader);
    CreateRequest hard = SoloReq(51, 201); hard.difficulty = Difficulty::Hard;
    CHECK(m.Create(hard).status == Status::DifficultyDisabled);  // Q7 Normal only
    // Exhaustion at 2^31-1 (§2.1): last seq is handed out, the next is refused, never wraps.
    Env e2; auto m2 = e2.Make({}, Limits::kMaxSeq);
    auto last = m2.Create(SoloReq(60, 300));
    CHECK(last.status == Status::Ok && last.instanceSeq == Limits::kMaxSeq);
    CHECK(m2.Create(SoloReq(61, 301)).status == Status::InstanceExhausted);
    // Destroyed seq never comes back.
    Env e3; auto m3 = e3.Make();
    auto s1 = m3.Create(SoloReq(70, 400)); m3.MarkReady(s1.instanceSeq, 1);
    e3.now += 6 * 60'000; m3.Tick();  // idle -> Closing
    CHECK(m3.MarkClosed(s1.instanceSeq, 1) == Status::Ok);
    auto s2 = m3.Create(SoloReq(70, 400));
    CHECK(s2.status == Status::Ok && s2.instanceSeq == s1.instanceSeq + 1);
    CHECK(m3.CheckInvariants());
}

static void TestAllocDeadline() {
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        auto r = m.Create(PartyReq());
        e.now += 10'000 + d;
        CHECK(m.MarkReady(r.instanceSeq, 8) == (d < 0 ? Status::StaleAssignment : Status::StaleAssignment));
        Status s = m.MarkReady(r.instanceSeq, 9);
        CHECK(s == (d < 0 ? Status::Ok : Status::DeadlinePassed));
        m.Tick();
        const DungeonInstance* in = m.Find(r.instanceSeq);
        if (d < 0) CHECK(in && in->state == State::Open);
        else CHECK(in == nullptr);  // Failed, slot + party key released
        if (d >= 0) CHECK(m.Create(PartyReq()).status == Status::Ok);
    }
}

static void TestAdmission() {
    Env e; auto m = e.Make();
    auto r = m.Create(PartyReq());
    CHECK(m.IssueTicket(r.instanceSeq, 1, 500) == Status::WrongState);  // no ticket before Open
    m.MarkReady(r.instanceSeq, 9);
    const std::uint32_t s = r.instanceSeq;
    CHECK(m.Enter(s, 999, 1, 1) == Status::WrongDestination);  // no ticket
    CHECK(m.IssueTicket(s, 1, 500) == Status::Ok);
    CHECK(m.Enter(s, 500, 1, 2) == Status::WrongDestination);  // ticket of someone else
    CHECK(m.Enter(s, 500, 1, 1) == Status::Ok);
    CHECK(m.Enter(s, 500, 1, 1) == Status::Ok);  // replay -> same result
    CHECK(m.Find(s)->memberCount == 1);         // ... without extra occupancy
    // Replay after leaving must not re-admit.
    CHECK(m.Leave(s, 1) == Status::Ok);
    CHECK(m.ReturnCompleted(s, 1) == Status::Ok);
    CHECK(m.Enter(s, 500, 1, 1) == Status::Ok);
    CHECK(m.Find(s)->memberCount == 0);
    // Non-member refused; expired ticket refused at TTL boundary.
    CHECK(Admit(m, s, 99, 501) == Status::NotMember);
    CHECK(m.IssueTicket(s, 2, 502) == Status::Ok);
    e.now += 30'000 - 1;
    CHECK(m.Enter(s, 502, 1, 2) == Status::Ok);
    CHECK(m.IssueTicket(s, 3, 503) == Status::Ok);
    e.now += 30'000;
    CHECK(m.Enter(s, 503, 1, 3) == Status::WrongDestination);
    // Solo instance admits only its creator.
    auto so = m.Create(SoloReq(50, 200)); m.MarkReady(so.instanceSeq, 1);
    CHECK(Admit(m, so.instanceSeq, 51, 600) == Status::NotMember);
    CHECK(Admit(m, so.instanceSeq, 50, 601) == Status::Ok);
    CHECK(m.CheckInvariants());
}

static void TestCapacity() {
    Env e; auto m = e.Make();
    const std::uint32_t s = OpenParty(e, m);
    for (std::uint64_t c = 1; c <= 7; ++c) CHECK(Admit(m, s, c, 1000 + c) == Status::Ok);
    CHECK(Admit(m, s, 8, 1008) == Status::Full);  // §4.2 step 6 <= 7
    CHECK(m.Leave(s, 3) == Status::Ok && m.ReturnCompleted(s, 3) == Status::Ok);
    CHECK(Admit(m, s, 8, 1009) == Status::Ok);
    // Pool cap.
    Config c; c.poolCap = 2;
    Env e2; auto m2 = e2.Make(c);
    CHECK(m2.Create(SoloReq(1, 1)).status == Status::Ok);
    CHECK(m2.Create(SoloReq(2, 2)).status == Status::Ok);
    CHECK(m2.Create(SoloReq(3, 3)).status == Status::InstanceBusy);
    // Per-account 5 per 10 min, boundary.
    Env e3; auto m3 = e3.Make();
    std::vector<std::uint32_t> seqs;
    for (int i = 0; i < 5; ++i) {
        auto r = m3.Create(SoloReq(10 + i, 555));
        CHECK(r.status == Status::Ok);
    }
    CHECK(m3.Create(SoloReq(20, 555)).status == Status::RateLimited);
    CHECK(m3.Create(SoloReq(21, 556)).status == Status::Ok);
    e3.now += 10 * 60'000 - 1;
    CHECK(m3.Create(SoloReq(22, 555)).status == Status::RateLimited);
    e3.now += 1;
    CHECK(m3.Create(SoloReq(23, 555)).status == Status::Ok);
}

// Idle close at D-1 / D / D+1 (D = 5 min after the instance became empty).
static void TestIdleBoundaries() {
    const Ms D = 5 * 60'000;
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        CHECK(Admit(m, s, 1, 1) == Status::Ok);
        e.now += 1234;
        m.Leave(s, 1); m.ReturnCompleted(s, 1);
        const Ms emptyAt = e.now;
        e.now = emptyAt + D + d; m.Tick();
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
        if (d >= 0) CHECK(m.Find(s)->closeReason == CloseReason::Idle);
    }
    // Empty since Open (nobody ever entered).
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        e.now += D + d; m.Tick();
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
    }
    // Offline member inside grace keeps it non-empty: empty starts at offlineSince + 5 min grace.
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        CHECK(Admit(m, s, 2, 1) == Status::Ok);
        CHECK(m.Disconnect(s, 2) == Status::Ok);
        const Ms off = e.now;
        e.now = off + 5 * 60'000 - 1; m.Tick();
        CHECK(m.Find(s)->state == State::Open);
        CHECK(m.Find(s)->emptySince == -1);
        e.now = off + 5 * 60'000 + D + d; m.Tick();  // single late tick: timing must still be exact
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
    }
    // A pending ticket is a pending admission: empty starts at ticket expiry.
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        e.now += 1000;
        CHECK(m.IssueTicket(s, 3, 9) == Status::Ok);
        const Ms exp = e.now + 30'000;
        e.now = exp + D + d; m.Tick();
        CHECK(m.Find(s)->state == (d < 0 ? State::Open : State::Closing));
    }
    // Reconnect within grace cancels emptiness.
    {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        Admit(m, s, 2, 1); m.Disconnect(s, 2);
        e.now += 4 * 60'000; m.Tick();
        CHECK(m.Reconnect(s, 2) == Status::Ok);
        e.now += 60 * 60'000; m.Tick();
        CHECK(m.Find(s)->state == State::Open);
    }
}

static void TestLifetime() {
    const Ms L = 2LL * 60 * 60'000;
    for (Ms d : {-1, 0, 1}) {
        Env e; auto m = e.Make();
        const std::uint32_t s = OpenParty(e, m);
        Admit(m, s, 1, 1);
        e.now += L + d; m.Tick();
        const DungeonInstance* in = m.Find(s);
        CHECK(in->state == (d < 0 ? State::Open : State::Closing));
        if (d >= 0) {
            CHECK(in->closeReason == CloseReason::Lifetime);
            CHECK(in->members[0].returning);                        // §4.3 step 3 return
            CHECK(m.MarkClosed(s, 9) == Status::NotEmpty);          // nobody may remain
            CHECK(Admit(m, s, 2, 2) == Status::WrongState);         // fence
            CHECK(m.ReturnCompleted(s, 1) == Status::Ok);
            CHECK(m.MarkClosed(s, 8) == Status::StaleAssignment);
            CHECK(m.MarkClosed(s, 9) == Status::Ok);
            CHECK(m.Find(s) == nullptr);
        }
    }
}

static void TestResetAndPartyRules() {
    Env e; auto m = e.Make();
    const std::uint32_t s = OpenParty(e, m);
    Admit(m, s, 2, 1);
    CHECK(m.Reset(s, 2) == Status::NotLeader);
    CHECK(m.Reset(s, 1) == Status::NotEmpty);
    // §5 left party while inside -> return after 60 s (D-1 / D).
    CHECK(m.PartyMemberLeft(s, 2) == Status::Ok);
    e.party.members.erase(2);
    const Ms left = e.now;
    e.now = left + 60'000 - 1; m.Tick();
    CHECK(!m.Find(s)->members[0].returning);
    e.party.members.insert(2);  // rejoin does not cancel the scheduled return
    e.now = left + 60'000; m.Tick();
    CHECK(m.Find(s)->members[0].returning);
    CHECK(m.ReturnCompleted(s, 2) == Status::Ok);
    // Rejoined member may re-enter with a new ticket; a non-member may not.
    CHECK(Admit(m, s, 2, 2) == Status::Ok);
    m.Leave(s, 2); m.ReturnCompleted(s, 2);
    e.party.members.erase(2);
    CHECK(Admit(m, s, 2, 3) == Status::NotMember);
    // The refused attempt's ticket is still a pending admission until it expires (§4.3 "empty").
    e.now += 30'000 - 1;
    CHECK(m.Reset(s, 1) == Status::NotEmpty);
    e.now += 1;
    // Reset: leader + empty.
    CHECK(m.Reset(s, 1) == Status::Ok);
    CHECK(m.Find(s)->state == State::Closing && m.Find(s)->closeReason == CloseReason::Reset);
    CHECK(m.MarkClosed(s, 9) == Status::Ok);
    // Party key released -> leader may create again.
    CHECK(m.Create(PartyReq()).status == Status::Ok);
    // Reset refused while an offline member is inside its grace.
    Env e2; auto m2 = e2.Make();
    const std::uint32_t s2 = OpenParty(e2, m2);
    Admit(m2, s2, 4, 1); m2.Disconnect(s2, 4);
    e2.now += 5 * 60'000 - 1;
    CHECK(m2.Reset(s2, 1) == Status::NotEmpty);
    e2.now += 1;
    CHECK(m2.Reset(s2, 1) == Status::Ok);
}

static void TestLockout() {
    Config c; c.enabledDifficultyMask = 0x0F;
    Env e; auto m = e.Make(c);
    // Hard: 3 per day; charged once per (character, instance).
    auto mk = [&](std::uint64_t acct) {
        CreateRequest r = SoloReq(50, acct); r.difficulty = Difficulty::Hard;
        auto x = m.Create(r); m.MarkReady(x.instanceSeq, 1); return x.instanceSeq;
    };
    std::uint64_t tk = 1;
    auto runOnce = [&](std::uint32_t s) {
        Status st = Admit(m, s, 50, tk++);
        if (st == Status::Ok) { m.Leave(s, 50); m.ReturnCompleted(s, 50); m.Reset(s, 50); m.MarkClosed(s, 1); }
        return st;
    };
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 3);
    std::uint32_t s1 = mk(1);
    CHECK(Admit(m, s1, 50, tk++) == Status::Ok);
    m.Leave(s1, 50); m.ReturnCompleted(s1, 50);
    CHECK(Admit(m, s1, 50, tk++) == Status::Ok);  // re-entry same instance: no extra charge
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 2);
    // Boss kill binds to s1 until Destroyed.
    CHECK(m.BossKilled(s1) == Status::Ok);
    CHECK(m.BoundInstance(50, 1066, Difficulty::Hard) == s1);
    std::uint32_t s2 = mk(2);
    CHECK(Admit(m, s2, 50, tk++) == Status::LockedToOtherInstance);
    m.Leave(s1, 50); m.ReturnCompleted(s1, 50); m.Reset(s1, 50);
    CHECK(m.MarkClosed(s1, 1) == Status::Ok);
    CHECK(m.BoundInstance(50, 1066, Difficulty::Hard) == 0);
    CHECK(runOnce(s2) == Status::Ok);
    CHECK(runOnce(mk(3)) == Status::Ok);
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 0);
    std::uint32_t s4 = mk(4);
    CHECK(Admit(m, s4, 50, tk++) == Status::DailyLimit);
    // Day boundary: period_start = now - now % day.
    const Ms nextDay = (e.now / kDay + 1) * kDay;
    e.now = nextDay - 1;
    CHECK(Admit(m, s4, 50, tk++) == Status::DailyLimit);
    e.now = nextDay;
    CHECK(Admit(m, s4, 50, tk++) == Status::Ok);
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Hard) == 2);
    // Normal is unlimited.
    CHECK(m.EntriesLeft(50, 1066, Difficulty::Normal) == 255);
    CHECK(m.CheckInvariants());
}

// Randomized sequence against invariants + a shadow model of seq monotonicity and occupancy.
static void TestRandomized() {
    for (std::uint32_t seed = 1; seed <= 40; ++seed) {
        std::mt19937 rng(seed);
        Env e; Config c; c.enabledDifficultyMask = 0x0F; c.poolCap = 8;
        auto m = e.Make(c);
        std::vector<std::uint32_t> seqs;
        std::uint32_t lastSeq = 0;
        std::uint64_t tk = 1;
        for (int step = 0; step < 3000; ++step) {
            const int op = static_cast<int>(rng() % 12);
            const std::uint64_t ch = 1 + rng() % 10;
            const std::uint32_t s = seqs.empty() ? 0 : seqs[rng() % seqs.size()];
            switch (op) {
            case 0: {
                CreateRequest r = (rng() % 2) ? PartyReq(rng() % 4) : SoloReq(ch, rng() % 4);
                r.difficulty = static_cast<Difficulty>(rng() % 4);
                e.party.gen = 3 + rng() % 3;
                auto x = m.Create(r);
                if (x.status == Status::Ok) {
                    CHECK(x.instanceSeq > lastSeq);  // §2.1 strictly monotonic, never reused
                    lastSeq = x.instanceSeq;
                    seqs.push_back(x.instanceSeq);
                }
                break;
            }
            case 1: m.MarkReady(s, rng() % 2 ? 9 : 1); break;
            case 2: { std::uint64_t t = tk++; if (m.IssueTicket(s, ch, t) == Status::Ok && rng() % 4) m.Enter(s, t, 1, ch); break; }
            case 3: m.Enter(s, tk > 1 ? 1 + rng() % (tk - 1) : 0, 1, ch); break;  // replays / bogus
            case 4: m.Leave(s, ch); break;
            case 5: m.ReturnCompleted(s, ch); break;
            case 6: m.Disconnect(s, ch); break;
            case 7: m.Reconnect(s, ch); break;
            case 8: m.PartyMemberLeft(s, ch); break;
            case 9: m.BossKilled(s); break;
            case 10: m.Reset(s, ch); m.MarkClosed(s, rng() % 2 ? 9 : 1); break;
            default: e.now += static_cast<Ms>(rng() % 120'000); m.Tick(); break;
            }
            if (rng() % 7 == 0) e.party.members.erase(ch); else e.party.members.insert(ch);
            const DungeonInstance* in = s ? m.Find(s) : nullptr;
            if (in) {
                CHECK(in->memberCount <= Limits::kMaxMembers);
                if (in->state == State::Open && in->openedAt != 0) CHECK(e.now - in->openedAt <= c.lifetimeMs + 120'000);
            }
            if (!m.CheckInvariants()) { CHECK(false); break; }
            CHECK(m.ActiveCount() <= c.poolCap);
        }
    }
}

int main() {
    TestIdsAndCreate();
    TestAllocDeadline();
    TestAdmission();
    TestCapacity();
    TestIdleBoundaries();
    TestLifetime();
    TestResetAndPartyRules();
    TestLockout();
    TestRandomized();
    std::printf("dungeon_instance_tests: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
