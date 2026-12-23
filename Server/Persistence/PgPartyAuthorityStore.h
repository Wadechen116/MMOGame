#pragma once
// PostgreSQL backend of IPartyAuthorityStore (owner: Claude lane). Contract: IPartyAuthorityStore.h; schema v14.
//
// Transaction strategy: row lock, not SERIALIZABLE. Every mutation runs in one READ COMMITTED transaction whose
// first statement is SELECT ... FROM party_auth_counters WHERE id = 1 FOR UPDATE. Justification: every op either
// allocates from the shared id counters (PartyId, inviteId, membershipEpoch) or evaluates predicates over many rows
// (party cap, live-invite cap, expired-invite sweep, the broken-invite sweep after a leader change, UNIQUE(char)
// membership of two parties at once); per-party row locks cannot cover those phantoms, and SERIALIZABLE would turn
// every overlap into a 40001 abort plus a retry loop. One lock row taken first by every writer serializes the
// authority (party ops are human-rate), cannot deadlock (single lock, fixed order, no other table is locked), and
// needs no retry. After the lock each READ COMMITTED statement sees every earlier committed authority write. The
// party rows still carry the generation CAS. lock_timeout / statement_timeout (conninfo) -> Io.
// Reads run in REPEATABLE READ READ ONLY transactions (one consistent snapshot, never block writers).
// One instance = one connection = one thread.
#include "PartyAuthorityStoreCommon.h"
#include "PgConn.h"

#include <memory>
#include <string>

namespace mmo::store {

class PgPartyAuthorityStore final : public detail::PartyAuthorityStoreBase {
public:
    // conninfo without password (libpq takes it from PGPASSWORD / PGPASSFILE). Applies the PG schema if needed.
    static std::unique_ptr<PgPartyAuthorityStore> Open(const std::string& conninfo, std::string& error,
                                                       partyauth::Config cfg = {});
    // v15 phase 3 C2: wraps a store::OpenCappedPg connection (must carry the cap fence; else nullptr).
    static std::unique_ptr<PgPartyAuthorityStore> AdoptCapped(std::unique_ptr<pg::Conn> c, partyauth::Config cfg, const pg::CapExpect* expected);
    pg::Conn& Connection() { return *conn_; }  // tests only

protected:
    std::unique_ptr<detail::PartyTx> BeginTx(bool write) override;
    bool TxOwnershipLost() const override;

private:
    PgPartyAuthorityStore(std::unique_ptr<pg::Conn> c, partyauth::Config cfg)
        : PartyAuthorityStoreBase(cfg), conn_(std::move(c)) {}
    std::unique_ptr<pg::Conn> conn_;
};

}  // namespace mmo::store
