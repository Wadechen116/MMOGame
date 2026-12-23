#include "RegistryBackendFactory.h"

#include "../Persistence/CappedOpen.h"
#include "../Persistence/RegistryStore.h"
#ifdef MMO_HAVE_POSTGRES
#include "../Persistence/PgRegistryStore.h"
#include "../Persistence/PgConn.h"
#endif

#include <cctype>
#include <utility>

namespace mmo::services {
namespace {

// StoreFactory recognizes its supported schemes first. Tighten the remaining
// plain-path branch so unsupported schemes containing digits/+/-/. also fail;
// retain single-letter Windows drive paths and explicit sqlite: file paths.
bool UnsupportedScheme(const std::string& url)
{
    if (url.rfind("sqlite:", 0) == 0 || url.rfind("postgres:", 0) == 0) return false;
    if (url.empty() || !std::isalpha(static_cast<unsigned char>(url[0]))) return false;
    size_t i = 1;
    while (i < url.size()) {
        const unsigned char c = static_cast<unsigned char>(url[i]);
        if (c == ':') return i > 1;
        if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') return false;
        ++i;
    }
    return false;
}

} // namespace

bool PrepareRegistryPostgresConninfo(const std::string& target, std::string& bounded, std::string& error)
{
#ifdef MMO_HAVE_POSTGRES
    return pg::PrepareBoundedConninfo(target, bounded, error);
#else
    (void)target;
    bounded.clear();
    error = "PostgreSQL Registry backend is not compiled in";
    return false;
#endif
}

std::unique_ptr<RegistryBackend> OpenRegistryBackend(
    const std::string& url, std::string& error, store::registry::RegistryOptions options,
    RegistryBackendError* failure, const std::optional<std::string>& dbInstanceId)
{
    error.clear();
    if (failure) *failure = RegistryBackendError::None;
    const auto refuse = [&](RegistryBackendError code, const char* message) -> std::unique_ptr<RegistryBackend> {
        if (failure) *failure = code;
        error = message;
        return nullptr;
    };
    const store::BackendUrl parsed = store::ParseBackendUrl(url);
    if (options.heartbeatFreshMs == 0 || parsed.kind == store::BackendKind::Invalid || UnsupportedScheme(url))
        return refuse(RegistryBackendError::InvalidConfiguration, "invalid Registry backend configuration");
    if (parsed.target.find("://") != std::string::npos ||
        (parsed.kind == store::BackendKind::Postgres && store::ConninfoHasPassword(parsed.target)))
        return refuse(RegistryBackendError::InvalidConfiguration,
                      "Registry backend requires a file path or credential-free keyword conninfo");
    if (dbInstanceId && (!persist::ValidDbInstanceId(*dbInstanceId) || parsed.kind != store::BackendKind::Sqlite))
        return refuse(RegistryBackendError::InvalidConfiguration, "invalid Registry db_instance_id configuration");
    try {
        if (parsed.kind == store::BackendKind::Sqlite) {
            // R-07 L2 (S8 / S16a): capped Legacy15 open under a shared deployment lock, strict FromCapped adoption.
            // R-32: a trusted exact id (validated above) selects the existing protected V15 Exact mode instead
            // (no create; identity row and schema 15 checked by OpenCapped and re-checked per transaction).
            std::unique_ptr<deploy::FileDeployLock> lock;
            persist::OpenRefusal why = persist::OpenRefusal::None;
            std::string detail;  // not echoed (fixed safe messages only)
            const persist::CapPolicy policy = dbInstanceId
                ? persist::CapPolicy{persist::DbMode::V15, persist::DbIdentity::Exact(*dbInstanceId), false}
                : persist::CapPolicy{persist::DbMode::Legacy15, persist::DbIdentity::Legacy(), true};
            auto database = persist::OpenCappedAcquire(parsed.target, policy, lock, why, detail);
            if (!database)
                return refuse(why == persist::OpenRefusal::Io ? RegistryBackendError::OpenFailed : RegistryBackendError::Refused,
                              why == persist::OpenRefusal::Io ? "cannot open Registry SQLite backend"
                                                              : "Registry SQLite backend refused by the capped open");
            std::string adoptError;
            auto engine = store::RegistryStore::FromCapped(*database, options, adoptError);
            if (!engine)
                return refuse(RegistryBackendError::Refused, "Registry SQLite backend refused by the capped open");
            return std::unique_ptr<RegistryBackend>(new RegistryBackend(
                std::move(database), std::move(engine), store::BackendKind::Sqlite, std::move(lock)));
        }
        if (parsed.kind == store::BackendKind::Postgres) {
#ifdef MMO_HAVE_POSTGRES
            std::string bounded;
            if (!PrepareRegistryPostgresConninfo(parsed.target, bounded, error))
                return refuse(RegistryBackendError::InvalidConfiguration,
                              "invalid Registry PostgreSQL connection configuration");
            std::string detail;  // Never propagate libpq connection details into logs or CLI output.
            auto engine = store::PgRegistryStore::Open(bounded, detail, options);
            if (!engine)
                return refuse(RegistryBackendError::OpenFailed, "cannot open Registry PostgreSQL backend");
            return std::unique_ptr<RegistryBackend>(new RegistryBackend(
                nullptr, std::move(engine), store::BackendKind::Postgres));
#else
            return refuse(RegistryBackendError::BackendUnavailable, "PostgreSQL Registry backend is not compiled in");
#endif
        }
    } catch (...) {
        return refuse(RegistryBackendError::OpenFailed, "cannot initialize Registry backend");
    }
    return refuse(RegistryBackendError::InvalidConfiguration, "unsupported Registry backend configuration");
}

} // namespace mmo::services
