// Persistent Registry storage acceptance tests, PostgreSQL backend (owner: Claude).
// Env MMO_PG_CONNINFO = libpq conninfo WITHOUT password (password via PGPASSWORD / PGPASSFILE).
// Unset -> exit 77 (CTest SKIP_RETURN_CODE). Each run uses its own schema mmo_rs_<pid>_<ms> and drops only it.
#include "PgRegistryStore.h"
#include "PgWorldStore.h"
#include "registry_store_cases.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#ifdef _WIN32
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <unistd.h>
#define MMO_GETPID getpid
#endif

using namespace mmo;
using namespace mmo::store;
using namespace mmo::services;

// Lock interleavings at the commit boundary (PG only; SQLite serializes whole transactions).
static void LockInterleavings(PgRegistryStore& R, PgWorldStore& W, pg::Conn& raw)
{
    using regtest::Peer;
    using regtest::Reg;
    const uint64_t N = 40;
    const RegionKey K{2, 1, 1};
    CHECK(R.SetPolicy(N, ControlRole::Map, true) == WErr::Ok);
    CHECK(R.IssueAdmission(N, 4001, 400, ControlRole::Map, 0, 60000) == WErr::Ok);
    CHECK(R.Register(Peer(N, 4001, ControlRole::Map), {40, 1}, Reg(ControlRole::Map, 7400)).status == WireStatus::Ok);
    CHECK(regtest::Ok(W.Acquire(K, {N, 4001}, 5000)));
    const Fence f{K, {N, 4001}, 1};

    // (1) An in-flight write holds the region lock first: Register waits for it; the write survives; then revoked.
    CHECK(raw.Run("BEGIN"));
    CHECK(raw.Run("SELECT 1 FROM world_regions WHERE world_id=2 AND map_id=1 AND region_id=1 FOR UPDATE"));
    CHECK(R.IssueAdmission(N, 4002, 401, ControlRole::Map, 1, 60000) == WErr::Ok);
    std::atomic<bool> done{false};
    RegisterNodeResult rr;
    std::thread t([&] { rr = R.Register(Peer(N, 4002, ControlRole::Map), {40, 2}, Reg(ControlRole::Map, 7401)); done = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(!done.load());  // blocked behind the region lock
    CHECK(raw.Run("UPDATE world_regions SET committed_seq=committed_seq WHERE world_id=2 AND map_id=1 AND region_id=1"));
    CHECK(raw.Run("COMMIT"));
    t.join();
    CHECK(rr.status == WireStatus::Ok && rr.registrationEpoch == 2u);
    CHECK(regtest::Err(W.Append(f, {140, 1}, 0, {{0, 0, 1, "late"}}, {})) == WErr::ExpiredLease);

    // (2) Register holds the node lock first: an enforced Acquire by the retiring boot waits, then sees it retired.
    CHECK(R.IssueAdmission(N, 4003, 402, ControlRole::Map, 2, 60000) == WErr::Ok);
    CHECK(raw.Run("BEGIN"));
    CHECK(raw.Run("SELECT 1 FROM registry_nodes WHERE node_id=40 FOR UPDATE"));  // stands in for Register's node lock
    std::atomic<bool> acqDone{false};
    WResult<Lease> acq = WErr::Io;
    std::thread a([&] { acq = W.Acquire(RegionKey{2, 1, 2}, {N, 4002}, 5000); acqDone = true; });
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(!acqDone.load());
    // Retire 4002 inside the locked transaction exactly as Register does (active boot switch).
    CHECK(raw.Run("UPDATE registry_nodes SET active_boot=4003, registration_epoch=3 WHERE node_id=40"));
    CHECK(raw.Run("COMMIT"));
    a.join();
    CHECK(regtest::Err(acq) == WErr::NotOwner);
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        std::printf("SKIP: MMO_PG_CONNINFO not set (PostgreSQL registry tests not run)\n");
        return 77;
    }
    const std::string schema = "mmo_rs_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    std::string err;
    auto admin = pg::Conn::Open(base, err);
    if (!admin) { std::printf("FAIL: cannot connect: %s\n", err.c_str()); return 1; }
    if (!admin->Run("CREATE SCHEMA " + schema)) { std::printf("FAIL: create schema: %s\n", admin->LastError().c_str()); return 1; }
    const std::string conninfo = std::string(base) + " options='-csearch_path=" + schema + "'";
    {
        registry::RegistryOptions opt;
        opt.heartbeatFreshMs = regtest::kHeartbeatFreshMs;
        auto RA = PgRegistryStore::Open(conninfo, err, opt);
        auto RB = RA ? PgRegistryStore::Open(conninfo, err, opt) : nullptr;
        auto WA = RB ? PgWorldStore::Open(conninfo, err) : nullptr;
        auto WB = WA ? PgWorldStore::Open(conninfo, err) : nullptr;
        auto raw = WB ? pg::Conn::Open(conninfo, err) : nullptr;
        if (!raw) { std::printf("FAIL: open stores: %s\n", err.c_str()); ++regtest::g_fail; }
        else {
            WA->SetRequireRegistration(true);
            WB->SetRequireRegistration(true);
            pg::Conn& c = *raw;
            regtest::Sql sql;
            sql.exec = [&c](const std::string& q) { return c.Run(q); };
            sql.scalar = [&c](const std::string& q) -> int64_t {
                auto r = c.Exec(q);
                return (r.Ok() && r.Rows() > 0 && !r.IsNull(0, 0)) ? r.I(0, 0) : -1;
            };
            // Same expression as PgRegistryStore.cpp kNow (the PG store's authority clock).
            sql.nowMs = [&sql] { return sql.scalar("SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint"); };
            CHECK(sql.scalar("SELECT version FROM mmo_schema_version") == 15);
            regtest::RunCases(*RA, *RB, *WA, *WB, sql);
            LockInterleavings(*RA, *WA, c);
        }
    }
    {   // reopen: new connection + new store instance
        auto R = PgRegistryStore::Open(conninfo, err);
        CHECK(R != nullptr);
        if (R) regtest::RunReopenCases(*R);
    }
    admin->Run("DROP SCHEMA " + schema + " CASCADE");
    std::printf("pg_registry_store_tests: %d passed, %d failed\n", regtest::g_pass, regtest::g_fail);
    return regtest::g_fail == 0 ? 0 : 1;
}
