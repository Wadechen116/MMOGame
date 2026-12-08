// Actual PostgreSQL final-write wait regressions. Never terminate a backend or daemon.
// MMO_PG_CONNINFO unset => 77; configured setup/injection/cleanup failure => 1.
#include "PgRegistryStore.h"
#include "PgWorldStore.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace mmo;
using namespace mmo::store;
using namespace mmo::services;
using pg::Param;
using Clock = std::chrono::steady_clock;

namespace {
std::atomic<int> checks{0};
void Check(bool ok, const char* expression, int line)
{
    if (!ok) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
    ++checks;
}
#define REQUIRE(c) Check(bool(c), #c, __LINE__)

int64_t Scalar(pg::Conn& c, const std::string& sql, const std::vector<Param>& params = {})
{
    auto r = c.Exec(sql, params);
    REQUIRE(r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0));
    return r.I(0, 0);
}
template<class Predicate> bool Until(Predicate predicate, int ms)
{
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    } while (Clock::now() < end);
    return false;
}
std::unique_ptr<PgRegistryStore> OpenRegistry(const std::string& url)
{
    std::string error;
    auto out = PgRegistryStore::Open(url, error);
    REQUIRE(out != nullptr); // Never include libpq diagnostics or supplied conninfo.
    return out;
}
struct Join {
    std::thread& worker;
    ~Join() { if (worker.joinable()) worker.join(); }
};

struct Fixture {
    std::unique_ptr<PgRegistryStore> registry;
    std::unique_ptr<PgWorldStore> world;
    RegionKey region;
    AuthenticatedPeer peer;
    Fence fence;
    explicit Fixture(const std::string& url, uint64_t id)
        : registry(OpenRegistry(url)), region{71, 1, id},
          peer{710 + id, 7100 + id, ControlRole::Map}, fence{region, {peer.node, peer.boot}, 1}
    {
        std::string error;
        world = PgWorldStore::Open(url, error);
        REQUIRE(world != nullptr);
        REQUIRE(registry->SetPolicy(peer.node, peer.role, true) == WErr::Ok);
        REQUIRE(registry->IssueAdmission(peer.node, peer.boot, 71000 + id, peer.role, 0, 60000) == WErr::Ok);
        RegisterNode reg;
        reg.role = peer.role; reg.capacity = 100;
        reg.endpoint.family = 4; reg.endpoint.port = 7100;
        reg.endpoint.address = {127, 0, 0, 1};
        auto registered = registry->Register(peer, {id, 1}, reg);
        REQUIRE(registered.status == WireStatus::Ok && registered.registrationEpoch == 1);
        Heartbeat heartbeat;
        heartbeat.registrationEpoch = 1; heartbeat.counter = 1; heartbeat.ready = true;
        REQUIRE(registry->Heartbeat(peer, {id, 2}, heartbeat).status == WireStatus::Ok);
        world->SetRequireRegistration(true);
        auto lease = world->Acquire(region, fence.owner, 30000);
        REQUIRE(std::holds_alternative<Lease>(lease));
        REQUIRE(registry->PublishReadyProof(fence, 1, 0, 30000) == WErr::Ok);
    }
    pg::Conn& Controller() { return registry->Connection(); }
    void ShortenLease()
    {
        auto r = Controller().Exec("UPDATE world_regions SET lease_expires_ms="
            "(extract(epoch from clock_timestamp())*1000)::bigint+2500"
            " WHERE world_id=71 AND map_id=1 AND region_id=$1", {Param::I(int64_t(region.region))});
        REQUIRE(r.Ok() && r.Affected() == 1);
    }
    void AwaitExpiry()
    {
        REQUIRE(Until([&] {
            return Scalar(Controller(), "SELECT ((extract(epoch from clock_timestamp())*1000)::bigint"
                " >= lease_expires_ms+25)::int FROM world_regions"
                " WHERE world_id=71 AND map_id=1 AND region_id=$1", {Param::I(int64_t(region.region))}) == 1;
        }, 6000));
    }
    void ObserveWait(int pid, const char* queryPrefix)
    {
        const auto controllerPid = Scalar(Controller(), "SELECT pg_backend_pid()");
        REQUIRE(Until([&] {
            // pg_stat_activity may otherwise retain its first snapshot inside our held transaction.
            REQUIRE(Controller().Run("SELECT pg_stat_clear_snapshot()"));
            return Scalar(Controller(), "SELECT count(*) FROM pg_stat_activity WHERE pid=$1"
                " AND wait_event_type='Lock' AND state='active' AND query LIKE $2"
                " AND $3=ANY(pg_blocking_pids(pid))",
                {Param::I(pid), Param::T(std::string(queryPrefix) + "%"), Param::I(controllerPid)}) == 1;
        }, 1800));
    }
};

void ProofWait(const std::string& url, uint64_t id, bool expireLease)
{
    Fixture f(url, id);
    const auto originalProofExpiry = Scalar(f.Controller(), "SELECT expires_db_ms FROM region_ready_proof"
        " WHERE world_id=71 AND map_id=1 AND region_id=$1", {Param::I(int64_t(id))});
    std::atomic<int> pid{0};
    std::atomic<bool> go{false};
    WErr result = WErr::Io;
    std::exception_ptr workerError;
    std::thread worker([&] {
        try {
            auto own = OpenRegistry(url);
            pid.store(int(Scalar(own->Connection(), "SELECT pg_backend_pid()")));
            REQUIRE(Until([&] { return go.load(); }, 10000));
            result = own->PublishReadyProof(f.fence, 1, 0, 1000);
        } catch (...) { workerError = std::current_exception(); if (!pid.load()) pid.store(-1); }
    });
    Join join{worker}; // Declared before controller Tx: rollback ALWAYS precedes join on failure.
    REQUIRE(Until([&] { return pid.load() != 0; }, 10000));
    REQUIRE(pid.load() > 0);
    if (expireLease) f.ShortenLease();
    {
        pg::Tx held(f.Controller());
        REQUIRE(held.begun());
        REQUIRE(Scalar(f.Controller(), "SELECT owner_epoch FROM region_ready_proof"
            " WHERE world_id=71 AND map_id=1 AND region_id=$1 FOR UPDATE", {Param::I(int64_t(id))}) == 1);
        go.store(true);
        f.ObserveWait(pid.load(), "INSERT INTO region_ready_proof");
        if (expireLease) f.AwaitExpiry();
        else {
            // The blocked INSERT proves the publisher already computed its 1000ms proof expiry.
            // Wait a further 1100ms of observed DB time while the 30s region lease remains live.
            const auto afterWait = Scalar(f.Controller(), "SELECT (extract(epoch from clock_timestamp())*1000)::bigint") + 1100;
            REQUIRE(Until([&] {
                return Scalar(f.Controller(), "SELECT (extract(epoch from clock_timestamp())*1000)::bigint") >= afterWait;
            }, 3000));
        }
        REQUIRE(held.Commit());
    }
    worker.join();
    if (workerError) std::rethrow_exception(workerError);
    REQUIRE(result == WErr::ExpiredLease);
    // Refusal must roll back the attempted proof overwrite, retaining its original expiry.
    REQUIRE(Scalar(f.Controller(), "SELECT expires_db_ms FROM region_ready_proof"
        " WHERE world_id=71 AND map_id=1 AND region_id=$1", {Param::I(int64_t(id))}) == originalProofExpiry);
    if (!expireLease) REQUIRE(Scalar(f.Controller(), "SELECT (lease_expires_ms>"
        "(extract(epoch from clock_timestamp())*1000)::bigint)::int FROM world_regions"
        " WHERE world_id=71 AND map_id=1 AND region_id=$1", {Param::I(int64_t(id))}) == 1);
}
void ProofRowWait(const std::string& url) { ProofWait(url, 1, true); }
void ProofTtlWait(const std::string& url) { ProofWait(url, 3, false); }

void ResolveLogWait(const std::string& url)
{
    Fixture f(url, 2);
    const ResolveRegion request{{f.region.world, f.region.map, f.region.region}};
    REQUIRE(f.registry->Resolve(f.peer, {2, 3}, 1, request).status == WireStatus::Ok);
    std::atomic<int> pid{0};
    std::atomic<bool> go{false};
    ResolveRegionResult result;
    std::exception_ptr workerError;
    std::thread worker([&] {
        try {
            auto own = OpenRegistry(url);
            pid.store(int(Scalar(own->Connection(), "SELECT pg_backend_pid()")));
            REQUIRE(Until([&] { return go.load(); }, 10000));
            result = own->Resolve(f.peer, {2, 4}, 1, request);
        } catch (...) { workerError = std::current_exception(); if (!pid.load()) pid.store(-1); }
    });
    Join join{worker};
    REQUIRE(Until([&] { return pid.load() != 0; }, 10000));
    REQUIRE(pid.load() > 0);
    f.ShortenLease();
    {
        pg::Tx held(f.Controller());
        REQUIRE(held.begun());
        // This uncommitted test-only insert is invisible to ReadLog, but reserves the unique key.
        // No node/region/proof lock is held by the controller. Rollback later permits the waiter INSERT.
        REQUIRE(f.Controller().Run("INSERT INTO registry_request_log(request_hi,request_lo,node_id,boot_id,role,"
            "message_type,request_payload,wire_status,response_payload) VALUES(2,4,712,7102,3,1,''::bytea,0,''::bytea)"));
        go.store(true);
        f.ObserveWait(pid.load(), "INSERT INTO registry_request_log");
        f.AwaitExpiry();
    } // Deliberate ROLLBACK, not COMMIT / unique violation.
    worker.join();
    if (workerError) std::rethrow_exception(workerError);
    REQUIRE(result.status == WireStatus::RetryLater);
    REQUIRE(!result.endpoint && !result.ownerNode && !result.leaseRemainingMs && !result.proofRemainingMs);
    REQUIRE(f.registry->Resolve(f.peer, {2, 4}, 1, request).status == WireStatus::RetryLater);
}

std::string Configuration()
{
#ifdef _WIN32
    char* value = nullptr;
    size_t length = 0;
    if (_dupenv_s(&value, &length, "MMO_PG_CONNINFO") != 0) throw std::runtime_error("test configuration unavailable");
    const std::string out = value ? value : "";
    std::free(value);
    return out;
#else
    const char* value = std::getenv("MMO_PG_CONNINFO");
    return value ? value : "";
#endif
}
} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    int failures = 0;
    std::unique_ptr<pg::Conn> admin;
    std::string schema;
    bool created = false;
    try {
        const std::string base = Configuration();
        if (base.empty()) { std::puts("SKIP: MMO_PG_CONNINFO not set"); return 77; }
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
#ifdef _WIN32
        const int pid = _getpid();
#else
        const int pid = int(getpid());
#endif
        schema = "codex_reg_adv_" + std::to_string(pid) + "_" + std::to_string(stamp) + "_" + std::to_string(std::random_device{}());
        std::string error;
        admin = pg::Conn::Open(base + " connect_timeout=5 options='-cstatement_timeout=12000 -clock_timeout=10000'", error);
        REQUIRE(admin != nullptr);
        REQUIRE(admin->Run("CREATE SCHEMA " + schema)); created = true;
        const std::string url = base + " connect_timeout=5 options='-csearch_path=" + schema +
            " -cstatement_timeout=12000 -clock_timeout=10000'";
        for (const auto& test : {std::make_pair("proof-row wait past lease expiry", ProofRowWait),
                                std::make_pair("proof-row wait past proof TTL with live lease", ProofTtlWait),
                                std::make_pair("Resolve dedup insert wait past lease expiry", ResolveLogWait)}) {
            try { test.second(url); std::printf("PASS: %s\n", test.first); }
            catch (const std::exception& e) { ++failures; std::printf("FAIL: %s: %s\n", test.first, e.what()); }
            catch (...) { ++failures; std::printf("FAIL: %s: unexpected exception\n", test.first); }
        }
    } catch (const std::exception& e) { ++failures; std::printf("FAIL: setup: %s\n", e.what()); }
    catch (...) { ++failures; std::puts("FAIL: setup: unexpected exception"); }
    if (created) {
        if (!admin || !admin->Run("DROP SCHEMA " + schema + " CASCADE")) {
            ++failures; std::puts("FAIL: own schema cleanup");
        } else {
            try {
                REQUIRE(Scalar(*admin, "SELECT count(*) FROM pg_namespace WHERE nspname=$1", {Param::T(schema)}) == 0);
                std::puts("PASS: own schema cleanup");
            } catch (...) { ++failures; std::puts("FAIL: own schema cleanup verification"); }
        }
    }
    std::printf("pg_registry_adversarial_tests: %d checks, %d failed cases\n", checks.load(), failures);
    return failures ? 1 : 0;
}
