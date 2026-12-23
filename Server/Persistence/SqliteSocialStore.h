#pragma once
// SQLite backend of the durable SocialStore (owner: Claude lane). Logic: SocialStoreCommon.h / SocialCore.cpp.
// Every operation is one top-level BEGIN IMMEDIATE transaction (one writer per file), so the lock order of
// SocialStore.h holds trivially. Single host semantics reference only: never a shared cross-PC mailbox.
#include "Persistence.h"
#include "DeployLock.h"
#include "ExperienceProfile.h"
#include "SocialStoreCommon.h"

#include <memory>
#include <string>

namespace mmo::store {

class SqliteSocialStore final : public social::SocialEngine {
public:
    // Opens (creates / migrates to v7) the database file. config must pass social::Validate (else nullptr + error).
    static std::unique_ptr<SqliteSocialStore> Open(const std::string& path, const social::SocialConfig& config,
                                                   std::string& error);
    // v15 phase 3 C3c: adopts an already capped handle (persist::OpenCapped*; the caller keeps the deployment lock
    // alive longer than the store). No open, no migration. nullptr + error on a null handle or a bad config.
    static std::unique_ptr<SqliteSocialStore> FromCapped(std::unique_ptr<persist::Database> db,
                                                         const social::SocialConfig& config, std::string& error);
    // Explicit schema/profile adoption. Exp16 requires a validated V16 capped handle; no schema work.
    // R-07 L1: every profile requires IsCapped() && !OwnershipLost() (Legacy included; uncapped only via Open(path)).
    // The optional owned deployment lock is destroyed only after the database/transaction objects.
    static std::unique_ptr<SqliteSocialStore> OpenProfile(std::unique_ptr<persist::Database> db, ExperienceProfile profile,
        const social::SocialConfig& config, std::string& error, std::unique_ptr<deploy::FileDeployLock> lock = {});
    ExperienceProfile ExpProfile() const { return profile_; }
    ~SqliteSocialStore() override;

    persist::Database& Db() { return *db_; }  // tests only

protected:
    social::SocialTx& Tx() override;

private:
    SqliteSocialStore(std::unique_ptr<persist::Database> db, const social::SocialConfig& config,
        ExperienceProfile profile, std::unique_ptr<deploy::FileDeployLock> lock);
    // R-07 L1: the one adoption body. allowUncappedLegacy is true ONLY for Open(path) (the raw default path).
    static std::unique_ptr<SqliteSocialStore> OpenChecked(std::unique_ptr<persist::Database> db, ExperienceProfile profile,
        const social::SocialConfig& config, std::string& error, std::unique_ptr<deploy::FileDeployLock> lock,
        bool allowUncappedLegacy);
    const ExperienceProfile profile_;
    std::unique_ptr<deploy::FileDeployLock> lock_;
    std::unique_ptr<persist::Database> db_;
    std::unique_ptr<social::SocialTx> tx_;
};

} // namespace mmo::store
