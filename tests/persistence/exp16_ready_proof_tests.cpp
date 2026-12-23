// Schema16 ready-proof contracts: real Registry/World engines and factory publisher, no network listener.
// argv: <sqlite|v15|refuse|legacy-refuse|invalid-enum|roundtrip|reconnect-refuse> <workdir-or-conninfo>
#include "../../Server/Core/Backends.h"
#include "CappedOpen.h"
#include "RegistryStore.h"
#include "WorldStore.h"
#include "sqlite3.h"
#ifdef MMO_HAVE_POSTGRES
#include "PgRegistryStore.h"
#include "PgWorldStore.h"
#endif

#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace mmo;
using namespace mmo::store;
static int checks = 0, failures = 0;
static bool unsupported = false;
static bool Check(bool ok, const char* label)
{
    ++checks;
    if (!ok) { ++failures; std::printf("FAIL ready-proof: %s\n", label); }
    return ok;
}
#define CHECK(c) Check(bool(c), #c)
using Scalar = std::function<int64_t(const std::string&)>;
static const RegionKey region{71, 17, 1};
static constexpr uint64_t node = 71001, boot = 71002;

static std::vector<int64_t> Proof(const Scalar& scalar)
{
    std::vector<int64_t> out;
    for (const auto* column : {"owner_node", "owner_boot", "owner_epoch", "registration_epoch", "replayed_through", "expires_db_ms"})
        out.push_back(scalar(std::string("SELECT ")+column+" FROM region_ready_proof WHERE world_id=71 AND map_id=17 AND region_id=1"));
    return out;
}

static bool Exercise(registry::RegistryEngine& registry, IWorldStore& world, IReadyProofPublisher& publisher, const Scalar& scalar)
{
    using namespace services;
    const AuthenticatedPeer peer{node, boot, ControlRole::Map};
    CHECK(registry.SetPolicy(node, ControlRole::Map, true) == WErr::Ok);
    CHECK(registry.IssueAdmission(node, boot, 71009, ControlRole::Map, 0, 60000) == WErr::Ok);
    RegisterNode registration;
    registration.role = ControlRole::Map;
    registration.endpoint.family = 4;
    registration.endpoint.address = {127, 0, 0, 1};
    registration.endpoint.port = 7991;
    registration.capacity = 100;
    auto registered = registry.Register(peer, {71011, 1}, registration);
    if (!CHECK(registered.status == WireStatus::Ok && registered.registrationEpoch)) return false;
    const uint64_t registrationEpoch = *registered.registrationEpoch;
    services::Heartbeat heartbeat;
    heartbeat.registrationEpoch = registrationEpoch;
    heartbeat.counter = 1;
    heartbeat.ready = true;
    CHECK(registry.Heartbeat(peer, {71011, 2}, heartbeat).status == WireStatus::Ok);
    auto acquired = world.Acquire(region, {node, boot}, 300000);
    if (!CHECK(std::holds_alternative<Lease>(acquired))) return false;
    const auto lease = std::get<Lease>(acquired);
    const Fence fence{region, {node, boot}, lease.epoch};
    CHECK(std::holds_alternative<uint64_t>(world.Append(fence, {71021, 1}, 0, {{0, 0, 10, "ready-proof"}}, {})));
    CHECK(scalar("SELECT COUNT(*) FROM region_ready_proof WHERE world_id=71 AND map_id=17 AND region_id=1") == 0);
    CHECK(publisher.PublishReadyProof(fence, registrationEpoch, 1, 600000) == WErr::Ok);
    const auto before = Proof(scalar);
    CHECK(before[0] == static_cast<int64_t>(node) && before[1] == static_cast<int64_t>(boot));
    CHECK(before[2] == static_cast<int64_t>(fence.epoch) && before[3] == static_cast<int64_t>(registrationEpoch));
    CHECK(before[4] == 1);
    CHECK(before[5] == scalar("SELECT lease_expires_ms FROM world_regions WHERE world_id=71 AND map_id=17 AND region_id=1"));
    CHECK(before[5] > 0);
    CHECK(publisher.PublishReadyProof(fence, registrationEpoch, 1, 0) == WErr::InvalidInput);
    CHECK(publisher.PublishReadyProof(fence, registrationEpoch+1, 1, 60000) == WErr::StaleEpoch);
    auto wrong = fence;
    ++wrong.epoch;
    CHECK(publisher.PublishReadyProof(wrong, registrationEpoch, 1, 60000) == WErr::StaleEpoch);
    wrong = fence;
    ++wrong.owner.boot;
    CHECK(publisher.PublishReadyProof(wrong, registrationEpoch, 1, 60000) == WErr::NotOwner);
    wrong = fence;
    ++wrong.owner.node;
    CHECK(publisher.PublishReadyProof(wrong, registrationEpoch, 1, 60000) == WErr::NotOwner);
    CHECK(publisher.PublishReadyProof(fence, registrationEpoch, 2, 60000) == WErr::InvalidInput);
    CHECK(Proof(scalar) == before);
    CHECK(publisher.PublishReadyProof(fence, registrationEpoch, 1, 600000) == WErr::Ok);
    CHECK(Proof(scalar) == before); // request retries do not invent a different owner or extend beyond the lease
    std::printf("PROOF world=71 map=17 region=1 owner=%llu boot=%llu epoch=%llu registration=%llu seq=1\n",
        static_cast<unsigned long long>(node), static_cast<unsigned long long>(boot),
        static_cast<unsigned long long>(fence.epoch), static_cast<unsigned long long>(registrationEpoch));
    return true; // retain the fresh lease/proof for the independent SQL oracle
}

static void Sqlite(const std::string& parent)
{
#ifdef _WIN32
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    const auto directory = std::filesystem::u8path(parent) / ("ready_profile_"+std::to_string(pid));
    std::filesystem::create_directories(directory);
    const auto path = (directory/"ready.db").u8string();
    const std::string identity = "ready_proof_profile_trusted";
    std::string error;
    deploy::LockStatus status;
    {
        auto lock = deploy::FileDeployLock::Acquire(path, deploy::LockMode::Exclusive, status, error);
#ifndef _WIN32
        if (!lock && status == deploy::LockStatus::Unsupported) { unsupported = true; std::filesystem::remove_all(directory); return; }
#endif
        if (!CHECK(lock)) return;
        std::unique_ptr<persist::Database> db;
        if (!CHECK(persist::offline::InitFresh(path, *lock, 16, persist::DbIdentity::Exact(identity), "ready-proof-test", db) ==
                   persist::offline::OfflineStatus::Ok)) return;
    }
    std::unique_ptr<deploy::FileDeployLock> lock;
    persist::OpenRefusal refusal;
    auto db = persist::OpenCappedAcquire(path, {persist::DbMode::V16, persist::DbIdentity::Exact(identity), false}, lock, refusal, error);
    if (!CHECK(db)) return;
    auto registry = std::make_unique<RegistryStore>(*db, mmo::persist::kRawHandleForTest);
    StoreOptions options;
    options.requireRegistration = true;
    options.experienceProfile = ExperienceProfile::Exp16;
    options.dbInstanceId = identity;
    const auto openers = core::MakeBackendOpeners("sqlite:"+path, 1000, options);
    options.experienceProfile = ExperienceProfile::Legacy;
    options.dbInstanceId = "different_identity";
    auto world = openers.world(error);
    auto publisher = openers.proof(error);
    if (!CHECK(world && publisher)) { std::printf("proof factory: %s\n", error.c_str()); return; }
    Scalar scalar = [&](const std::string& sql) -> int64_t {
        sqlite3_stmt* statement = nullptr;
        int64_t value = -1;
        if (sqlite3_prepare_v2(db->Handle(), sql.c_str(), -1, &statement, nullptr) == SQLITE_OK &&
            sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_type(statement, 0) != SQLITE_NULL)
            value = sqlite3_column_int64(statement, 0);
        sqlite3_finalize(statement);
        return value;
    };
    Exercise(*registry, *world, *publisher, scalar);
    registry.reset(); world.reset(); db.reset(); lock.reset();
    auto exclusive = deploy::FileDeployLock::Acquire(path, deploy::LockMode::Exclusive, status, error);
    CHECK(!exclusive && status == deploy::LockStatus::Busy); // publisher alone owns the lifetime deployment lock
    publisher.reset();
    exclusive = deploy::FileDeployLock::Acquire(path, deploy::LockMode::Exclusive, status, error);
    CHECK(exclusive && status == deploy::LockStatus::Acquired);
    exclusive.reset();
    if (!failures) std::filesystem::remove_all(directory);
}

#ifdef MMO_HAVE_POSTGRES
static void Postgres(const std::string& mode, const std::string& info)
{
    mmo::pg::testing::SetUncappedProfileOpenAllowed(true);  // R-07 L4: uncapped Exp16/Party17/party-authority fixture opens
    std::string error;
    StoreOptions options;
    options.requireRegistration = true;
    options.experienceProfile = ExperienceProfile::Exp16;
    const auto url = "postgres:"+info;
    if (mode == "v15") {
        CHECK(PgRegistryStore::Open(info, error));
        CHECK(!PgRegistryStore::Open(info, ExperienceProfile::Exp16, error));
        CHECK(!OpenReadyProofPublisher(url, options, error));
    } else if (mode == "refuse") {
        CHECK(!PgRegistryStore::Open(info, ExperienceProfile::Exp16, error));
        CHECK(!OpenReadyProofPublisher(url, options, error));
    } else if (mode == "legacy-refuse") {
        CHECK(!PgRegistryStore::Open(info, error));
        CHECK(!OpenReadyProofPublisher(url, error));
    } else if (mode == "invalid-enum") {
        options.experienceProfile = static_cast<ExperienceProfile>(99);
        CHECK(!PgRegistryStore::Open(info, options.experienceProfile, error));
        CHECK(!OpenReadyProofPublisher(url, options, error));
    } else if (mode == "roundtrip") {
        auto registry = PgRegistryStore::Open(info, ExperienceProfile::Exp16, error);
        auto world = OpenWorldStore(url, options, error);
        auto publisher = core::MakeBackendOpeners(url, 1000, options).proof(error);
        if (!CHECK(registry && world && publisher)) { std::printf("proof factory: %s\n", error.c_str()); return; }
        CHECK(registry->Profile() == ExperienceProfile::Exp16);
        Scalar scalar = [&](const std::string& sql) -> int64_t {
            const auto row = registry->Connection().Exec(sql);
            return row.Ok() && row.Rows() == 1 && !row.IsNull(0, 0) ? row.I(0, 0) : -1;
        };
        Exercise(*registry, *world, *publisher, scalar);
    } else if (mode == "reconnect-refuse") {
        auto registry = PgRegistryStore::Open(info, ExperienceProfile::Exp16, error);
        if (!CHECK(registry)) return;
        int later = 0;
        registry->Connection().ChainOnConnect([&](pg::Conn&, std::string&) { ++later; return true; });
        registry->Connection().Reset();
        CHECK(registry->Connection().Healthy() && later == 1);
        auto admin = pg::Conn::Open(info, error);
        if (!CHECK(admin)) return;
        CHECK(admin->Run("ALTER TABLE mmo_exp_profile RENAME TO refused_profile"));
        registry->Connection().Reset();
        CHECK(!registry->Connection().Healthy() && registry->Connection().Poisoned());
        CHECK(registry->Connection().OwnershipLost() && later == 1);
        CHECK(registry->SetPolicy(node, services::ControlRole::Map, true) == WErr::OwnershipLost);
        CHECK(admin->Run("ALTER TABLE refused_profile RENAME TO mmo_exp_profile"));
    } else { CHECK(false); }
}
#endif

int main(int argc, char** argv)
{
    if (argc != 3) return 2;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string mode = argv[1];
    if (mode == "sqlite") Sqlite(argv[2]);
#ifdef MMO_HAVE_POSTGRES
    else Postgres(mode, argv[2]);
#else
    else { std::puts("SKIP: PostgreSQL not built; no proof contract assertion executed"); return 77; }
#endif
    if (unsupported && checks == 0) { std::puts("SKIP: deployment lock unsupported; no assertion executed"); return 77; }
    std::printf("READY PROOF PROFILE: %d passed, %d failed\n", checks-failures, failures);
    return failures ? 1 : 0;
}
