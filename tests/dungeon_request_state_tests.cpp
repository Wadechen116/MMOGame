// Pure tests for Server/Net/DungeonRequestState (dungeon-wire.md rev4 §6, §4.6, §4.7).
#include "DungeonRequestState.h"

#include <cstdio>
#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <map>
#include <set>

using namespace DungeonReq;

static int g_fail = 0;
static long g_checks = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        ++g_checks;                                                               \
        if (!(c)) {                                                               \
            ++g_fail;                                                             \
            if (g_fail < 30) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
        }                                                                         \
    } while (0)

static Bytes B(std::uint32_t id, std::uint8_t tag = 0) { return Bytes{1, tag, 0, 0, std::uint8_t(id), std::uint8_t(id >> 8), std::uint8_t(id >> 16), std::uint8_t(id >> 24)}; }
static Bytes R(std::uint32_t id) { Bytes b = B(id, 0xAA); b.push_back(0x5A); return b; }

static CapsPredicate CapsYes() { return [](std::uint32_t, std::uint32_t f) { return f == kDungeonV1Feature; }; }

struct Rng {
    std::uint64_t s;
    std::uint32_t Next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return std::uint32_t(s >> 11); }
    std::uint32_t Below(std::uint32_t n) { return Next() % n; }
};

static void TestGating()
{
    bool allow = true;
    std::uint32_t seenSid = 0, seenFeature = 0;
    Context c(77, 1, [&](std::uint32_t sid, std::uint32_t f) { seenSid = sid; seenFeature = f; return allow; }, true);
    CHECK(c.OnRequest(Op::Enter, 1, B(1)).admit == Admit::Accepted);
    CHECK(seenSid == 77 && seenFeature == kDungeonV1Feature);
    allow = false; // latch soft-disabled later: re-queried, never cached
    CHECK(c.OnRequest(Op::Enter, 2, B(2)).admit == Admit::NotAllowed);
    CHECK(c.HighWater() == 1);
    Context off(1, 1, CapsYes(), false);
    CHECK(off.OnRequest(Op::Enter, 1, B(1)).admit == Admit::NotAllowed);
    Context none(1, 1, CapsPredicate{}, true);
    CHECK(none.OnRequest(Op::Enter, 1, B(1)).admit == Admit::NotAllowed);
}

static void TestHighWater()
{
    Context c(1, 1, CapsYes(), true);
    CHECK(c.OnRequest(Op::Enter, 0, B(0)).admit == Admit::Malformed);
    CHECK(c.HighWater() == 0);
    CHECK(c.OnRequest(Op::Enter, 5, B(5)).admit == Admit::Accepted);
    CHECK(c.HighWater() == 5);
    CHECK(c.OnRequest(Op::Enter, 3, B(3)).admit == Admit::StaleDrop); // skipped value
    CHECK(c.HighWater() == 5);
    CHECK(c.OnRequest(Op::Enter, 0xFFFFFFFFu, B(9)).admit == Admit::Accepted);
    CHECK(c.HighWater() == 0xFFFFFFFFu);
    // exhausted: no legal new id; everything not cached drops
    CHECK(c.OnRequest(Op::Enter, 0xFFFFFFFEu, B(8)).admit == Admit::StaleDrop);
    CHECK(c.OnRequest(Op::Enter, 0xFFFFFFFFu, B(9)).admit == Admit::Coalesced);
    // reconnect: new context starts at H=0
    Context fresh(1, 1, CapsYes(), true);
    CHECK(fresh.HighWater() == 0);
    CHECK(fresh.OnRequest(Op::Enter, 1, B(1)).admit == Admit::Accepted);
}

static void TestInFlightAndBusy()
{
    Context c(1, 1, CapsYes(), true);
    for (std::uint32_t i = 1; i <= 8; ++i) CHECK(c.OnRequest(Op::Enter, i, B(i)).admit == Admit::Accepted);
    CHECK(c.InFlight() == 8);
    CHECK(c.OnRequest(Op::Enter, 9, B(9)).admit == Admit::ServerBusy);
    CHECK(c.HighWater() == 8);   // not advanced
    CHECK(c.CacheEntries() == 8); // not cached
    CHECK(c.OnRequest(Op::Enter, 9, B(9)).admit == Admit::ServerBusy);
    CHECK(c.Complete(3, R(3)) == Completion::Stored);
    CHECK(c.OnRequest(Op::Enter, 9, B(9)).admit == Admit::Accepted); // same id later = new request
    CHECK(c.HighWater() == 9);
    // in-flight never evicted: id 1 is still in flight after eviction of terminal 3
    CHECK(c.OnRequest(Op::Enter, 1, B(1)).admit == Admit::Coalesced);
    CHECK(c.OnRequest(Op::Enter, 3, B(3)).admit == Admit::StaleDrop);
}

static void TestEvictionKeepsInFlight()
{
    Context c(1, 1, CapsYes(), true);
    CHECK(c.OnRequest(Op::Reset, 1, B(1)).admit == Admit::Accepted); // stays in flight
    for (std::uint32_t i = 2; i <= 8; ++i) {
        CHECK(c.OnRequest(Op::Enter, i, B(i)).admit == Admit::Accepted);
        CHECK(c.Complete(i, R(i)) == Completion::Stored);
    }
    CHECK(c.OnRequest(Op::Enter, 9, B(9)).admit == Admit::Accepted);
    CHECK(c.CacheEntries() == 8);
    CHECK(c.Complete(1, R(1)) == Completion::Stored); // oldest in-flight survived
    CHECK(c.OnRequest(Op::Enter, 2, B(2)).admit == Admit::StaleDrop); // oldest terminal evicted
}

static void TestReplay()
{
    Context c(1, 1, CapsYes(), true);
    CHECK(c.OnRequest(Op::Leave, 4, B(4)).admit == Admit::Accepted);
    CHECK(c.OnRequest(Op::Leave, 4, B(4)).admit == Admit::Coalesced);
    CHECK(c.Complete(4, R(4)) == Completion::Stored);
    CHECK(c.Complete(4, B(1)) == Completion::AlreadyTerminal);
    AdmitResult a = c.OnRequest(Op::Leave, 4, B(4));
    CHECK(a.admit == Admit::Replay && a.replay == R(4));
    AdmitResult b = c.OnRequest(Op::Leave, 4, B(4));
    CHECK(b.replay == a.replay);
    CHECK(c.OnRequest(Op::Leave, 4, B(4, 1)).admit == Admit::Reused);
    CHECK(c.OnRequest(Op::Reset, 4, B(4)).admit == Admit::Reused);
    AdmitResult again = c.OnRequest(Op::Leave, 4, B(4));
    CHECK(again.admit == Admit::Replay && again.replay == R(4)); // original entry unchanged
}

static void TestNoReexecResetLeave()
{
    Context c(1, 1, CapsYes(), true);
    int executions = 0;
    auto send = [&](Op op, std::uint32_t id) {
        AdmitResult a = c.OnRequest(op, id, B(id, std::uint8_t(op)));
        if (a.admit == Admit::Accepted) { ++executions; c.Complete(id, R(id)); }
    };
    send(Op::Reset, 1);
    for (int i = 0; i < 20; ++i) send(Op::Reset, 1);
    send(Op::Leave, 2);
    for (std::uint32_t i = 3; i <= 20; ++i) send(Op::Enter, i); // evicts 1 and 2
    for (int i = 0; i < 20; ++i) { send(Op::Reset, 1); send(Op::Leave, 2); }
    CHECK(executions == 20);
}

static void TestLateCompletion()
{
    Context c(1, 1, CapsYes(), true);
    CHECK(c.OnRequest(Op::Enter, 1, B(1)).admit == Admit::Accepted);
    CHECK(c.Deliver(5, 1, Event::Snapshot, InstState::Open).status == DeliveryStatus::Ok);
    c.Retire();
    CHECK(c.Complete(1, R(1)) == Completion::DroppedRetired);
    CHECK(c.OnRequest(Op::Enter, 2, B(2)).admit == Admit::Retired);
    CHECK(c.Deliver(5, 2, Event::Snapshot, InstState::Open).status == DeliveryStatus::Retired);
    CHECK(c.InFlight() == 0 && c.CacheEntries() == 0);
}

static void TestDelivery()
{
    Context c(1, 1, CapsYes(), true);
    CHECK(c.Deliver(5, 3, Event::Entered, InstState::Open).status == DeliveryStatus::FirstNotFullState);
    Delivery d = c.Deliver(5, 3, Event::Snapshot, InstState::Open);
    CHECK(d.status == DeliveryStatus::Ok && d.deliverySerial == 1);
    d = c.Deliver(5, 4, Event::Entered, InstState::Open);
    CHECK(d.deliverySerial == 2);
    d = c.Deliver(5, 4, Event::ObserverExpired, InstState::Allocating); // same revision still gets a new serial
    CHECK(d.status == DeliveryStatus::Ok && d.deliverySerial == 3);
    CHECK(c.Deliver(5, 2, Event::Cleared, InstState::Open).status == DeliveryStatus::StaleRevision);
    CHECK(c.Deliver(5, 5, Event::Cleared, InstState::Open).deliverySerial == 4);
    // other instance: independent subscription, observer outcomes allowed first
    CHECK(c.Deliver(6, 1, Event::Opened, InstState::Open).deliverySerial == 1);
    CHECK(c.Deliver(7, 1, Event::Expiring, InstState::Failed).deliverySerial == 1);
    CHECK(c.Deliver(8, 1, Event::ObserverExpired, InstState::Allocating).deliverySerial == 1);
    // new context after retire starts at 1 again
    c.Retire();
    Context n(1, 1, CapsYes(), true);
    CHECK(n.Deliver(5, 9, Event::Snapshot, InstState::Open).deliverySerial == 1);
    // strictly increasing over a long run
    std::uint32_t last = 1;
    for (std::uint32_t i = 0; i < 1000; ++i) {
        Delivery x = n.Deliver(5, 9 + i, Event::MemberChanged, InstState::Open);
        CHECK(x.status == DeliveryStatus::Ok && x.deliverySerial == last + 1);
        last = x.deliverySerial;
    }
}

static void TestObservers()
{
    ObserverRegistry reg;
    std::vector<std::pair<std::uint64_t, ObserverOutcome>> sent;
    bool queueOk = true;
    ObserverRegistry::Enqueue enq = [&](std::uint64_t ctx, std::uint32_t, ObserverOutcome o) {
        if (!queueOk) return false;
        sent.emplace_back(ctx, o);
        return true;
    };
    CHECK(reg.Add(1, 10, 1000) == Register::Registered);
    CHECK(reg.Add(1, 11, 1000) == Register::BusyContext);
    for (std::uint64_t c = 2; c <= 7; ++c) CHECK(reg.Add(c, 10, 1000) == Register::Registered);
    CHECK(reg.Add(8, 10, 1000) == Register::BusyInstance);
    CHECK(reg.CountForInstance(10) == 7);
    CHECK(reg.Add(8, 11, 1000) == Register::Registered);

    // Open transition: each observer exactly one Opened; second decision is a no-op
    CHECK(reg.OnInstanceTransition(10, ObserverOutcome::Opened, enq).empty());
    CHECK(sent.size() == 7);
    CHECK(reg.RetireObserver(10, 1, ObserverOutcome::Opened, enq) == RetireResult::NotRegistered);
    CHECK(reg.ExpireDue(5000, [](std::uint32_t) { return InstState::Open; }, enq).empty());
    CHECK(sent.size() == 8); // ctx 8 on seq 11 expired (state given Open -> Opened)
    CHECK(sent.size() == 8 && sent[7].first == 8 && sent[7].second == ObserverOutcome::Opened);
    CHECK(reg.Size() == 0);
    // no duplicate outcome on either path afterwards
    reg.ExpireDue(9000, [](std::uint32_t) { return InstState::Open; }, enq);
    reg.OnInstanceTransition(11, ObserverOutcome::Opened, enq);
    reg.OnInstanceTransition(10, ObserverOutcome::Opened, enq);
    CHECK(sent.size() == 8);

    // timer first: ObserverExpired, then later Open transition finds nothing
    sent.clear();
    CHECK(reg.Add(1, 20, 1000) == Register::Registered);
    CHECK(reg.ExpireDue(1999, [](std::uint32_t) { return InstState::Allocating; }, enq).empty());
    CHECK(sent.empty()); // grace not yet over
    reg.ExpireDue(2000, [](std::uint32_t) { return InstState::Allocating; }, enq);
    CHECK(sent.size() == 1 && sent[0].second == ObserverOutcome::ObserverExpired);
    reg.OnInstanceTransition(20, ObserverOutcome::Opened, enq);
    reg.ExpireDue(9999, [](std::uint32_t) { return InstState::Allocating; }, enq);
    CHECK(sent.size() == 1);
    // re-register: a second ObserverExpired is allowed (new registration)
    CHECK(reg.Add(1, 20, 3000) == Register::Registered);
    reg.ExpireDue(4000, [](std::uint32_t) { return InstState::Allocating; }, enq);
    CHECK(sent.size() == 2);

    // expired while Failed transition not yet processed -> Failed
    sent.clear();
    CHECK(reg.Add(2, 30, 0) == Register::Registered);
    reg.ExpireDue(1000, [](std::uint32_t) { return InstState::Failed; }, enq);
    CHECK(sent.size() == 1 && sent[0].second == ObserverOutcome::Failed);

    // enqueue failure: removed, close-connection signal, no retry
    sent.clear();
    CHECK(reg.Add(3, 40, 0) == Register::Registered);
    queueOk = false;
    std::vector<std::uint64_t> close = reg.OnInstanceTransition(40, ObserverOutcome::Failed, enq);
    CHECK(close.size() == 1 && close[0] == 3);
    CHECK(!reg.IsRegistered(3, 40));
    queueOk = true;
    CHECK(reg.RetireObserver(40, 3, ObserverOutcome::Failed, enq) == RetireResult::NotRegistered);
    CHECK(sent.empty());

    // timer-path enqueue failure: close signal for that ctx, observer removed, nothing resent
    CHECK(reg.Add(5, 60, 0) == Register::Registered);
    queueOk = false;
    close = reg.ExpireDue(1000, [](std::uint32_t) { return InstState::Allocating; }, enq);
    CHECK(close.size() == 1 && close[0] == 5);
    CHECK(!reg.IsRegistered(5, 60) && reg.Size() == 0);
    queueOk = true;
    reg.ExpireDue(5000, [](std::uint32_t) { return InstState::Allocating; }, enq);
    reg.OnInstanceTransition(60, ObserverOutcome::Opened, enq);
    CHECK(sent.empty());

    // context retirement drops silently
    CHECK(reg.Add(4, 50, 0) == Register::Registered);
    reg.DropContext(4);
    reg.OnInstanceTransition(50, ObserverOutcome::Opened, enq);
    CHECK(sent.empty());
}

static void TestEndSubscriptionNoReset()
{
    Context c(1, 1, CapsYes(), true);
    CHECK(c.Deliver(5, 1, Event::Snapshot, InstState::Open).deliverySerial == 1);
    CHECK(c.EndSubscription(5) == EndResult::Ended);
    Delivery d = c.Deliver(5, 2, Event::Snapshot, InstState::Open); // Codex repro
    CHECK(d.status == DeliveryStatus::Ended && d.deliverySerial == 0);
    CHECK(c.Deliver(5, 3, Event::Opened, InstState::Open).status == DeliveryStatus::Ended);
    CHECK(c.EndSubscription(5) == EndResult::AlreadyEnded);
    CHECK(c.IsEnded(5) && !c.IsRetired());
    // ending a never-subscribed seq also blocks it
    CHECK(c.EndSubscription(6) == EndResult::Ended);
    CHECK(c.Deliver(6, 1, Event::Snapshot, InstState::Open).status == DeliveryStatus::Ended);
    // bounded store: fill, then overflow retires the context
    Context b(1, 1, CapsYes(), true);
    for (std::uint32_t s = 1; s <= kMaxEndedSubscriptions; ++s) {
        CHECK(b.Deliver(s, 1, Event::Snapshot, InstState::Open).deliverySerial == 1);
        CHECK(b.EndSubscription(s) == EndResult::Ended);
    }
    CHECK(b.EndedCount() == kMaxEndedSubscriptions);
    CHECK(b.Deliver(1000, 1, Event::Snapshot, InstState::Open).deliverySerial == 1);
    CHECK(b.EndSubscription(1000) == EndResult::ContextRetired);
    CHECK(b.IsRetired());
    CHECK(b.Deliver(1, 9, Event::Snapshot, InstState::Open).status == DeliveryStatus::Retired);
    CHECK(b.EndSubscription(2) == EndResult::Retired);
}

static void TestObserverDeadlineBounds()
{
    ObserverRegistry reg;
    int sent = 0;
    ObserverRegistry::Enqueue enq = [&](std::uint64_t, std::uint32_t, ObserverOutcome) { ++sent; return true; };
    auto alloc = [](std::uint32_t) { return InstState::Allocating; };
    CHECK(reg.Add(1, 10, UINT64_MAX - 500) == Register::InvalidDeadline); // Codex repro
    CHECK(reg.Size() == 0);
    CHECK(reg.Add(1, 10, kMaxAllocDeadlineMs + 1) == Register::InvalidDeadline);
    CHECK(reg.Add(1, 10, kMaxAllocDeadlineMs) == Register::Registered);
    reg.ExpireDue(0, alloc, enq);
    reg.ExpireDue(kMaxClockMs - 1, alloc, enq);
    CHECK(sent == 0 && reg.IsRegistered(1, 10)); // not early
    reg.ExpireDue(kMaxClockMs, alloc, enq);
    CHECK(sent == 1 && reg.Size() == 0);
}

static void TestOpenVsTimerExactlyOne()
{
    // Both orders, both outcomes: Open transition and timer never both emit.
    for (int order = 0; order < 2; ++order) {
        ObserverRegistry reg;
        std::vector<ObserverOutcome> sent;
        ObserverRegistry::Enqueue enq = [&](std::uint64_t, std::uint32_t, ObserverOutcome o) { sent.push_back(o); return true; };
        auto open = [](std::uint32_t) { return InstState::Open; };
        CHECK(reg.Add(1, 10, 1000) == Register::Registered);
        if (order == 0) {
            reg.OnInstanceTransition(10, ObserverOutcome::Opened, enq);
            reg.ExpireDue(5000, open, enq);
        } else {
            reg.ExpireDue(5000, open, enq); // already Open at expiry -> Opened
            reg.OnInstanceTransition(10, ObserverOutcome::Opened, enq);
        }
        CHECK(sent.size() == 1 && sent[0] == ObserverOutcome::Opened);
        CHECK(reg.Size() == 0);
    }
}

static void TestLockoutVersion()
{
    LockoutVersion v;
    CHECK(v.Current() == 1);
    CHECK(*v.Bump() == 2);
    CHECK(*v.Bump() == 3);
    CHECK(v.Current() == 3); // push and query read the same counter
    for (int i = 0; i < 100; ++i) v.Bump();
    CHECK(v.Current() == 103);
}

static LockoutRow Row(std::uint32_t t, std::uint8_t left, std::uint32_t bound = 0) { return LockoutRow{LockoutKey{t, 1}, left, bound}; }

static void TestMergeBasics()
{
    // Codex counterexample: Complete V20 with only A, then old filtered V10 with B -> rejected
    ClientLockoutMerge m;
    CHECK(m.Apply({20, true, {Row(1, 3)}}));
    CHECK(m.Apply({10, false, {Row(2, 5)}}));
    CHECK(m.Table().count(LockoutKey{2, 1}) == 0);
    // B existed at V5, deleted by Complete V20, old filtered V10 cannot resurrect it
    ClientLockoutMerge m2;
    CHECK(m2.Apply({5, false, {Row(2, 5)}}));
    CHECK(m2.Apply({20, true, {Row(1, 3)}}));
    CHECK(m2.Table().count(LockoutKey{2, 1}) == 0);
    CHECK(m2.Apply({10, false, {Row(2, 4)}}));
    CHECK(m2.Table().count(LockoutKey{2, 1}) == 0);
    // same-version disjoint filtered replies both apply
    ClientLockoutMerge m3;
    CHECK(m3.Apply({7, false, {Row(1, 1)}}));
    CHECK(m3.Apply({7, false, {Row(2, 2)}}));
    CHECK(m3.Table().size() == 2);
    // filtered never deletes unlisted keys
    CHECK(m3.Apply({8, false, {Row(1, 0)}}));
    CHECK(m3.Table().size() == 2);
    // older Complete does not delete/overwrite newer push keys; Complete < completeVersion discarded
    ClientLockoutMerge m4;
    CHECK(m4.Apply({9, false, {Row(1, 1)}}));
    CHECK(m4.Apply({6, true, {Row(2, 2)}}));
    CHECK(m4.Table().at(LockoutKey{1, 1}).row.entriesLeft == 1);
    CHECK(!m4.Apply({5, true, {Row(1, 9), Row(2, 9)}}));
    // duplicate key discards packet
    CHECK(!m4.Apply({30, false, {Row(3, 1), Row(3, 2)}}));
    CHECK(m4.Table().count(LockoutKey{3, 1}) == 0);
}

// Server simulation with a fixed key set (V1 invariant) + random reordering.
static void TestMergeRandom(std::uint64_t seed)
{
    Rng rng{seed};
    const std::uint32_t K = 5;
    LockoutVersion ver;
    std::map<std::uint32_t, std::map<std::uint32_t, LockoutRow>> hist; // key -> version -> row
    for (std::uint32_t k = 1; k <= K; ++k) hist[k][1] = Row(k, 10);
    auto stateAt = [&](std::uint32_t k, std::uint32_t v) { return std::prev(hist[k].upper_bound(v))->second; };
    std::vector<LockoutPacket> queue;
    ClientLockoutMerge cl;
    std::map<std::uint32_t, std::uint32_t> maxSeen;
    for (int op = 0; op < 4000; ++op) {
        const std::uint32_t r = rng.Below(10);
        if (r < 3) {
            const std::uint32_t k = 1 + rng.Below(K);
            const std::uint32_t v = *ver.Bump();
            hist[k][v] = Row(k, std::uint8_t(rng.Below(11)), rng.Below(3));
        } else if (r < 5) {
            LockoutPacket p{ver.Current(), false, {}};
            for (std::uint32_t k = 1; k <= K; ++k)
                if (rng.Below(2)) p.rows.push_back(stateAt(k, p.version));
            queue.push_back(p);
        } else if (r < 6) {
            LockoutPacket p{ver.Current(), true, {}};
            for (std::uint32_t k = 1; k <= K; ++k) p.rows.push_back(stateAt(k, p.version));
            queue.push_back(p);
        } else if (!queue.empty()) {
            const std::size_t i = rng.Below(std::uint32_t(queue.size()));
            LockoutPacket p = queue[i];
            queue.erase(queue.begin() + std::ptrdiff_t(i));
            cl.Apply(p);
            for (const LockoutRow& row : p.rows)
                if (p.version > maxSeen[row.key.templateMap]) maxSeen[row.key.templateMap] = p.version;
            // oracle: each key shows the newest received version and the server state at it
            for (const auto& kv : maxSeen) {
                auto it = cl.Table().find(LockoutKey{kv.first, 1});
                CHECK(it != cl.Table().end());
                if (it == cl.Table().end()) continue;
                CHECK(it->second.keyVersion == kv.second);
                const LockoutRow want = stateAt(kv.first, kv.second);
                CHECK(it->second.row.entriesLeft == want.entriesLeft && it->second.row.boundSeq == want.boundSeq);
            }
            CHECK(cl.Table().size() == maxSeen.size());
        }
    }
}

// Randomized request sequence: invariants vs. a reference ledger.
static void TestRandomRequests(std::uint64_t seed)
{
    Rng rng{seed};
    Context c(1, 1, CapsYes(), true);
    std::set<std::uint32_t> executed;
    std::map<std::uint32_t, Bytes> completed;
    std::vector<std::uint32_t> inflight;
    std::uint32_t nextId = 1;
    for (int op = 0; op < 20000; ++op) {
        const std::uint32_t r = rng.Below(10);
        const std::uint32_t hBefore = c.HighWater();
        if (r < 4) {
            const std::uint32_t id = nextId + rng.Below(3);
            const AdmitResult a = c.OnRequest(Op(1 + rng.Below(3)), id, B(id));
            if (a.admit == Admit::Accepted) {
                CHECK(id > hBefore);
                CHECK(executed.insert(id).second);
                inflight.push_back(id);
                nextId = id + 1;
            } else {
                CHECK(c.HighWater() == hBefore);
            }
            if (a.admit == Admit::ServerBusy) CHECK(inflight.size() == kMaxInFlight);
        } else if (r < 7 && !inflight.empty()) {
            const std::size_t i = rng.Below(std::uint32_t(inflight.size()));
            const std::uint32_t id = inflight[i];
            inflight.erase(inflight.begin() + std::ptrdiff_t(i));
            CHECK(c.Complete(id, R(id)) == Completion::Stored);
            completed[id] = R(id);
        } else if (hBefore > 0) {
            const std::uint32_t id = 1 + rng.Below(hBefore);
            const AdmitResult a = c.OnRequest(Op::Enter, id, B(id));
            CHECK(a.admit != Admit::Accepted);
            if (a.admit == Admit::Replay) CHECK(completed.count(id) && a.replay == completed[id]);
            if (a.admit == Admit::Coalesced)
                CHECK(std::find(inflight.begin(), inflight.end(), id) != inflight.end());
            CHECK(c.HighWater() == hBefore);
        }
        CHECK(c.InFlight() == inflight.size());
        CHECK(c.InFlight() <= kMaxInFlight && c.CacheEntries() <= kCacheSize);
        for (std::uint32_t id : inflight) // in-flight never evicted
            CHECK(c.OnRequest(Op::Enter, id, B(id)).admit != Admit::StaleDrop);
    }
}

// SerialExhausted branch: lastSerial == 0xFFFFFFFF -> SerialExhausted + tombstone; later -> Ended.
static void TestSerialExhausted()
{
    Context c(1, 1, CapsYes(), true);
    const std::uint32_t seq = 4242;
    Delivery d0 = c.Deliver(seq, 1, Event::Snapshot, InstState::Open);
    CHECK(d0.status == DeliveryStatus::Ok && d0.deliverySerial == 1);
    CHECK(c.TestSetLastSerial(seq, 0xFFFFFFFEu));
    Delivery dLast = c.Deliver(seq, 2, Event::MemberChanged, InstState::Open);
    CHECK(dLast.status == DeliveryStatus::Ok && dLast.deliverySerial == 0xFFFFFFFFu);
    CHECK(!c.IsEnded(seq));
    const std::size_t endedBefore = c.EndedCount();
    Delivery dx = c.Deliver(seq, 3, Event::MemberChanged, InstState::Open);
    CHECK(dx.status == DeliveryStatus::SerialExhausted);
    CHECK(c.IsEnded(seq));
    CHECK(c.EndedCount() == endedBefore + 1);
    CHECK(c.Deliver(seq, 4, Event::MemberChanged, InstState::Open).status == DeliveryStatus::Ended);
    CHECK(c.Deliver(seq, 5, Event::Snapshot, InstState::Open).status == DeliveryStatus::Ended); // no reset
    CHECK(c.EndSubscription(seq) == EndResult::AlreadyEnded);
    CHECK(!c.IsRetired());
    // Other seqs unaffected.
    CHECK(c.Deliver(seq + 1, 1, Event::Snapshot, InstState::Open).status == DeliveryStatus::Ok);
}

int main()
{
    TestSerialExhausted();
    TestGating();
    TestHighWater();
    TestInFlightAndBusy();
    TestEvictionKeepsInFlight();
    TestReplay();
    TestNoReexecResetLeave();
    TestLateCompletion();
    TestDelivery();
    TestObservers();
    TestEndSubscriptionNoReset();
    TestObserverDeadlineBounds();
    TestOpenVsTimerExactlyOne();
    TestLockoutVersion();
    TestMergeBasics();
    for (std::uint64_t s = 1; s <= 5; ++s) { TestMergeRandom(s * 0x9E3779B97F4A7C15ull); TestRandomRequests(s * 0xD1B54A32D192ED03ull); }
    std::printf("dungeon_request_state_tests: checks=%ld failures=%d\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
