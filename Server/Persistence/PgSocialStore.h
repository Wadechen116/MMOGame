#pragma once
// PostgreSQL backend of the durable SocialStore (owner: Claude lane). Logic: SocialStoreCommon.h / SocialCore.cpp.
// Rows are locked explicitly in the SocialStore.h lock order: registry_nodes FOR SHARE (policy read in a new
// statement), characters FOR SHARE, character_leases FOR SHARE, guilds FOR SHARE, guild_members FOR SHARE,
// social_sender_limits / social_mailboxes FOR UPDATE (insert-on-conflict first, so the first concurrent row cannot
// bypass a quota). DB clock = clock_timestamp() in its own statement after the locks. Deadlock / serialization /
// lock timeout / lost connection = failed primitive -> RetryLater. One instance = one connection = one thread.
#include "PgConn.h"
#include "ExperienceProfile.h"
#include "SocialStoreCommon.h"

#include <memory>
#include <string>

namespace mmo::store {

class PgSocialStore final : public social::SocialEngine {
public:
    // conninfo without password (libpq reads PGPASSWORD / PGPASSFILE). Applies the PG schema (v7) if needed.
    static std::unique_ptr<PgSocialStore> Open(const std::string& conninfo, const social::SocialConfig& config,
                                               std::string& error);
    // v15 phase 3 C2: wraps a store::OpenCappedPg connection (must carry the cap fence and a valid config; else nullptr).
    static std::unique_ptr<PgSocialStore> AdoptCapped(std::unique_ptr<pg::Conn> c, const social::SocialConfig& config, const pg::CapExpect* expected);
    static std::unique_ptr<PgSocialStore> Open(const std::string& conninfo, ExperienceProfile profile,
        const social::SocialConfig& config, std::string& error);
    static std::unique_ptr<PgSocialStore> AdoptCapped(std::unique_ptr<pg::Conn> c, ExperienceProfile profile,
        const social::SocialConfig& config, std::string& error, const pg::CapExpect* expected);
    ExperienceProfile ExpProfile() const { return profile_; }
    ~PgSocialStore() override;

    pg::Conn& Connection() { return *conn_; }  // tests only

protected:
    social::SocialTx& Tx() override;

private:
    PgSocialStore(std::unique_ptr<pg::Conn> c, const social::SocialConfig& config, ExperienceProfile profile);
    const ExperienceProfile profile_;
    std::unique_ptr<pg::Conn> conn_;
    std::unique_ptr<social::SocialTx> tx_;
};

} // namespace mmo::store
