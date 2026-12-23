#pragma once
// Lifetime-owning local Registry provider. One handle = one connection = one thread.
// The SQLite Database outlives RegistryStore; PostgreSQL owns its own connection.
#include "../Persistence/RegistryStoreCommon.h"
#include "../Persistence/DeployLock.h"
#include "../Persistence/StoreFactory.h"

#include <memory>
#include <optional>
#include <string>

namespace mmo::services {

// Refused (R-07 L2, appended): the SQLite capped open (DbMode::Legacy15) refused the database (schema not exactly 15,
// an identity row present, deployment lock busy / unsupported, corrupt file). Nothing was written.
enum class RegistryBackendError { None, InvalidConfiguration, BackendUnavailable, OpenFailed, Refused };

// Parse with libpq, preserve explicit connection options (including an isolated
// fixture search_path), and impose connection/query/lock deadlines BEFORE Open
// can run migrations or take advisory locks. Output is configuration, NOT safe
// log text. Returns false with a fixed safe error if malformed / credentials /
// URI input is supplied, or if PostgreSQL support is not compiled in.
// Service-file/PGOPTIONS startup settings are not expanded by this helper.
// Required startup settings such as search_path must be explicit in target's
// options= field; authentication/host/db defaults still come from libpq normally.
// connect_timeout=5 has libpq's per-host semantics, not a total DNS/multi-host
// wall-clock guarantee; statement/lock limits apply to each database statement.
bool PrepareRegistryPostgresConninfo(const std::string& target, std::string& bounded, std::string& error);

class RegistryBackend final : public IRegistryBackend {
public:
    ~RegistryBackend() override = default;
    RegistryBackend(const RegistryBackend&) = delete;
    RegistryBackend& operator=(const RegistryBackend&) = delete;

    // The pointer remains valid until this owning handle is destroyed. Do not
    // share it across threads or keep it after destroying the handle.
    store::registry::RegistryEngine* Get() const noexcept { return engine_.get(); }
    store::BackendKind Kind() const noexcept { return kind_; }

    // Network workers receive only this IRegistryBackend interface. Trusted
    // deployment operations remain on Get(), never added to the control wire.
    RegisterNodeResult Register(const AuthenticatedPeer& peer, const RegistryRequestId& request,
                                const RegisterNode& message) override
    { return engine_->Register(peer, request, message); }
    HeartbeatResult Heartbeat(const AuthenticatedPeer& peer, const RegistryRequestId& request,
                              const services::Heartbeat& message) override
    { return engine_->Heartbeat(peer, request, message); }
    ResolveRegionResult Resolve(const AuthenticatedPeer& peer, const RegistryRequestId& request,
                                uint64_t registrationEpoch, const ResolveRegion& message) override
    { return engine_->Resolve(peer, request, registrationEpoch, message); }

private:
    friend std::unique_ptr<RegistryBackend> OpenRegistryBackend(
        const std::string&, std::string&, store::registry::RegistryOptions, RegistryBackendError*,
        const std::optional<std::string>&);
    RegistryBackend(std::unique_ptr<persist::Database> database,
                    std::unique_ptr<store::registry::RegistryEngine> engine, store::BackendKind kind,
                    std::unique_ptr<deploy::FileDeployLock> lock = {})
        : lock_(std::move(lock)), database_(std::move(database)), engine_(std::move(engine)), kind_(kind) {}

    // Declaration order is intentional: engine_ is destroyed before database_, database_ before lock_.
    std::unique_ptr<deploy::FileDeployLock> lock_;  // R-07 L2: shared deployment lock of the capped SQLite handle
    std::unique_ptr<persist::Database> database_;
    std::unique_ptr<store::registry::RegistryEngine> engine_;
    store::BackendKind kind_;
};

// URL rules match StoreFactory (plain path / sqlite:<path> / postgres:<keyword
// conninfo>). Credentials and URI conninfo are refused; libpq uses inherited
// environment/pgpass. Unknown schemes and unavailable backends never fall back.
// Errors are fixed safe messages; neither URL nor raw DB diagnostics are echoed.
// This factory is for trusted Registry administration/providers. It does not
// create a Map identity or expose a requireRegistration=false deployment mode.
// dbInstanceId (R-32, TRUSTED operator config, never learned from the DB; same rule as MMOGameServer
// --db-instance-id): nullopt -> SQLite capped Legacy15 (schema exactly 15, NO identity row, as before);
// a value that passes persist::ValidDbInstanceId -> capped V15 + DbIdentity::Exact(id) (an identified v15, e.g. after
// --upgrade-schema; never created, schema exactly 15, row must match); any other value (incl. empty) ->
// InvalidConfiguration before any file is touched. PostgreSQL + an id -> InvalidConfiguration (no PG identity route
// here; fail closed, never ignored).
std::unique_ptr<RegistryBackend> OpenRegistryBackend(
    const std::string& url, std::string& error, store::registry::RegistryOptions options = {},
    RegistryBackendError* failure = nullptr, const std::optional<std::string>& dbInstanceId = std::nullopt);

} // namespace mmo::services
