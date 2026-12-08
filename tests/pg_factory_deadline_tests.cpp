// Factory-imposed PostgreSQL bounds, tested against a real own-schema row lock.
// MMO_PG_CONNINFO unset => 77; configured setup/injection/cleanup failure => 1.
#include "PgRegistryStore.h"
#include "PgWorldStore.h"
#include "StoreFactory.h"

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

std::string Text(pg::Conn& c, const char* sql)
{
    auto r = c.Exec(sql);
    REQUIRE(r.Ok() && r.Rows() == 1 && !r.IsNull(0, 0));
    return r.Text(0, 0);
}

void FactoryDeadline(const std::string& raw, const std::string& app, const std::string& schema)
{
    std::string error, bounded;
    REQUIRE(pg::PrepareBoundedConninfo(raw, bounded, error));
    auto session = pg::Conn::Open(bounded, error);
    REQUIRE(session != nullptr);
    REQUIRE(Text(*session, "SHOW statement_timeout") == "5s");
    REQUIRE(Text(*session, "SHOW lock_timeout") == "3s");
    REQUIRE(Text(*session, "SHOW application_name") == app);
    REQUIRE(Text(*session, "SHOW search_path") == schema);
    REQUIRE(Text(*session, "SELECT current_schema()") == schema);
    std::puts("PASS: bounded session preserves explicit schema/application and applies SQL limits");

    // Server/database/role defaults can legitimately be nonzero. A direct store must preserve the
    // same defaults as a raw connection; only production factories impose the fixed limits.
    auto baseline = pg::Conn::Open(raw, error);
    REQUIRE(baseline != nullptr);
    const auto defaultStatementTimeout = Text(*baseline, "SHOW statement_timeout");
    const auto defaultLockTimeout = Text(*baseline, "SHOW lock_timeout");
    auto registry = OpenRegistry(raw);
    auto& controller = registry->Connection();
    REQUIRE(Text(controller, "SHOW statement_timeout") == defaultStatementTimeout);
    REQUIRE(Text(controller, "SHOW lock_timeout") == defaultLockTimeout);
    // Direct-store behavior is unchanged. Bound THIS controller explicitly, independently of the factory.
    REQUIRE(controller.Run("SET statement_timeout=8000"));
    REQUIRE(controller.Run("SET lock_timeout=7000"));
    REQUIRE(registry->SetPolicy(810, ControlRole::Map, true) == WErr::Ok);
    REQUIRE(registry->IssueAdmission(810, 8100, 81000, ControlRole::Map, 0, 60000) == WErr::Ok);
    RegisterNode reg;
    reg.role = ControlRole::Map; reg.capacity = 100;
    reg.endpoint.family = 4; reg.endpoint.port = 8100;
    reg.endpoint.address = {127, 0, 0, 1};
    REQUIRE(registry->Register({810, 8100, ControlRole::Map}, {810, 1}, reg).status == WireStatus::Ok);
    auto world = PgWorldStore::Open(raw, error);
    REQUIRE(world != nullptr);
    world->SetRequireRegistration(true);
    const Fence fence{{81, 1, 1}, {810, 8100}, 1};
    REQUIRE(std::holds_alternative<Lease>(world->Acquire(fence.region, fence.owner, 30000)));
    REQUIRE(registry->PublishReadyProof(fence, 1, 0, 30000) == WErr::Ok);
    const auto oldExpiry = Scalar(controller, "SELECT expires_db_ms FROM region_ready_proof"
        " WHERE world_id=81 AND map_id=1 AND region_id=1");
    const auto controllerPid = Scalar(controller, "SELECT pg_backend_pid()");
    std::atomic<bool> go{false}, done{false};
    std::exception_ptr workerError;
    WErr result = WErr::Ok;
    int64_t elapsed = 0;
    std::thread worker([&] {
        try {
            REQUIRE(Until([&] { return go.load(); }, 10000));
            // Deliberately no connect/statement/lock timeout in raw. Factory must install them BEFORE Open.
            std::string workerDiagnostic;
            auto publisher = OpenReadyProofPublisher("postgres:" + raw, workerDiagnostic);
            REQUIRE(publisher != nullptr);
            const auto start = Clock::now();
            result = publisher->PublishReadyProof(fence, 1, 0, 20000);
            elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        } catch (...) { workerError = std::current_exception(); }
        done.store(true);
    });
    Join join{worker}; // Controller rollback precedes join if the bound is missing or an assertion fails.
    {
        pg::Tx held(controller);
        REQUIRE(held.begun());
        REQUIRE(Scalar(controller, "SELECT owner_epoch FROM region_ready_proof"
            " WHERE world_id=81 AND map_id=1 AND region_id=1 FOR UPDATE") == 1);
        go.store(true);
        REQUIRE(Until([&] {
            REQUIRE(controller.Run("SELECT pg_stat_clear_snapshot()"));
            return Scalar(controller, "SELECT count(*) FROM pg_stat_activity WHERE application_name=$1"
                " AND pid<>pg_backend_pid() AND state='active' AND wait_event_type='Lock'"
                " AND query LIKE 'INSERT INTO region_ready_proof%' AND $2=ANY(pg_blocking_pids(pid))",
                {Param::T(app), Param::I(controllerPid)}) == 1;
        }, 2500));
        // The lock stays held while waiting for factory-installed lock_timeout to abort the worker.
        REQUIRE(Until([&] { return done.load(); }, 4500));
        REQUIRE(Scalar(controller, "SELECT (lease_expires_ms>"
            "(extract(epoch from clock_timestamp())*1000)::bigint)::int FROM world_regions"
            " WHERE world_id=81 AND map_id=1 AND region_id=1") == 1);
        REQUIRE(held.Commit());
    }
    worker.join();
    if (workerError) std::rethrow_exception(workerError);
    REQUIRE(result == WErr::Io);
    // Distinguishes the 3s lock limit from the 5s statement limit, with scheduling tolerance.
    REQUIRE(elapsed >= 2500 && elapsed < 4500);
    REQUIRE(Scalar(controller, "SELECT expires_db_ms FROM region_ready_proof"
        " WHERE world_id=81 AND map_id=1 AND region_id=1") == oldExpiry);
    auto retry = OpenReadyProofPublisher("postgres:" + raw, error);
    REQUIRE(retry != nullptr);
    REQUIRE(retry->PublishReadyProof(fence, 1, 0, 20000) == WErr::Ok);
    REQUIRE(Scalar(controller, "SELECT expires_db_ms FROM region_ready_proof"
        " WHERE world_id=81 AND map_id=1 AND region_id=1") < oldExpiry);
    std::printf("PASS: proof factory row wait bounded (%lld ms), rollback and unlocked retry\n", static_cast<long long>(elapsed));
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
        schema = "codex_factory_adv_" + std::to_string(pid) + "_" + std::to_string(stamp) + "_" + std::to_string(std::random_device{}());
        std::string error;
        admin = pg::Conn::Open(base + " connect_timeout=5 options='-cstatement_timeout=12000 -clock_timeout=10000'", error);
        REQUIRE(admin != nullptr);
        REQUIRE(admin->Run("CREATE SCHEMA " + schema)); created = true;
        const std::string app = schema + "_worker";
        const std::string raw = base + " options='-csearch_path=" + schema + "' application_name='" + app + "'";
        FactoryDeadline(raw, app, schema);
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
    std::printf("pg_factory_deadline_tests: %d checks, %d failed cases\n", checks.load(), failures);
    return failures ? 1 : 0;
}
