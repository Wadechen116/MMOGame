#pragma once
// SQLite backend of the persistent Registry (owner: Claude lane). Logic: RegistryStoreCommon.h / RegistryCore.cpp.
// Every call is one BEGIN IMMEDIATE transaction, so two RegistryStore instances (two Registry providers) on the same
// database file are fully serialized. Single host only (dev/tests); production multi-PC uses PgRegistryStore.
#include "Persistence.h"
#include "RegistryStoreCommon.h"

#include <memory>
#include <string>

namespace mmo::store {

class RegistryStore final : public registry::RegistryEngine {
public:
    // db must outlive the store; one store per connection; one thread.
    // R-07 L2 (S8): the production adopter: nullptr + error unless db.IsCapped() && !db.OwnershipLost().
    static std::unique_ptr<RegistryStore> FromCapped(persist::Database& db, registry::RegistryOptions options,
                                                     std::string& error);
    // TESTS ONLY (R-07 L2): any handle, capped or not.
    RegistryStore(persist::Database& db, persist::RawHandleForTest, registry::RegistryOptions options = {});
    ~RegistryStore() override;

protected:
    registry::RegistryTx& Tx() override;

private:
    std::unique_ptr<registry::RegistryTx> tx_;
};

} // namespace mmo::store
