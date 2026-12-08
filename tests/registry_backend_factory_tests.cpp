// Owning Registry backend factory: fail-closed selection and durable trusted
// operator writes through the same handle later used by Registry connections.
#include "../Server/Services/RegistryBackendFactory.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <random>
#include <stdexcept>
#include <string>
#ifdef MMO_HAVE_POSTGRES
#include <libpq-fe.h>
#endif

namespace {
using namespace mmo;
int checks = 0;
bool cleanupFailed = false;
void Check(bool ok, const char* expression, int line)
{
    if (!ok) throw std::runtime_error("line " + std::to_string(line) + ": " + expression);
    ++checks;
}
#define REQUIRE(c) Check(bool(c), #c, __LINE__)

struct Scratch {
    explicit Scratch(const std::filesystem::path& directory)
    {
        std::random_device random;
        path = directory / ("registry_factory_" + std::to_string(random()) + "_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".db");
        REQUIRE(!std::filesystem::exists(path));
    }
    ~Scratch() { if (!Cleanup()) cleanupFailed = true; }
    bool Cleanup() const
    {
        bool ok = true;
        for (const char* suffix : {"", "-wal", "-shm"}) {
            std::error_code error;
            std::filesystem::remove(path.string() + suffix, error);
            ok = ok && !error;
        }
        return ok;
    }
    std::filesystem::path path;
};

void InvalidConfiguration()
{
    for (const std::string url : {"", "sqlite:", "mysql:x", "mysql2:x", "other+driver:x",
                                  "https://example.invalid/", "postgres:host=h password=FactorySecret",
                                  "postgres:host=h password=***", "postgres:postgresql://u:FactorySecret@h/db",
                                  "postgres:host=h options='-cname=driver://FactorySecret'"}) {
        std::string error;
        auto failure = services::RegistryBackendError::None;
        auto backend = services::OpenRegistryBackend(url, error, {}, &failure);
        REQUIRE(!backend && failure == services::RegistryBackendError::InvalidConfiguration);
        REQUIRE(!error.empty() && error.find("FactorySecret") == std::string::npos);
    }
    store::registry::RegistryOptions options;
    options.heartbeatFreshMs = 0;
    std::string error;
    auto failure = services::RegistryBackendError::None;
    REQUIRE(!services::OpenRegistryBackend("sqlite::memory:", error, options, &failure));
    REQUIRE(failure == services::RegistryBackendError::InvalidConfiguration);
#ifndef MMO_HAVE_POSTGRES
    REQUIRE(!services::OpenRegistryBackend("postgres:host=127.0.0.1 port=1 connect_timeout=1", error, {}, &failure));
    REQUIRE(failure == services::RegistryBackendError::BackendUnavailable);
#endif
}

#ifdef MMO_HAVE_POSTGRES
std::string ParsedValue(const std::string& connection, const char* key)
{
    char* detail = nullptr;
    std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> parsed(
        PQconninfoParse(connection.c_str(), &detail), &PQconninfoFree);
    if (detail) PQfreemem(detail);
    REQUIRE(parsed != nullptr);
    for (const PQconninfoOption* p = parsed.get(); p->keyword; ++p)
        if (std::string(p->keyword) == key) return p->val ? p->val : "";
    throw std::runtime_error("libpq returned no requested keyword");
}

void ConnectionBounds()
{
    std::string bounded, error;
    const std::string original =
        "host=127.0.0.1 dbname=fixture_db connect_timeout=60 "
        "options='-csearch_path=fixture_scope -cstatement_timeout=90000 -clock_timeout=80000'";
    REQUIRE(services::PrepareRegistryPostgresConninfo(original, bounded, error));
    REQUIRE(error.empty());
    REQUIRE(ParsedValue(bounded, "host") == "127.0.0.1");
    REQUIRE(ParsedValue(bounded, "dbname") == "fixture_db");
    REQUIRE(ParsedValue(bounded, "connect_timeout") == "5");
    const std::string options = ParsedValue(bounded, "options");
    REQUIRE(options.find("-csearch_path=fixture_scope") != std::string::npos);
    REQUIRE(options.rfind("-cstatement_timeout=5000") > options.find("-cstatement_timeout=90000"));
    REQUIRE(options.rfind("-clock_timeout=3000") > options.find("-clock_timeout=80000"));
    REQUIRE(options.size() >= 19 && options.substr(options.size() - 19) == "-clock_timeout=3000");

    // Quoted/backslash-bearing values must survive a libpq parse -> rebuild ->
    // parse round trip. Both parsing steps use libpq, not a test conninfo parser.
    const std::string escaped =
        "host='some host' dbname='db\\'quoted' application_name='worker\\\\name' "
        "options='-csearch_path=\\\"schema\\\\name\\\"'";
    REQUIRE(services::PrepareRegistryPostgresConninfo(escaped, bounded, error));
    for (const char* key : {"host", "dbname", "application_name"})
        REQUIRE(ParsedValue(bounded, key) == ParsedValue(escaped, key));
    const std::string oldOptions = ParsedValue(escaped, "options");
    REQUIRE(ParsedValue(bounded, "options").rfind(oldOptions, 0) == 0);

    for (const std::string bad : {"host='FactorySecret", "unknown_keyword=FactorySecret",
                                  "password=FactorySecret", "postgresql://u:FactorySecret@h/db"}) {
        bounded = "previous value must disappear";
        REQUIRE(!services::PrepareRegistryPostgresConninfo(bad, bounded, error));
        REQUIRE(bounded.empty() && !error.empty() && error.find("FactorySecret") == std::string::npos);
    }
    REQUIRE(!services::PrepareRegistryPostgresConninfo(std::string("host=h\0ignored", 14), bounded, error));
    REQUIRE(bounded.empty());
}
#endif

void OwnedProvider(const std::filesystem::path& path)
{
    std::string error = "old error must be cleared";
    auto failure = services::RegistryBackendError::OpenFailed;
    store::registry::RegistryOptions options;
    options.heartbeatFreshMs = 1500;
    auto owner = services::OpenRegistryBackend("sqlite:" + path.string(), error, options, &failure);
    REQUIRE(owner && owner->Get() && owner->Kind() == store::BackendKind::Sqlite);
    REQUIRE(error.empty() && failure == services::RegistryBackendError::None);
    auto* registry = owner->Get();  // DB must still be alive after the factory's locals have returned.
    const uint64_t node = (1ull << 63) | 7ull, boot = 55;
    REQUIRE(registry->SetPolicy(node, services::ControlRole::Gateway, true) == store::WErr::Ok);
    REQUIRE(registry->IssueAdmission(node, boot, 99, services::ControlRole::Gateway, 0, 30000) == store::WErr::Ok);
    REQUIRE(registry->IssueAdmission(node, boot, 99, services::ControlRole::Gateway, 0, 30000) == store::WErr::Conflict);
    services::AuthenticatedPeer peer{node, boot, services::ControlRole::Gateway};
    services::RegisterNode registration;
    registration.role = peer.role;
    registration.endpoint.family = 4;
    registration.endpoint.port = 43210;
    registration.endpoint.address[0] = 127;
    registration.endpoint.address[3] = 1;
    registration.capacity = 100;
    auto admitted = registry->Register(peer, {boot, 1}, registration);
    REQUIRE(admitted.status == services::WireStatus::Ok && admitted.registrationEpoch == 1);
    owner.reset();  // destroys engine before its SQLite Database.

    // Plain paths retain the same durable policy/admission/boot state. This is
    // a fresh owner/connection, not a cached pointer left over from the first.
    auto reopened = services::OpenRegistryBackend(path.string(), error);
    REQUIRE(reopened && reopened->Kind() == store::BackendKind::Sqlite);
    auto replay = reopened->Get()->Register(peer, {boot, 2}, registration);
    REQUIRE(replay.status == services::WireStatus::Ok && replay.registrationEpoch == 1);
    REQUIRE(reopened->Get()->SetPolicy(node, peer.role, false) == store::WErr::Ok);
    REQUIRE(reopened->Get()->Register(peer, {boot, 1}, registration).status == services::WireStatus::Unauthorized);
    REQUIRE(reopened->Get()->IssueAdmission(node + 1, boot, 100, peer.role, 0, 30000) == store::WErr::NotFound);
    std::unique_ptr<services::IRegistryBackend> workerProvider = std::move(reopened);
    REQUIRE(!reopened && workerProvider);
    REQUIRE(workerProvider->Register(peer, {boot, 2}, registration).status == services::WireStatus::Unauthorized);
    workerProvider.reset();  // polymorphic destruction must keep engine-before-DB ordering too.
}

} // namespace

int main(int argc, char** argv)
{
    int result = 1;
    try {
        const auto directory = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::temp_directory_path();
        Scratch scratch(directory);
        InvalidConfiguration();
#ifdef MMO_HAVE_POSTGRES
        ConnectionBounds();  // Pure libpq parsing: no connection or SQL is attempted here.
#endif
        OwnedProvider(scratch.path);
        std::string error;
        auto failure = services::RegistryBackendError::None;
        const auto absentParent = directory / (scratch.path.filename().string() + ".absent");
        REQUIRE(!std::filesystem::exists(absentParent));
        REQUIRE(!services::OpenRegistryBackend((absentParent / "db.sqlite").string(),
                                               error, {}, &failure));
        REQUIRE(failure == services::RegistryBackendError::OpenFailed);
        REQUIRE(scratch.Cleanup());
        result = 0;
    } catch (const std::exception& error) {
        std::printf("FAIL registry_backend_factory_tests: %s\n", error.what());
    }
    if (cleanupFailed) { std::puts("FAIL: own Registry factory test file cleanup failed"); result = 1; }
    std::printf("registry_backend_factory_tests: %d checks, %s\n", checks, result == 0 ? "PASS" : "FAIL");
    return result;
}
