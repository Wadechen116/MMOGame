// RegistrationGate (startup registration + heartbeat fail-stop) with an in-process fake registrar (owner: Claude).
// Usage: registration_gate_tests <scratch dir>
#include "Backends.h"
#include "RegistryStore.h"
#include "WorldService.h"
#include "RegistrationGate.h"
#include "Platform.h"
#include "GatewayFlags.h"
#include "CharacterLease.h"
#include "PersistenceService.h"

#include "sqlite3.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <vector>
#include <cstdio>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

using namespace mmo;
using namespace mmo::core;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

namespace {

struct FakeRegistrar : IMapRegistrar {
    std::mutex mu;
    std::deque<RegStatus> registerScript;  // empty -> `registerDefault`
    RegStatus registerDefault = RegStatus::RetryLater;
    bool throwOnRegister = false;
    std::atomic<int> hbStatus{int(RegStatus::Ok)};
    std::atomic<int> registerCalls{0}, heartbeatCalls{0};
    uint64_t lastNode = 0, lastBoot = 0;
    RegistrarEndpoint lastEp;
    uint32_t lastCapacity = 0;
    uint64_t okEpoch = 3;
    std::function<void()> onRegister;
    std::optional<uint64_t> reference;
    std::deque<uint32_t> budgets;
    RegResult RegisterWithBudget(uint64_t node, uint64_t boot, const RegistrarEndpoint& ep,
                                 uint32_t capacity, uint32_t remainingMs) override
    {
        budgets.push_back(remainingMs);
        if (onRegister) onRegister();
        auto result = Register(node, boot, ep, capacity);
        result.freshnessReferenceMs = reference;
        return result;
    }
    RegResult Register(uint64_t node, uint64_t boot, const RegistrarEndpoint& ep, uint32_t capacity) override
    {
        std::lock_guard<std::mutex> lk(mu);
        ++registerCalls;
        lastNode = node; lastBoot = boot; lastEp = ep; lastCapacity = capacity;
        if (throwOnRegister) throw std::runtime_error("connection refused");
        RegStatus s = registerDefault;
        if (!registerScript.empty()) { s = registerScript.front(); registerScript.pop_front(); }
        return {s, "fake", s == RegStatus::Ok ? okEpoch : 0};
    }
    RegResult Heartbeat() override { ++heartbeatCalls; return {RegStatus(hbStatus.load()), "fake hb"}; }
};

struct FakeClock {
    uint64_t now = 1000;
    int sleeps = 0;
    GateClock Get()
    {
        GateClock c;
        c.nowMs = [this] { return now; };
        c.sleepMs = [this](uint32_t ms) { now += ms; ++sleeps; };
        return c;
    }
};

StartupParams Params(uint64_t boot)
{
    StartupParams p;
    p.node = 7;
    p.bootId = boot;
    p.advertised = {"10.0.0.5", 7001};
    p.capacity = 500;
    p.waitMs = 3000;
    p.retryDelayMs = 500;
    return p;
}

} // namespace

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";

    // ---- advertise IP validation
    CHECK(UsableAdvertiseIp("10.0.0.5"));
    CHECK(UsableAdvertiseIp("2001:db8::1"));
    CHECK(UsableAdvertiseIp("fe80:0:0:0:0:0:0:1"));
    CHECK(!UsableAdvertiseIp(""));
    CHECK(!UsableAdvertiseIp("0.0.0.0"));
    CHECK(!UsableAdvertiseIp("::"));
    CHECK(!UsableAdvertiseIp("0:0:0:0:0:0:0:0"));
    CHECK(!UsableAdvertiseIp("localhost"));
    CHECK(!UsableAdvertiseIp("10.0.0"));
    CHECK(!UsableAdvertiseIp("10.0.0.256"));
    CHECK(!UsableAdvertiseIp("1::2::3"));
    CHECK(!UsableAdvertiseIp("010.0.0.1"));

    // ---- standalone: no registrar -> enforcement OFF, random or given boot
    {
        FakeClock fc;
        auto s = RegisterAtStartup(nullptr, Params(0), fc.Get());
        CHECK(s.exitCode == 0 && !s.registered && s.boot != 0 && !s.storeOptions.requireRegistration);
        auto s2 = RegisterAtStartup(nullptr, Params(55), fc.Get());
        CHECK(s2.exitCode == 0 && s2.boot == 55);
    }
    // ---- registrar without boot id / with a bad endpoint -> exit 2, Register never called
    {
        FakeRegistrar f;
        FakeClock fc;
        CHECK(RegisterAtStartup(&f, Params(0), fc.Get()).exitCode == kExitBadArguments);
        auto p = Params(9);
        p.advertised.ip = "0.0.0.0";
        CHECK(RegisterAtStartup(&f, p, fc.Get()).exitCode == kExitBadArguments);
        p = Params(9);
        p.advertised.port = 0;
        CHECK(RegisterAtStartup(&f, p, fc.Get()).exitCode == kExitBadArguments);
        CHECK(RegisterAtStartup(&f, Params(0x8000000000000000ULL), fc.Get()).exitCode == kExitBadArguments);
        CHECK(f.registerCalls == 0);
    }
    // ---- refused -> exit 4 at once
    {
        FakeRegistrar f;
        f.registerDefault = RegStatus::Refused;
        FakeClock fc;
        auto s = RegisterAtStartup(&f, Params(9), fc.Get());
        CHECK(s.exitCode == kExitRegistrationRefused && s.attempts == 1 && !s.storeOptions.requireRegistration);
    }
    // ---- unreachable (RetryLater / transport exception) -> exit 5 after the deadline, bounded attempts
    {
        FakeRegistrar f;
        FakeClock fc;
        auto s = RegisterAtStartup(&f, Params(9), fc.Get());
        CHECK(s.exitCode == kExitRegistryUnreachable);
        CHECK(fc.now - 1000 == 3000);       // stopped exactly at the deadline
        CHECK(s.attempts == 6);             // t=0,500,...,2500; no call at an expired deadline
        CHECK(f.budgets.front() == 3000 && f.budgets.back() == 500);
        FakeRegistrar t;
        t.throwOnRegister = true;
        FakeClock fc2;
        auto s2 = RegisterAtStartup(&t, Params(9), fc2.Get());
        CHECK(s2.exitCode == kExitRegistryUnreachable && s2.detail.find("transport") != std::string::npos);
    }
    // ---- RPC receives remaining total budget; an Ok at/after deadline cannot open stores.
    {
        for (uint64_t duration : {uint64_t(3000), uint64_t(3001)}) {
            FakeRegistrar f; FakeClock clock;
            f.registerDefault = RegStatus::Ok;
            f.onRegister = [&] { clock.now += duration; };
            const auto result = RegisterAtStartup(&f, Params(9), clock.Get());
            CHECK(result.exitCode == kExitRegistryUnreachable && !result.registered && !result.storeOptions.requireRegistration);
            CHECK(f.budgets.size() == 1 && f.budgets.front() == 3000);
        }
        FakeRegistrar f; FakeClock clock;
        f.registerScript = {RegStatus::RetryLater, RegStatus::Ok};
        f.onRegister = [&] { clock.now += 100; };
        const auto result = RegisterAtStartup(&f, Params(9), clock.Get());
        CHECK(result.registered && result.freshnessReferenceMs == 1600);
        CHECK(f.budgets.size() == 2 && f.budgets[0] == 3000 && f.budgets[1] == 2400);
        FakeRegistrar future; FakeClock clock2;
        future.registerDefault = RegStatus::Ok; future.reference = 1001;
        CHECK(RegisterAtStartup(&future, Params(9), clock2.Get()).exitCode == kExitRegistrationRefused);
        FakeRegistrar replay; replay.registerDefault = RegStatus::Ok; replay.reference = 900;
        CHECK(RegisterAtStartup(&replay, Params(9), clock2.Get()).freshnessReferenceMs == 900);
        auto zero = Params(9); zero.waitMs = 0;
        CHECK(RegisterAtStartup(&f, zero, clock2.Get()).exitCode == kExitRegistryUnreachable);
    }
    // ---- retry then Ok -> proceed with enforcement ON; openers built from it enforce in BOTH stores
    {
        FakeRegistrar f;
        f.registerScript = {RegStatus::RetryLater, RegStatus::RetryLater, RegStatus::Ok};
        FakeClock fc;
        auto s = RegisterAtStartup(&f, Params(9), fc.Get());
        CHECK(s.exitCode == 0 && s.registered && s.boot == 9 && s.attempts == 3 && s.storeOptions.requireRegistration &&
              s.registrationEpoch == 3);
        CHECK(f.lastNode == 7 && f.lastBoot == 9 && f.lastEp.ip == "10.0.0.5" && f.lastEp.port == 7001 && f.lastCapacity == 500);

        const std::string path = dir + "/registration_gate_test.db";
        for (const char* x : {"", "-wal", "-shm"}) std::remove((path + x).c_str());
        const BackendOpeners on = MakeBackendOpeners(path, 1000, s.storeOptions);
        const BackendOpeners off = MakeBackendOpeners(path, 1000, store::StoreOptions{});
        std::string err;
        auto g = on.game(err);
        auto w = on.world(err);
        auto goff = off.game(err);
        auto woff = off.world(err);
        CHECK(g && w && goff && woff);
        if (g && w && goff && woff) {
            auto a = g->CreateAccount("gateacct", "secret1");
            CHECK(a.ok());
            auto c = a.ok() ? g->CreateCharacter(a.value(), "GateA", 0) : persist::Result<persist::CharacterId>(persist::Error::Io);
            CHECK(c.ok());
            if (c.ok()) {
                // node 7 is not registered in this database: the captured option reached both stores
                CHECK(g->AcquireCharacterLease(c.value(), {7, 9}, 5000).error() == persist::Error::Unregistered);
                CHECK(std::get<store::WErr>(w->Acquire(store::RegionKey{1, 1, 1}, {7, 9}, 5000)) == store::WErr::NotOwner);
                CHECK(goff->AcquireCharacterLease(c.value(), {7, 9}, 5000).ok());
                CHECK(std::holds_alternative<store::Lease>(woff->Acquire(store::RegionKey{1, 1, 1}, {7, 9}, 5000)));
            }
        }
    }
    // ---- select-or-create on an unregistered node (enforcing store): refused BEFORE any characters row is written,
    // and the client-facing message says so (regression: the row used to be created, then the lease refused)
    {
        const std::string path = dir + "/registration_create_test.db";
        for (const char* x : {"", "-wal", "-shm"}) std::remove((path + x).c_str());
        store::StoreOptions on;
        on.requireRegistration = true;
        persist::PersistenceService::Config pc;
        pc.dbPath = path;
        pc.kdfIterations = 1000;
        pc.maxInflight = 64;
        pc.saveReserve = 32;
        pc.opener = MakeBackendOpeners(path, 1000, on).game;
        pc.node = store::NodeIdentity{7, 9};  // no registry row for node 7
        pc.characterLeaseTtlMs = 5000;
        auto st = persist::PersistenceService::Start(pc);
        CHECK(st.ok());
        if (st.ok()) {
            persist::PersistenceService& S = *st.value();
            auto next = [&](persist::Reply::Kind k) {
                for (int i = 0; i < 300; i++) {
                    S.Flush();
                    for (auto& r : S.DrainReplies())
                        if (r.kind == k) return r;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                persist::Reply none;
                none.error = persist::Error::Io;
                return none;
            };
            CHECK(S.PostRegister(1, "gatecreate", "secret1"));
            const persist::Reply reg = next(persist::Reply::Kind::Register);
            CHECK(reg.error == persist::Error::Ok);
            CHECK(S.PostSelectOrCreate(2, reg.account, "GateNew", 1));
            const persist::Reply sel = next(persist::Reply::Kind::SelectOrCreate);
            CHECK(sel.error == persist::Error::Unregistered && !sel.created && sel.leaseEpoch == 0);
            CHECK(std::string(SelectErrorMessage(sel.error)) == "Server is not registered, try again later");
        }
        st = persist::Result<std::unique_ptr<persist::PersistenceService>>(persist::Error::Io);  // stop the worker
        sqlite3* db = nullptr;
        int64_t rows = -1;
        if (sqlite3_open(path.c_str(), &db) == SQLITE_OK) {
            sqlite3_stmt* q = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM characters", -1, &q, nullptr) == SQLITE_OK && sqlite3_step(q) == SQLITE_ROW)
                rows = sqlite3_column_int64(q, 0);
            sqlite3_finalize(q);
        }
        sqlite3_close(db);
        CHECK(rows == 0);
    }
    // ---- Ok without a registration epoch is not a usable registration
    {
        FakeRegistrar f;
        f.registerDefault = RegStatus::Ok;
        f.okEpoch = 0;
        FakeClock fc;
        CHECK(RegisterAtStartup(&f, Params(9), fc.Get()).exitCode == kExitRegistrationRefused);
    }
    // ---- ready proof through the DAL (path A) on a registered node: none until posted; Ok; stale epoch refused
    {
        const std::string path = dir + "/registration_proof_test.db";
        for (const char* x : {"", "-wal", "-shm"}) std::remove((path + x).c_str());
        auto db = persist::Database::Open(path);
        CHECK(db.ok());
        if (db.ok()) {
            using services::ControlRole;
            store::RegistryStore R(*db.value(), mmo::persist::kRawHandleForTest);
            const uint64_t N = 70, B = 7001;
            CHECK(R.SetPolicy(N, ControlRole::Map, true) == store::WErr::Ok);
            CHECK(R.IssueAdmission(N, B, 700, ControlRole::Map, 0, 60000) == store::WErr::Ok);
            services::RegisterNode m;
            m.role = ControlRole::Map;
            m.endpoint.family = 4;
            m.endpoint.port = 7700;
            m.endpoint.address = {10, 0, 0, 7};
            m.capacity = 10;
            auto rr = R.Register(services::AuthenticatedPeer{N, B, ControlRole::Map}, {70, 1}, m);
            CHECK(rr.status == services::WireStatus::Ok && rr.registrationEpoch);
            const uint64_t epoch = rr.registrationEpoch ? *rr.registrationEpoch : 0;
            store::StoreOptions on;
            on.requireRegistration = true;
            const BackendOpeners o = MakeBackendOpeners(path, 1000, on);
            WorldService::Config wc;
            wc.opener = o.world;
            wc.proofOpener = o.proof;
            wc.region = store::RegionKey{1, 3, 1};
            wc.node = {N, B};
            wc.ttlMs = 5000;
            wc.renewMs = 1000;
            wc.marginMs = 1000;
            auto st = WorldService::Start(wc);
            CHECK(st.service != nullptr);
            auto proofs = [&] {
                sqlite3_stmt* q = nullptr;
                int64_t v = -1;
                if (sqlite3_prepare_v2(db.value()->Handle(), "SELECT COUNT(*) FROM region_ready_proof WHERE owner_node=70", -1, &q, nullptr) == SQLITE_OK &&
                    sqlite3_step(q) == SQLITE_ROW) v = sqlite3_column_int64(q, 0);
                sqlite3_finalize(q);
                return v;
            };
            if (st.service) {
                auto& svc = *st.service;
                CHECK(proofs() == 0 && !svc.ProofPublished());  // recovery done, nothing published yet
                CHECK(svc.PostReadyProof(epoch, svc.CommittedSeq()));
                svc.Flush();
                auto reps = svc.DrainReplies();
                CHECK(reps.size() == 1 && reps[0].kind == WorldService::Reply::Kind::Proof && reps[0].error == store::WErr::Ok);
                CHECK(proofs() == 1 && svc.ProofPublished() && !svc.ProofRefused());
                svc.RenewNow();  // re-published with the renewed lease
                svc.Flush();
                CHECK(!svc.ProofRefused() && proofs() == 1);
                CHECK(svc.PostReadyProof(epoch + 1, svc.CommittedSeq()));  // stale registration epoch
                svc.Flush();
                reps = svc.DrainReplies();
                CHECK(reps.size() == 1 && reps[0].error == store::WErr::StaleEpoch);
                CHECK(svc.ProofRefused());
                svc.Stop(true);
            }
        }
    }
    // ---- heartbeat decision
    CHECK(DecideHeartbeat(RegStatus::Ok, 100000, 108999, 9000) == HeartbeatVerdict::Healthy);
    CHECK(DecideHeartbeat(RegStatus::Ok, 100000, 109000, 9000) == HeartbeatVerdict::FailStop);
    CHECK(DecideHeartbeat(RegStatus::Ok, 100001, 100000, 9000) == HeartbeatVerdict::FailStop);
    CHECK(DecideHeartbeat(RegStatus::Refused, 100000, 100000, 9000) == HeartbeatVerdict::FailStop);
    CHECK(DecideHeartbeat(RegStatus::RetryLater, 100000, 108999, 9000) == HeartbeatVerdict::Degraded);
    CHECK(DecideHeartbeat(RegStatus::RetryLater, 100000, 109000, 9000) == HeartbeatVerdict::FailStop);
    // ---- heartbeat worker: Refused -> fail-stop
    {
        auto f = std::make_shared<FakeRegistrar>();
        auto hb = RegistrationHeartbeat::Start({f, 20, 5000});
        CHECK(hb != nullptr);
        std::string why;
        // R-26: bounded wait for the first call (was a fixed 100 ms, missed under CPU stress); 5 s failAfter
        // keeps the worker healthy for the whole wait.
        for (int i = 0; i < 2000 && f->heartbeatCalls == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(!hb->ShouldFailStop(why) && f->heartbeatCalls > 0);
        f->hbStatus = int(RegStatus::Refused);
        bool stopped = false;
        for (int i = 0; i < 200 && !stopped; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); stopped = hb->ShouldFailStop(why); }
        CHECK(stopped && why.find("refused") != std::string::npos);
        hb->Stop();
    }
    // ---- gateway ingress flags (main.cpp)
    {
        GatewayFlags g;
        CHECK(ValidateGatewayFlags(g, false).empty());  // no gateway flag: nothing required
        CHECK(AddGatewayPeer(g, "3@300") && AddGatewayPeer(g, "4@400") && g.peers.size() == 2);
        CHECK(g.peers[0].first == 3 && g.peers[0].second == 300);
        CHECK(!AddGatewayPeer(g, "3@300"));  // duplicate
        CHECK(!AddGatewayPeer(g, "3@301"));  // same node, other boot: one pin per node (network rule)
        CHECK(AddGatewayPeer(g, "18446744073709551615@1") && g.peers.back().first == 18446744073709551615ull);
        for (const char* bad : {"", "@", "3", "3@", "@300", "0@1", "1@0", "-1@2", "+1@2", " 1@2", "1@2 ", "1@@2", "1@2@3",
                                "18446744073709551616@1", "0x1@2", "1:2"})
            CHECK(!AddGatewayPeer(g, bad));
        CHECK(g.peers.size() == 3);
        g.any = true;
        CHECK(!ValidateGatewayFlags(g, true).empty());  // ca/cert/key missing
        g.caFile = "ca"; g.certificateFile = "cert";
        CHECK(!ValidateGatewayFlags(g, true).empty());  // key missing
        g.privateKeyFile = "key";
        CHECK(ValidateGatewayFlags(g, true).empty());
        CHECK(!ValidateGatewayFlags(g, false).empty());  // not registered
        GatewayFlags noPeer = g;
        noPeer.peers.clear();
        CHECK(!ValidateGatewayFlags(noPeer, true).empty());
    }
    // ---- authority health: cutoff converted to the platform domain (initial reference + failAfterMs), Refused -> failed
    CHECK(RegistrationHeartbeat::ToPlatformDeadline(10000, 500, 9000) == 1500);
    CHECK(RegistrationHeartbeat::ToPlatformDeadline(10000, 500, 10000) == 500);
    CHECK(RegistrationHeartbeat::ToPlatformDeadline(10000, 500, 12000) == 500);
    {
        auto f = std::make_shared<FakeRegistrar>();
        const uint64_t ref = SteadyGateClock().nowMs();
        auto hb = RegistrationHeartbeat::Start({f, 60000, 9000, ref});
        CHECK(hb != nullptr);
        const uint64_t p0 = mmo::platform::NowMs();
        const RegistrationHeartbeat::Health h = hb->GetHealth();
        const uint64_t p1 = mmo::platform::NowMs();
        CHECK(!h.failed && h.deadlineMs <= p1 + 9000 && h.deadlineMs + 50 >= p0 + 9000);
        hb->Stop();
        f->hbStatus = int(RegStatus::Refused);
        auto hb2 = RegistrationHeartbeat::Start({f, 10, 9000});
        bool failed = false;
        for (int i = 0; i < 200 && !failed; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); failed = hb2->GetHealth().failed; }
        CHECK(failed);
        hb2->Stop();
    }
    // ---- heartbeat worker: RetryLater longer than failAfter -> fail-stop; shorter -> still healthy
    {
        auto f = std::make_shared<FakeRegistrar>();
        f->hbStatus = int(RegStatus::RetryLater);
        auto hb = RegistrationHeartbeat::Start({f, 20, 400});
        std::string why;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(!hb->ShouldFailStop(why));
        bool stopped = false;
        for (int i = 0; i < 300 && !stopped; i++) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); stopped = hb->ShouldFailStop(why); }
        CHECK(stopped);
    }
    // ---- RetryLater reconnects promptly, without busy polling; Ok restores normal cadence.
    {
        struct CadenceRegistrar : FakeRegistrar {
            std::mutex timesMutex;
            std::condition_variable changed;
            std::vector<uint64_t> times;
            RegResult Heartbeat() override {
                std::lock_guard<std::mutex> lock(timesMutex);
                times.push_back(SteadyGateClock().nowMs());
                ++heartbeatCalls;
                changed.notify_all();
                return {times.size() == 1 ? RegStatus::RetryLater : RegStatus::Ok, "cadence", 3};
            }
            bool WaitFor(size_t count, uint32_t timeoutMs) {
                std::unique_lock<std::mutex> lock(timesMutex);
                return changed.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return times.size() >= count; });
            }
        };
        auto registrar = std::make_shared<CadenceRegistrar>();
        auto worker = RegistrationHeartbeat::Start({registrar, 300, 2000, std::nullopt, 40});
        CHECK(registrar->WaitFor(1, 1000));
        CHECK(registrar->WaitFor(2, 200)); // old full-normal-interval retry misses this budget
        CHECK(!registrar->WaitFor(3, 180)); // recovered Ok must not keep retrying at 40ms
        CHECK(registrar->WaitFor(3, 1000));
        worker->Stop();
        {
            std::lock_guard<std::mutex> lock(registrar->timesMutex);
            CHECK(registrar->times.size() == 3);
            if (registrar->times.size() >= 3) {
                CHECK(registrar->times[1] - registrar->times[0] >= 30); // positive bounded wait, not a tight loop
                CHECK(registrar->times[1] - registrar->times[0] < 250);
                CHECK(registrar->times[2] - registrar->times[1] >= 280);
            }
        }
        const int count = registrar->heartbeatCalls;
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        CHECK(registrar->heartbeatCalls == count);
    }
    // ---- replayed Ok keeps its original origin; receipt time must not keep the worker alive.
    {
        struct ReplayRegistrar : FakeRegistrar {
            uint64_t origin = SteadyGateClock().nowMs();
            RegResult Heartbeat() override { ++heartbeatCalls; return {RegStatus::Ok, "replayed", 3, origin}; }
        };
        // R-26: a run where the worker was not scheduled before the 100 ms cutoff makes no call at all and says
        // nothing about replay; it is retried (bounded) instead of failing `heartbeatCalls > 0`.
        bool exercised = false;
        for (int attempt = 0; attempt < 10 && !exercised; ++attempt) {
            auto registrar = std::make_shared<ReplayRegistrar>();
            auto heartbeat = RegistrationHeartbeat::Start({registrar, 5, 100, registrar->origin});
            std::this_thread::sleep_for(std::chrono::milliseconds(160));
            std::string reason;
            CHECK(heartbeat->ShouldFailStop(reason));
            if (registrar->heartbeatCalls == 0) continue;
            const int count = registrar->heartbeatCalls;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            CHECK(registrar->heartbeatCalls == count);
            exercised = true;
        }
        CHECK(exercised);
    }
    // ---- missing metadata uses call start, and a blocked successful reply cannot revive sticky fail-stop.
    // R-26: the property needs the worker to be INSIDE its first Heartbeat when the cutoff passes (timings scaled
    // from 70/120/90 ms to 300/400/350 ms so a stall must exceed ~300 ms to void a run). If the
    // OS does not run the worker before the cutoff, the worker correctly latches fail-stop
    // without calling at all (heartbeatCalls == 0, see the stalled-worker check below). That run says nothing
    // about revival, so it is retried (bounded); any run where the call did happen must show exactly one call.
    {
        struct SlowRegistrar : FakeRegistrar {
            RegResult Heartbeat() override {
                ++heartbeatCalls;
                std::this_thread::sleep_for(std::chrono::milliseconds(400));
                return {RegStatus::Ok, "slow compatibility registrar", 3};
            }
        };
        bool polledDone = false, unpolledDone = false;
        for (int attempt = 0; attempt < 10 && !(polledDone && unpolledDone); ++attempt) {
            std::string reason;
            if (!polledDone) {
                auto registrar = std::make_shared<SlowRegistrar>();
                auto heartbeat = RegistrationHeartbeat::Start({registrar, 5, 300});
                std::this_thread::sleep_for(std::chrono::milliseconds(350));  // past the 300 ms cutoff, call still blocked
                CHECK(heartbeat->ShouldFailStop(reason));
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                heartbeat->Stop();  // the call (if any) has returned: the count is final
                CHECK(heartbeat->ShouldFailStop(reason) && registrar->heartbeatCalls <= 1);
                polledDone = registrar->heartbeatCalls == 1;
            }
            if (!unpolledDone) {
                auto unpolled = std::make_shared<SlowRegistrar>();
                auto worker = RegistrationHeartbeat::Start({unpolled, 5, 300});
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                worker->Stop();
                CHECK(worker->ShouldFailStop(reason) && unpolled->heartbeatCalls <= 1);
                unpolledDone = unpolled->heartbeatCalls == 1;
            }
        }
        CHECK(polledDone && unpolledDone);
    }
    // ---- R-26 deterministic stall: a worker whose first wake-up is already past the cutoff (simulated by an
    // initial reference older than failAfterMs) latches fail-stop WITHOUT calling the registrar, and Stop() is
    // bounded. This is the path that made the two tests around it fail / hang under CPU stress.
    {
        auto registrar = std::make_shared<FakeRegistrar>();
        const uint64_t t0 = SteadyGateClock().nowMs();
        auto heartbeat = RegistrationHeartbeat::Start({registrar, 30, 60, t0 - 61});
        bool latched = false;
        for (int i = 0; i < 5000 && !latched; ++i) {  // bounded: <= ~5 s
            latched = heartbeat->GetHealth().failed;
            if (!latched) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto stopStart = SteadyGateClock().nowMs();
        heartbeat->Stop();
        CHECK(latched && registrar->heartbeatCalls == 0);
        CHECK(SteadyGateClock().nowMs() - stopStart < 1000);
    }
    // ---- initial handoff age and future metadata fail closed without receipt-time renewal.
    {
        const uint64_t now = SteadyGateClock().nowMs();
        auto registrar = std::make_shared<FakeRegistrar>();
        auto heartbeat = RegistrationHeartbeat::Start({registrar, 5, 70, now - 100});
        std::string reason;
        CHECK(heartbeat->ShouldFailStop(reason));
        heartbeat->Stop();
        CHECK(registrar->heartbeatCalls == 0);
        struct FutureRegistrar : FakeRegistrar {
            RegResult Heartbeat() override {
                ++heartbeatCalls;
                return {RegStatus::Ok, "invalid future", 3, SteadyGateClock().nowMs() + 10000};
            }
        };
        auto future = std::make_shared<FutureRegistrar>();
        // R-26: failAfterMs is far beyond any scheduler stall, so only the future reference can latch; wait for the
        // first call with a bound (was a fixed 50 ms that a stalled worker missed), then join before judging.
        auto worker = RegistrationHeartbeat::Start({future, 5, 60000});
        for (int i = 0; i < 10000 && future->heartbeatCalls == 0; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        worker->Stop();
        CHECK(worker->ShouldFailStop(reason) && reason.find("invalid") != std::string::npos && future->heartbeatCalls == 1);
    }
    // ---- late Ok: started before the old cutoff, returned after it, main loop never polled -> worker latches
    // fail-stop itself; no future health, freshness not renewed (repro mmogame_late_heartbeat_repro.cpp).
    {
        struct GatedRegistrar : FakeRegistrar {
            std::atomic<bool> entered{false}, release{false}, returned{false};
            RegResult Heartbeat() override {
                const uint64_t started = SteadyGateClock().nowMs();
                ++heartbeatCalls;
                entered = true;
                while (!release.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                returned = true;
                return {RegStatus::Ok, "late ok", 1, started};
            }
        };
        // R-26: the old test waited for `entered` with no bound. A worker stalled past the 60 ms cutoff before its
        // first call latches fail-stop and never enters Heartbeat, so that wait spun forever (766 s ctest hang).
        // Wait with a bound; a run where the worker latched without entering is retried (it does not exercise
        // the late-Ok path). The release gate is always opened so the worker join can never block.
        bool exercised = false;
        for (int attempt = 0; attempt < 10 && !exercised; ++attempt) {
            auto registrar = std::make_shared<GatedRegistrar>();
            // failAfterMs 500 (was 60): the worker must enter its call before the cutoff; 60 ms was missed under load.
            const uint64_t reference = SteadyGateClock().nowMs();
            auto heartbeat = RegistrationHeartbeat::Start({registrar, 30, 500, reference, 5});
            // The old cutoff is taken in the worker's own steady domain. (It was GetHealth().deadlineMs, whose
            // conservative platform conversion moves earlier by any stall between its two clock reads, so under
            // load the gate could open before the real cutoff and the Ok legitimately renewed.)
            const uint64_t oldCutoffSteady = reference + 500;
            bool stalled = false;
            for (int i = 0; i < 10000 && !registrar->entered.load(); ++i) {  // bounded: <= ~10 s
                if (heartbeat->GetHealth().failed) {
                    // The cutoff passed before the worker entered its call (scheduler stall): this run cannot
                    // exercise the late-Ok path. Open the gate first so Stop()'s join can never block, then retry.
                    stalled = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (stalled) {
                registrar->release = true;
                heartbeat->Stop();
                continue;
            }
            CHECK(registrar->entered.load());
            if (!registrar->entered.load()) { registrar->release = true; break; }
            while (SteadyGateClock().nowMs() < oldCutoffSteady + 10) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            registrar->release = true;
            while (!registrar->returned.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            // Sample health with no ShouldFailStop poll: it must never show a live future deadline after the old cutoff.
            bool latched = false, revived = false;
            for (int i = 0; i < 500 && !latched; ++i) {
                const RegistrationHeartbeat::Health s = heartbeat->GetHealth();
                latched = s.failed;
                revived = revived || (!s.failed && s.deadlineMs > mmo::platform::NowMs());
                if (!latched) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            const RegistrationHeartbeat::Health h = heartbeat->GetHealth();
            CHECK(latched && h.failed && !revived);
            CHECK(h.deadlineMs <= mmo::platform::NowMs());
            // GetHealth reports failed from staleness alone, so the worker may not have latched yet: polling now
            // could latch the main thread's "no successful heartbeat" reason first (seen under stress). The worker
            // returns right after latching, so join it, then the reason must be the worker's own cutoff latch.
            heartbeat->Stop();
            std::string reason;
            CHECK(heartbeat->ShouldFailStop(reason) && reason.find("cutoff") != std::string::npos);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            CHECK(heartbeat->GetHealth().failed && registrar->heartbeatCalls == 1);  // sticky, no further calls
            exercised = true;
        }
        CHECK(exercised);
    }
    // ---- invalid config -> no worker
    CHECK(RegistrationHeartbeat::Start({nullptr, 20, 400}) == nullptr);
    CHECK(RegistrationHeartbeat::Start({std::make_shared<FakeRegistrar>(), 20, 400, std::nullopt, 0}) == nullptr);

    std::printf("registration_gate_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
