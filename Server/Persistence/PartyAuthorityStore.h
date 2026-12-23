#pragma once
// SQLite backend of IPartyAuthorityStore (owner: Claude lane). Contract: IPartyAuthorityStore.h; schema v14.
// Every mutation is one BEGIN IMMEDIATE transaction (the SQLite write lock serializes all authority writers of the
// file, across connections and processes; busy_timeout of persist::Database bounds the wait, then Io). Reads use a
// deferred BEGIN (one consistent WAL snapshot). Single host only (dev/tests); PgPartyAuthorityStore for multi-PC.
#include "PartyAuthorityStoreCommon.h"
#include "Persistence.h"

#include <memory>
#include <string>

namespace mmo::store {

class PartyAuthorityStore final : public detail::PartyAuthorityStoreBase {
public:
    // Uses db's connection (one store per connection; one thread). db must outlive the store.
    explicit PartyAuthorityStore(persist::Database& db, partyauth::Config cfg = {})
        : PartyAuthorityStoreBase(cfg), db_(db) {}
    // R-07 L1 (S9): the strict adopter: nullptr + error unless db.IsCapped() && !db.OwnershipLost(). The explicit
    // constructor stays public for the raw-handle tests (no production caller; see build-reports/r07-l1/DESIGN.md).
    static std::unique_ptr<PartyAuthorityStore> FromCapped(persist::Database& db, partyauth::Config cfg, std::string& error)
    {
        error.clear();
        if (!db.IsCapped() || db.OwnershipLost()) { error = "PartyAuthorityStore::FromCapped: handle is not capped"; return nullptr; }
        return std::make_unique<PartyAuthorityStore>(db, cfg);
    }

protected:
    std::unique_ptr<detail::PartyTx> BeginTx(bool write) override;
    bool TxOwnershipLost() const override;

private:
    persist::Database& db_;
};

}  // namespace mmo::store
