#pragma once
// SQLite backend of IPartyAuthorityStore (owner: Claude lane). Contract: IPartyAuthorityStore.h; schema v14.
// Every mutation is one BEGIN IMMEDIATE transaction (the SQLite write lock serializes all authority writers of the
// file, across connections and processes; busy_timeout of persist::Database bounds the wait, then Io). Reads use a
// deferred BEGIN (one consistent WAL snapshot). Single host only (dev/tests); PgPartyAuthorityStore for multi-PC.
#include "PartyAuthorityStoreCommon.h"
#include "Persistence.h"

namespace mmo::store {

class PartyAuthorityStore final : public detail::PartyAuthorityStoreBase {
public:
    // Uses db's connection (one store per connection; one thread). db must outlive the store.
    explicit PartyAuthorityStore(persist::Database& db, partyauth::Config cfg = {})
        : PartyAuthorityStoreBase(cfg), db_(db) {}

protected:
    std::unique_ptr<detail::PartyTx> BeginTx(bool write) override;
    bool TxOwnershipLost() const override;

private:
    persist::Database& db_;
};

}  // namespace mmo::store
