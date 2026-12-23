// RegionStandby (hot standby of a region) tests (owner: Claude).
// Part 1: state machine with a fake IWorldReader + fake clock (deterministic, no DB).
// Part 2: WorldService::Start(standby) on a SQLite file against a real owner store: tail, takeover after TTL,
//         nothing fenced written before Start returns, HP checkpoint written after the last tailed seq restored.
// Usage: region_standby_tests <scratch dir>
#include "RegionStandby.h"
#include "WorldService.h"
#include "WorldStore.h"
#include "Persistence.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

using namespace mmo;
using namespace mmo::core;
using store::WErr;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

const store::RegionKey kR{1, 3, 1};
const store::NodeIdentity kSelf{2, 0x22};
const store::NodeIdentity kOwner{1, 0x11};

// Scripted region: events, head and snapshot are what the test says.
struct FakeReader final : store::IWorldReader {
    std::vector<store::Event> events;
    store::RegionHead head;
    store::RegionSnapshot snap;     // LoadRegion answer (lease fields filled by the test)
    int headReads = 0, eventReads = 0, loads = 0;
    std::function<void()> onReadEvents, onLoad;   // run inside the (blocking) read: the world moves meanwhile
    store::WResult<store::RegionSnapshot> LoadRegion(const store::RegionKey&) override
    {
        loads++;
        if (onLoad) onLoad();
        return snap;
    }
    store::WResult<std::vector<store::Event>> ReadEvents(const store::RegionKey&, uint64_t after, uint32_t max) override
    {
        eventReads++;
        if (onReadEvents) onReadEvents();
        std::vector<store::Event> out;
        for (const auto& e : events)
            if (e.seq > after && out.size() < max) out.push_back(e);
        return out;
    }
    store::WResult<store::RegionHead> ReadRegionHead(const store::RegionKey&) override
    {
        headReads++;
        return head;
    }
    void Owner(uint64_t epoch, uint64_t seq, bool expired)
    {
        head.exists = true;
        head.owner = kOwner;
        head.epoch = epoch;
        head.committedSeq = seq;
        head.dbNowMs = 1000;
        head.leaseExpiresDbMs = expired ? 1000 : 5000;
        snap.lease.owner = kOwner;
        snap.lease.epoch = epoch;
        snap.lease.committedSeq = seq;
    }
};

struct Harness {
    FakeReader rd;
    uint64_t clock = 100;
    int polls = 0;
    bool regOk = true;
    int released = 0;
    std::vector<store::WResult<store::Lease>> acquireScript;  // consumed in order; last one repeats
    int acquires = 0;
    std::function<void(Harness&)> onPoll;                    // runs in each sleep (the world moves)
    std::function<void(Harness&)> onAcquire;                 // runs inside acquire (before it returns)
    bool stop = false;

    RegionStandby::Result Run()
    {
        RegionStandby::Hooks h;
        h.reader = &rd;
        h.region = kR;
        h.self = kSelf;
        h.verbose = false;
        h.nowMs = [this] { return clock; };
        h.sleepMs = [this](uint32_t ms) {
            clock += ms;
            polls++;
            if (onPoll) onPoll(*this);
        };
        h.registrationOk = [this] { return regOk; };
        h.stopRequested = [this] { return stop || polls > 200; };  // safety: a stuck machine ends as Stopped
        h.acquire = [this]() -> store::WResult<store::Lease> {
            const size_t i = std::min<size_t>(size_t(acquires), acquireScript.size() - 1);
            acquires++;
            auto r = acquireScript[i];
            if (onAcquire) onAcquire(*this);
            if (std::holds_alternative<store::Lease>(r)) {
                // The DB now shows us as owner with the new epoch.
                const auto& l = std::get<store::Lease>(r);
                rd.snap.lease.owner = l.owner;
                rd.snap.lease.epoch = l.epoch;
                rd.head.owner = l.owner;
                rd.head.epoch = l.epoch;
                rd.head.leaseExpiresDbMs = rd.head.dbNowMs + 3000;
            }
            return r;
        };
        h.release = [this](const store::Lease&) { released++; };
        RegionStandby sb(std::move(h));
        return sb.Run();
    }
};

store::Lease NewLease(uint64_t epoch, uint64_t seq)
{
    store::Lease l;
    l.region = kR;
    l.owner = kSelf;
    l.epoch = epoch;
    l.committedSeq = seq;
    l.dbNowMs = 1000;
    l.expiresAtMs = 4000;
    return l;
}

void Events(FakeReader& rd, std::initializer_list<std::pair<uint64_t, uint64_t>> seqEpoch)
{
    for (auto [s, e] : seqEpoch) rd.events.push_back({s, e, 1, "k"});
}

void SafetyTests()
{
    {   // health lost during a long ReadForward (tailing) -> Fault, no acquire, no Ready, bounded batches per poll
        Harness t;
        for (uint64_t i = 1; i <= 256 * 100; i++) t.rd.events.push_back({i, 1, 1, "k"});
        t.rd.Owner(1, 256 * 100, true);
        t.acquireScript = {NewLease(2, 256 * 100)};
        t.rd.onReadEvents = [&t] { if (t.rd.eventReads == 10) t.regOk = false; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.acquires == 0 && t.released == 0);
        CHECK(t.rd.eventReads == 10);  // checked right after the blocking read; no further batch
    }
    {   // bounded tailing: 100 batches behind -> at most 64 per poll; no acquire while behind; then Ready
        Harness t;
        for (uint64_t i = 1; i <= 256 * 100; i++) t.rd.events.push_back({i, 1, 1, "k"});
        t.rd.Owner(1, 256 * 100, true);
        t.acquireScript = {NewLease(2, 256 * 100)};
        int readsAtFirstPoll = -1;
        t.onPoll = [&](Harness& h) { if (h.polls == 1) readsAtFirstPoll = h.rd.eventReads; };
        auto r = t.Run();
        CHECK(readsAtFirstPoll == 64 && t.acquires == 1);
        CHECK(r.state == RegionStandby::State::Ready && r.tailedThrough == 256 * 100);
    }
    {   // health lost during the catch-up ReadForward (lease held) -> Release + Fault
        Harness t;
        Events(t.rd, {{1, 1}});
        t.rd.Owner(1, 1, true);
        t.acquireScript = {NewLease(2, 1)};
        t.onAcquire = [](Harness& h) { h.rd.onReadEvents = [&h] { h.regOk = false; }; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.released == 1);
    }
    {   // stop during Acquire (Ok returned) -> Release + Stopped, never Ready
        Harness t;
        Events(t.rd, {{1, 1}});
        t.rd.Owner(1, 1, true);
        t.acquireScript = {NewLease(2, 1)};
        t.onAcquire = [](Harness& h) { h.stop = true; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Stopped && r.exitCode == 0 && t.released == 1 && t.acquires == 1);
    }
    {   // stop during a refused (LeaseHeld) Acquire -> Stopped, nothing to release
        Harness t;
        t.rd.Owner(1, 0, true);
        t.acquireScript = {store::WResult<store::Lease>(WErr::LeaseHeld)};
        t.onAcquire = [](Harness& h) { h.stop = true; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Stopped && t.released == 0 && t.acquires == 1);
    }
    {   // health lost during Acquire -> Release + Fault
        Harness t;
        t.rd.Owner(1, 0, true);
        t.acquireScript = {NewLease(2, 0)};
        t.onAcquire = [](Harness& h) { h.regOk = false; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.released == 1);
    }
    {   // health lost between Acquire and the final LoadRegion (inside the final load) -> Release + Fault
        Harness t;
        Events(t.rd, {{1, 1}});
        t.rd.Owner(1, 1, true);
        t.acquireScript = {NewLease(2, 1)};
        t.onAcquire = [](Harness& h) { h.rd.onLoad = [&h] { h.regOk = false; }; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.released == 1 && t.rd.loads >= 1);
    }
    {   // stop during the final LoadRegion -> Release + Stopped
        Harness t;
        t.rd.Owner(1, 0, true);
        t.acquireScript = {NewLease(2, 0)};
        t.onAcquire = [](Harness& h) { h.rd.onLoad = [&h] { h.stop = true; }; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Stopped && t.released == 1);
    }
    {   // health lost during a warm snapshot while tailing -> Fault, no acquire
        Harness t;
        t.rd.Owner(1, 0, false);
        t.acquireScript = {NewLease(2, 0)};
        t.rd.onLoad = [&t] { t.regOk = false; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && t.acquires == 0 && t.released == 0);
    }

    // Listener-bind gate after the ready proof Ok (GameServer::PublishStandbyProof).
    StandbyBindCheck ok;
    ok.registrationPresent = true;
    ok.registrationDeadlineMs = 2000;
    ok.authorityReady = true;
    ok.validUntilMs = 3000;
    ok.nowMs = 1000;
    CHECK(StandbyBindRefusal(ok) == nullptr);
    {   // proof Ok arriving after the registration cutoff (main loop not polled yet) -> no bind
        auto c = ok; c.nowMs = 2000; CHECK(StandbyBindRefusal(c) != nullptr);
        c = ok; c.registrationDeadlineMs = 0; CHECK(StandbyBindRefusal(c) != nullptr);
        c = ok; c.registrationFailed = true; CHECK(StandbyBindRefusal(c) != nullptr);
        c = ok; c.registrationPresent = false; CHECK(StandbyBindRefusal(c) != nullptr);
    }
    {   // proof Ok arriving after the lease usable cutoff -> no bind
        auto c = ok; c.registrationDeadlineMs = 9000; c.nowMs = 3000; CHECK(StandbyBindRefusal(c) != nullptr);
        c = ok; c.validUntilMs = 0; CHECK(StandbyBindRefusal(c) != nullptr);
        c = ok; c.authorityReady = false; CHECK(StandbyBindRefusal(c) != nullptr);
        c = ok; c.stop = true; CHECK(StandbyBindRefusal(c) != nullptr);
    }
}

void FakeTests()
{
    {   // happy path: tail 3 events, owner expires, takeover; final snapshot = the store's.
        Harness t;
        Events(t.rd, {{1, 1}, {2, 1}, {3, 1}});
        t.rd.Owner(1, 3, false);
        t.acquireScript = {NewLease(2, 3)};
        t.onPoll = [](Harness& h) { if (h.polls == 3) h.rd.head.leaseExpiresDbMs = h.rd.head.dbNowMs; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Ready && r.exitCode == 0 && r.tailedThrough == 3 && r.lease.epoch == 2 &&
              r.snapshot.lease.epoch == 2 && t.released == 0 && t.acquires == 1 && r.expiryObservedMs != 0 &&
              r.acquiredMs >= r.expiryObservedMs && r.readyMs >= r.acquiredMs);
    }
    {   // continuity gap -> Fault (never skipped)
        Harness t;
        Events(t.rd, {{1, 1}, {3, 1}});
        t.rd.Owner(1, 3, false);
        t.acquireScript = {NewLease(2, 3)};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode != 0 && t.acquires == 0);
    }
    {   // committed seq ahead of the events (missing tail) -> Fault
        Harness t;
        Events(t.rd, {{1, 1}});
        t.rd.Owner(1, 2, false);
        t.acquireScript = {NewLease(2, 2)};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && t.acquires == 0);
    }
    {   // epoch regression -> Fault
        Harness t;
        Events(t.rd, {{1, 2}, {2, 1}});
        t.rd.Owner(2, 2, false);
        t.acquireScript = {NewLease(3, 2)};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && t.acquires == 0);
    }
    {   // committedSeq decrease -> Fault
        Harness t;
        Events(t.rd, {{1, 1}, {2, 1}});
        t.rd.Owner(1, 2, false);
        t.acquireScript = {NewLease(2, 2)};
        t.onPoll = [](Harness& h) { if (h.polls == 2) h.rd.head.committedSeq = 1; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.acquires == 0);
    }
    {   // region epoch going back in the head -> Fault
        Harness t;
        t.rd.Owner(3, 0, false);
        t.acquireScript = {NewLease(4, 0)};
        t.onPoll = [](Harness& h) { if (h.polls == 2) h.rd.head.epoch = 2; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && t.acquires == 0);
    }
    {   // LeaseHeld -> back to Tailing (not fatal), later Ok
        Harness t;
        Events(t.rd, {{1, 1}});
        t.rd.Owner(1, 1, true);
        t.acquireScript = {WErr::LeaseHeld, NewLease(2, 1)};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Ready && t.acquires == 2 && r.acquireAttempts == 2 && r.lease.epoch == 2);
    }
    {   // NotOwner (registration refused by the DAL) -> Fault exit 4
        Harness t;
        t.rd.Owner(1, 0, true);
        t.acquireScript = {WErr::NotOwner};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.acquires == 1 && t.released == 0);
    }
    {   // no owner at all (fresh region): acquire right away
        Harness t;
        t.acquireScript = {NewLease(1, 0)};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Ready && r.lease.epoch == 1 && t.acquires == 1);
    }
    {   // final LoadRegion mismatch (committed seq moved past the tailed seq) -> Release + Fault
        // Final snapshot wrong in one field each: owner boot, committed seq, epoch; or a new-epoch event.
        Harness t2;
        Events(t2.rd, {{1, 1}});
        t2.rd.Owner(1, 1, true);
        t2.acquireScript = {NewLease(2, 1)};
        // run t2 with a snapshot overridden after acquire
        auto run = [](Harness& h, std::function<void(FakeReader&)> corrupt) {
            auto orig = h.acquireScript;
            RegionStandby::Hooks hk;
            hk.reader = &h.rd;
            hk.region = kR;
            hk.self = kSelf;
            hk.verbose = false;
            hk.nowMs = [&h] { return h.clock; };
            hk.sleepMs = [&h](uint32_t ms) { h.clock += ms; h.polls++; };
            hk.stopRequested = [&h] { return h.polls > 200; };
            hk.acquire = [&h, orig, corrupt]() -> store::WResult<store::Lease> {
                h.acquires++;
                const auto& l = std::get<store::Lease>(orig[0]);
                h.rd.snap.lease.owner = l.owner;
                h.rd.snap.lease.epoch = l.epoch;
                corrupt(h.rd);
                return orig[0];
            };
            hk.release = [&h](const store::Lease&) { h.released++; };
            RegionStandby sb(std::move(hk));
            return sb.Run();
        };
        auto r1 = run(t2, [](FakeReader& rd) { rd.snap.lease.owner.boot = 0x99; });
        CHECK(r1.state == RegionStandby::State::Fault && t2.released == 1);
        Harness t3;
        Events(t3.rd, {{1, 1}});
        t3.rd.Owner(1, 1, true);
        t3.acquireScript = {NewLease(2, 1)};
        auto r2 = run(t3, [](FakeReader& rd) { rd.snap.lease.committedSeq = 2; });
        CHECK(r2.state == RegionStandby::State::Fault && t3.released == 1);
        Harness t4;
        Events(t4.rd, {{1, 1}});
        t4.rd.Owner(1, 1, true);
        t4.acquireScript = {NewLease(2, 1)};
        auto r3 = run(t4, [](FakeReader& rd) { rd.snap.lease.epoch = 3; });
        CHECK(r3.state == RegionStandby::State::Fault && t4.released == 1);
        // An event of the NEW epoch (or later) appearing during catch-up -> Release + Fault.
        Harness t5;
        Events(t5.rd, {{1, 1}});
        t5.rd.Owner(1, 1, true);
        t5.acquireScript = {NewLease(2, 1)};
        auto r4 = run(t5, [](FakeReader& rd) { rd.events.push_back({2, 2, 1, "x"}); rd.snap.lease.committedSeq = 2; });
        CHECK(r4.state == RegionStandby::State::Fault && t5.released == 1);
    }
    {   // registration lost while tailing -> Fault exit 4, nothing acquired
        Harness t;
        t.rd.Owner(1, 0, false);
        t.acquireScript = {NewLease(2, 0)};
        t.onPoll = [](Harness& h) { if (h.polls == 3) h.regOk = false; };
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.acquires == 0);
    }
    {   // registration never healthy -> Fault before tailing
        Harness t;
        t.regOk = false;
        t.acquireScript = {NewLease(1, 0)};
        auto r = t.Run();
        CHECK(r.state == RegionStandby::State::Fault && r.exitCode == 4 && t.rd.headReads == 0);
    }
}

// ---------------- Part 2: real SQLite owner + WorldService standby ----------------

// Wraps the standby's store: any fenced call (write / renew / release) before `armed` is cleared aborts the test.
std::atomic<bool> g_writesForbidden{true};
std::atomic<int> g_acquires{0};
class NoWriteStore final : public store::IWorldStore {
public:
    explicit NoWriteStore(std::unique_ptr<persist::Database> db) : db_(std::move(db)), s_(*db_, mmo::persist::kRawHandleForTest) { s_.AllowUnfencedActorsForTests(true); }
    static void Guard(const char* what)
    {
        if (g_writesForbidden.load()) {
            std::printf("FAIL: standby called %s before recovery completed\n", what);
            std::abort();
        }
    }
    store::WResult<store::Lease> Acquire(const store::RegionKey& r, const store::NodeIdentity& w, uint32_t t) override { ++g_acquires; return s_.Acquire(r, w, t); }
    store::WResult<store::Lease> Renew(const store::Fence& f, uint32_t t) override { Guard("Renew"); return s_.Renew(f, t); }
    store::WResult<persist::Unit> Release(const store::Fence& f) override { Guard("Release"); return s_.Release(f); }
    store::WResult<uint64_t> Append(const store::Fence& f, const store::RequestId& q, uint64_t s, std::vector<store::Event> e,
                                    const std::vector<store::EntityState>& u) override { Guard("Append"); return s_.Append(f, q, s, std::move(e), u); }
    store::WResult<store::KillOutcome> CommitKill(const store::Fence& f, uint64_t s, const store::KillRequest& k) override { Guard("CommitKill"); return s_.CommitKill(f, s, k); }
    store::WResult<store::PickupOutcome> CommitPickup(const store::Fence& f, uint64_t s, const store::PickupRequest& p) override { Guard("CommitPickup"); return s_.CommitPickup(f, s, p); }
    store::WResult<uint64_t> ExpireGroundItems(const store::Fence& f, const store::RequestId& q, uint64_t s, const std::vector<store::ItemKey>& i) override { Guard("ExpireGroundItems"); return s_.ExpireGroundItems(f, q, s, i); }
    store::WResult<uint32_t> CheckpointMonsterHp(const store::Fence& f, const std::vector<store::MonsterHp>& b) override { Guard("CheckpointMonsterHp"); return s_.CheckpointMonsterHp(f, b); }
    store::WResult<store::RegionSnapshot> LoadRegion(const store::RegionKey& r) override { return s_.LoadRegion(r); }
    store::WResult<std::vector<store::Event>> ReadEvents(const store::RegionKey& r, uint64_t a, uint32_t m) override { return s_.ReadEvents(r, a, m); }
    store::WResult<store::RegionHead> ReadRegionHead(const store::RegionKey& r) override { return s_.ReadRegionHead(r); }
private:
    std::unique_ptr<persist::Database> db_;
    store::WorldStore s_;
};

void EndToEnd(const std::string& dir)
{
    const std::string path = dir + "/region_standby_test.db";
    for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str());
    auto ownerDb = persist::Database::Open(path);
    CHECK(ownerDb.ok());
    if (!ownerDb.ok()) return;
    store::WorldStore owner(*ownerDb.value(), mmo::persist::kRawHandleForTest);
    const uint32_t ownerTtl = 600;
    auto la = owner.Acquire(kR, kOwner, ownerTtl);
    CHECK(std::holds_alternative<store::Lease>(la));
    if (!std::holds_alternative<store::Lease>(la)) return;
    const store::Fence f{kR, kOwner, std::get<store::Lease>(la).epoch};
    uint64_t seq = std::get<store::Lease>(la).committedSeq;
    auto ok = [](const store::WResult<uint64_t>& r) { return std::holds_alternative<uint64_t>(r); };
    store::EntityState m1{3001, 2, 1, 1, true, "a"}, m2{3002, 2, 1, 1, true, "b"};
    auto a1 = owner.Append(f, {1, 1}, seq, {{0, 0, 10, "spawn"}}, {m1, m2});
    CHECK(ok(a1));
    seq = std::get<uint64_t>(a1);

    // Standby: WorldService in standby mode (blocks in Start until takeover) on its own thread.
    WorldService::Config wc;
    wc.opener = [path](std::string& e) -> std::unique_ptr<store::IWorldStore> {
        auto db = persist::Database::Open(path);
        if (!db.ok()) { e = "open"; return nullptr; }
        return std::make_unique<NoWriteStore>(std::move(db.value()));
    };
    wc.proofOpener = [](std::string& e) -> std::unique_ptr<store::IReadyProofPublisher> { e = "not used"; return nullptr; };
    wc.registrationHealth = [] { return world::RegistrationHealth{false, ~0ull}; };
    wc.region = kR;
    wc.node = kSelf;
    wc.ttlMs = 3000;
    wc.renewMs = 1000;
    wc.marginMs = 500;
    wc.standby = true;
    wc.standbyPollMs = 50;
    WorldService::StartResult res;
    std::atomic<bool> done{false};
    std::thread sb([&] { res = WorldService::Start(wc); done = true; });

    // Owner keeps working while renewing: more events, then an HP checkpoint AFTER the last event (no seq advance).
    for (int i = 0; i < 3; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        CHECK(std::holds_alternative<store::Lease>(owner.Renew(f, ownerTtl)));
        m1.version++;
        auto r = owner.Append(f, {2, uint64_t(i)}, seq, {{0, 0, 11, "move"}}, {m1});
        CHECK(ok(r));
        if (ok(r)) seq = std::get<uint64_t>(r);
    }
    CHECK(!done.load());           // still tailing: the owner's lease is valid
    CHECK(g_acquires.load() == 0); // and the standby never tried to take it
    auto hp = owner.CheckpointMonsterHp(f, {{3002, 1, 17}});
    CHECK(std::holds_alternative<uint32_t>(hp) && std::get<uint32_t>(hp) == 1u);
    // Owner dies (no release, no more renews): takeover after its TTL by the DB clock.
    const auto t0 = std::chrono::steady_clock::now();
    sb.join();
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(res.service != nullptr);
    if (!res.service) { std::printf("standby start failed: %s\n", res.message.c_str()); return; }
    CHECK(res.lease.epoch == f.epoch + 1 && res.lease.owner.node == kSelf.node && res.lease.owner.boot == kSelf.boot);
    CHECK(res.snapshot.lease.committedSeq == seq && res.standbyTailedThrough == seq && res.service->CommittedSeq() == seq);
    int32_t hp3002 = -1;
    uint64_t v3001 = 0;
    for (const auto& e : res.snapshot.entities) {
        if (e.entityId == 3002) hp3002 = e.checkpointHp;
        if (e.entityId == 3001) v3001 = e.version;
    }
    CHECK(hp3002 == 17);           // checkpoint written after the last tailed seq is in the authoritative state
    CHECK(v3001 == m1.version);
    CHECK(res.standbyAcquiredMs >= res.standbyExpiryObservedMs && res.standbyReadyMs >= res.standbyAcquiredMs);
    std::printf("[standby e2e] owner_ttl_ms=%u wait_after_last_renew_ms=%lld catchup_ms=%llu\n", ownerTtl, (long long)waited,
                (unsigned long long)(res.standbyReadyMs - res.standbyAcquiredMs));
    // The old owner is fenced out now.
    CHECK(std::get<WErr>(owner.Append(f, {3, 1}, seq, {{0, 0, 11, "late"}}, {})) != WErr::Ok);
    // Serving: writes allowed from here.
    g_writesForbidden = false;
    CHECK(res.service->PostAppend(1, {9, 9}, {{0, 0, 12, "after"}}, {}));
    res.service->Flush();
    auto reps = res.service->DrainReplies();
    CHECK(reps.size() == 1 && reps[0].error == WErr::Ok && reps[0].seq == seq + 1);
    res.service->Stop(true);
}

void ConfigTests()
{
    WorldService::Config wc;
    wc.opener = [](std::string&) -> std::unique_ptr<store::IWorldStore> { return nullptr; };
    wc.region = kR;
    wc.node = kSelf;
    wc.standby = true;  // without registrationHealth / proofOpener: invalid
    auto r = WorldService::Start(wc);
    CHECK(!r.service && r.error == WErr::InvalidInput);
}

} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    FakeTests();
    SafetyTests();
    ConfigTests();
    EndToEnd(argc > 1 ? argv[1] : ".");
    std::printf("region_standby_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
