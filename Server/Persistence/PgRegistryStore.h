#pragma once
// PostgreSQL backend of the persistent Registry (owner: Claude lane). Logic: RegistryStoreCommon.h / RegistryCore.cpp.
// Row locks follow the global lock order (RegistryStoreCommon.h). DB clock = clock_timestamp(), read in its own
// statement after the locks. A deadlock (40P01) / serialization failure (40001) / lost connection is a failed
// primitive -> RetryLater (outcome unknown; retry with the same RequestId). One instance = one connection = one thread.
#include "PgConn.h"
#include "ExperienceProfile.h"
#include "RegistryStoreCommon.h"

#include <memory>
#include <string>

namespace mmo::store {

class PgRegistryStore final : public registry::RegistryEngine {
public:
    // conninfo without password (libpq reads PGPASSWORD / PGPASSFILE). Applies the PG schema (v4+) if needed.
    static std::unique_ptr<PgRegistryStore> Open(const std::string& conninfo, std::string& error,
                                                 registry::RegistryOptions options = {});
    // Exp16 is an explicit, read-only validated open; it never applies a schema migration.
    static std::unique_ptr<PgRegistryStore> Open(const std::string& conninfo, ExperienceProfile profile,
                                                 std::string& error, registry::RegistryOptions options = {});
    // v15 phase 3 C2: wraps a store::OpenCappedPg connection (must carry the cap fence; else nullptr).
    static std::unique_ptr<PgRegistryStore> AdoptCapped(std::unique_ptr<pg::Conn> c, registry::RegistryOptions options, const pg::CapExpect* expected);
    static std::unique_ptr<PgRegistryStore> AdoptCapped(std::unique_ptr<pg::Conn> c, ExperienceProfile profile,
                                                        std::string& error, registry::RegistryOptions options, const pg::CapExpect* expected);
    // Schema17 runtime (party-PG lane): exact 17..17 cap fence + ValidatePgParty17Schema (now and on reconnect).
    static std::unique_ptr<PgRegistryStore> AdoptCappedParty17(std::unique_ptr<pg::Conn> c, std::string& error,
                                                               registry::RegistryOptions options, const pg::CapExpect* expected);
    ~PgRegistryStore() override;

    pg::Conn& Connection() { return *conn_; }  // tests only
    ExperienceProfile Profile() const { return profile_; }

protected:
    registry::RegistryTx& Tx() override;

private:
    PgRegistryStore(std::unique_ptr<pg::Conn> c, registry::RegistryOptions options,
                       ExperienceProfile profile = ExperienceProfile::Legacy);
    std::unique_ptr<pg::Conn> conn_;
    const ExperienceProfile profile_;
    std::unique_ptr<registry::RegistryTx> tx_;
};

} // namespace mmo::store
