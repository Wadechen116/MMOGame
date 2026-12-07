#pragma once
// SQLite backend of the persistent Registry (owner: Claude lane). Logic: RegistryStoreCommon.h / RegistryCore.cpp.
// Every call is one BEGIN IMMEDIATE transaction, so two RegistryStore instances (two Registry providers) on the same
// database file are fully serialized. Single host only (dev/tests); production multi-PC uses PgRegistryStore.
#include "RegistryStoreCommon.h"

#include <memory>

namespace mmo::store {

class RegistryStore final : public registry::RegistryEngine {
public:
    // db must outlive the store; one store per connection; one thread.
    explicit RegistryStore(persist::Database& db, registry::RegistryOptions options = {});
    ~RegistryStore() override;

protected:
    registry::RegistryTx& Tx() override;

private:
    std::unique_ptr<registry::RegistryTx> tx_;
};

} // namespace mmo::store
