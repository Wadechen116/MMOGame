#pragma once
// Fail-closed DB-clock expiry arithmetic, shared by expiry_overflow_tests (SQLite) and pg_expiry_overflow_tests
// (PostgreSQL). Owner: Claude.
//
// The DB clock is replaced by a SYNTHETIC clock (persist::expiry::ScopedTestDbClock, a fixture-only seam in front
// of each backend's fresh DB clock reading). The real database clock is never near INT64_MAX in these tests: what
// is proven is the store's arithmetic and its refusal before any write, given such a clock reading.
//
// Per writer: exact boundary pair (now + ttl == INT64_MAX accepted, stored as INT64_MAX; one more refused with Io),
// zero and negative clock refused with Io, and on every refusal the row is unchanged / absent.
#include "ExpiryClock.h"
#include "GameStore.h"
#include "WorldStoreCommon.h"
#include "registry_store_cases.h"

#include <array>
#include <cstdint>
#include <limits>
#include <string>

namespace exptest {

using namespace mmo;
using namespace mmo::store;
using namespace mmo::services;
using regtest::Err;
using regtest::Ok;
using regtest::Peer;
using regtest::Reg;
using regtest::V;
using persist::expiry::ScopedTestDbClock;

constexpr int64_t kMax = std::numeric_limits<int64_t>::max();

inline std::string N(int64_t v) { return std::to_string(v); }

// Pure helper: boundary arithmetic without any database.
inline void RunHelperCases()
{
    using persist::expiry::CheckedExpiry;
    int64_t out = 7;
    CHECK(CheckedExpiry(kMax - 1000, 1000, 1000, out) && out == kMax);
    out = 7;
    CHECK(!CheckedExpiry(kMax - 999, 1000, 1000, out) && out == 7);  // one past: refused, out untouched
    CHECK(!CheckedExpiry(kMax, 1, 1000, out) && out == 7);
    CHECK(!CheckedExpiry(0, 1000, 1000, out) && out == 7);           // zero clock
    CHECK(!CheckedExpiry(-1, 1000, 1000, out) && out == 7);          // negative clock
    CHECK(!CheckedExpiry(std::numeric_limits<int64_t>::min(), 1000, 1000, out) && out == 7);
    CHECK(!CheckedExpiry(1000, 0, 1000, out) && out == 7);           // zero ttl
    CHECK(!CheckedExpiry(1000, 1001, 1000, out) && out == 7);        // ttl above the site's bound
    CHECK(CheckedExpiry(1, 1, 1, out) && out == 2);
    CHECK(persist::expiry::ObserveDbClock(42) == 42);                // no fixture clock: identity
    {
        ScopedTestDbClock clk(-5);
        CHECK(persist::expiry::ObserveDbClock(42) == -5);
    }
    CHECK(persist::expiry::ObserveDbClock(42) == 42);
}

// Registry admission + ready proof, world-region lease Acquire / Renew. W must NOT enforce registration.
inline void RunRegistryWorldCases(registry::RegistryEngine& R, IWorldStore& W, const regtest::Sql& sql)
{
    constexpr auto Map = ControlRole::Map;
    constexpr uint32_t kAdm = registry::kMaxAdmissionTtlMs;
    constexpr uint32_t kTtl = mmo::store::detail::kMaxTtlMs;

    // ---- IssueAdmission (RegistryCore)
    {
        const uint64_t node = 61;
        CHECK(R.SetPolicy(node, Map, true) == WErr::Ok);
        auto rows = [&](uint64_t boot) {
            return sql.scalar("SELECT COUNT(*) FROM registry_boot_admissions WHERE node_id=" + std::to_string(node) +
                              " AND boot_id=" + std::to_string(boot));
        };
        ScopedTestDbClock clk(kMax - kAdm);
        CHECK(R.IssueAdmission(node, 6101, 610001, Map, 0, kAdm) == WErr::Ok);  // now + ttl == INT64_MAX
        CHECK(sql.scalar("SELECT expires_db_ms FROM registry_boot_admissions WHERE node_id=61 AND boot_id=6101") == kMax);
        clk.Set(kMax - kAdm + 1);
        CHECK(R.IssueAdmission(node, 6102, 610002, Map, 0, kAdm) == WErr::Io);  // one more: refused
        CHECK(rows(6102) == 0);
        clk.Set(kMax - 1);
        CHECK(R.IssueAdmission(node, 6103, 610003, Map, 0, 1) == WErr::Ok);     // ttl 1 at MAX-1: exact boundary
        CHECK(R.IssueAdmission(node, 6104, 610004, Map, 0, 2) == WErr::Io);
        CHECK(rows(6104) == 0);
        clk.Set(0);
        CHECK(R.IssueAdmission(node, 6105, 610005, Map, 0, 60000) == WErr::Io);  // zero clock
        CHECK(rows(6105) == 0);
        clk.Set(-1);
        CHECK(R.IssueAdmission(node, 6106, 610006, Map, 0, 60000) == WErr::Io);  // negative clock
        CHECK(rows(6106) == 0);
        clk.Set(std::numeric_limits<int64_t>::min());
        CHECK(R.IssueAdmission(node, 6107, 610007, Map, 0, 60000) == WErr::Io);
        CHECK(rows(6107) == 0);
    }
    // Control with the real clock: unchanged behaviour.
    CHECK(R.IssueAdmission(61, 6108, 610008, Map, 0, 60000) == WErr::Ok);

    // ---- region lease Acquire / Renew (WorldStore) and PublishReadyProof (RegistryCore)
    const uint64_t node = 62, boot = 6201;
    CHECK(R.SetPolicy(node, Map, true) == WErr::Ok);
    CHECK(R.IssueAdmission(node, boot, 620001, Map, 0, 60000) == WErr::Ok);  // real clock
    const auto reg = R.Register(Peer(node, boot, Map), {62, 1}, Reg(Map, 7620));
    CHECK(reg.status == WireStatus::Ok && reg.registrationEpoch.has_value());
    if (reg.status != WireStatus::Ok || !reg.registrationEpoch) return;
    const uint64_t regEpoch = *reg.registrationEpoch;
    const RegionKey K{6, 2, 1}, K2{6, 2, 2};
    const NodeIdentity who{node, boot};
    auto leaseExp = [&](const RegionKey& k) {
        return sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE world_id=" + std::to_string(k.world) +
                          " AND map_id=" + std::to_string(k.map) + " AND region_id=" + std::to_string(k.region));
    };
    auto regionRows = [&](const RegionKey& k) {
        return sql.scalar("SELECT COUNT(*) FROM world_regions WHERE world_id=" + std::to_string(k.world) +
                          " AND map_id=" + std::to_string(k.map) + " AND region_id=" + std::to_string(k.region));
    };
    auto proofExp = [&]() {
        return sql.scalar("SELECT expires_db_ms FROM region_ready_proof WHERE world_id=6 AND map_id=2 AND region_id=1");
    };

    ScopedTestDbClock clk(kMax - kTtl);
    auto a = W.Acquire(K, who, kTtl);  // now + ttl == INT64_MAX
    CHECK(Ok(a) && V(a).expiresAtMs == kMax && V(a).dbNowMs == kMax - kTtl);
    if (!Ok(a)) return;
    CHECK(leaseExp(K) == kMax);
    const Fence f{K, who, V(a).epoch};

    // Acquire refusals on a fresh region: nothing written (PG's placeholder INSERT rolls back with the transaction).
    for (int64_t bad : {kMax - kTtl + 1, int64_t(0), int64_t(-1)}) {
        clk.Set(bad);
        CHECK(Err(W.Acquire(K2, who, kTtl)) == WErr::Io);
        CHECK(regionRows(K2) == 0);
    }
    clk.Set(kMax - 1);
    CHECK(Err(W.Acquire(K2, who, 2)) == WErr::Io);
    CHECK(regionRows(K2) == 0);

    // PublishReadyProof: proof expiry = min(now + ttl, lease expiry).
    clk.Set(kMax - 30000);
    CHECK(R.PublishReadyProof(f, regEpoch, 0, 30000) == WErr::Ok);  // now + ttl == INT64_MAX
    CHECK(proofExp() == kMax);
    clk.Set(kMax - 40000);
    CHECK(R.PublishReadyProof(f, regEpoch, 0, 30000) == WErr::Ok);  // a visible, distinct expiry
    CHECK(proofExp() == kMax - 10000);
    for (int64_t bad : {kMax - 29999, int64_t(0), int64_t(-1)}) {
        clk.Set(bad);
        CHECK(R.PublishReadyProof(f, regEpoch, 0, 30000) == WErr::Io);
        CHECK(proofExp() == kMax - 10000);  // unchanged: no UpsertProof
    }

    // Renew
    clk.Set(kMax - kTtl);
    auto r1 = W.Renew(f, kTtl);  // now + ttl == INT64_MAX
    CHECK(Ok(r1) && V(r1).expiresAtMs == kMax);
    CHECK(leaseExp(K) == kMax);
    clk.Set(kMax - kTtl - 7);
    auto r2 = W.Renew(f, kTtl);
    CHECK(Ok(r2) && V(r2).expiresAtMs == kMax - 7);
    CHECK(leaseExp(K) == kMax - 7);
    for (int64_t bad : {kMax - kTtl + 1, int64_t(0), int64_t(-1)}) {
        clk.Set(bad);
        CHECK(Err(W.Renew(f, kTtl)) == WErr::Io);
        CHECK(leaseExp(K) == kMax - 7);  // unchanged: no lease UPDATE
    }
    // Idempotent re-acquire with a broken clock is refused as well (fail closed, nothing written).
    clk.Set(-1);
    CHECK(Err(W.Acquire(K, who, kTtl)) == WErr::Io);
    CHECK(leaseExp(K) == kMax - 7);
}

// Character leases (Acquire / Renew), transfer ticket issue, and the claim's lease. G must not enforce registration.
inline void RunGameStoreCases(persist::IGameStore& G, const regtest::Sql& sql)
{
    using namespace mmo::persist;
    constexpr uint32_t kTtl = kMaxCharacterLeaseTtlMs;
    constexpr uint32_t kTicket = kMaxTransferTicketTtlMs;
    auto acc = G.CreateAccount("ExpiryAcct", "secret9");
    CHECK(acc.ok());
    if (!acc) return;
    auto c1r = G.CreateCharacter(acc.value(), "ExpOne", 1);
    auto c2r = G.CreateCharacter(acc.value(), "ExpTwo", 1);
    CHECK(c1r.ok() && c2r.ok());
    if (!c1r || !c2r) return;
    const CharacterId c1 = c1r.value(), c2 = c2r.value();
    const NodeIdentity A{71, 0x7171}, T{72, 0x7272};
    auto leaseExp = [&](CharacterId id) {
        return sql.scalar("SELECT expires_db_ms FROM character_leases WHERE character_id=" + N(id));
    };
    auto leaseRows = [&](CharacterId id) {
        return sql.scalar("SELECT COUNT(*) FROM character_leases WHERE character_id=" + N(id));
    };

    ScopedTestDbClock clk(kMax - kTtl);
    auto l1 = G.AcquireCharacterLease(c1, A, kTtl);  // now + ttl == INT64_MAX
    CHECK(l1.ok() && l1.value().expiresAtMs == kMax);
    if (!l1) return;
    CHECK(leaseExp(c1) == kMax);
    CharacterFence f;
    f.characterId = c1; f.owner = A; f.epoch = l1.value().epoch;

    // Acquire refusals on a character without a lease row: nothing written.
    for (int64_t bad : {kMax - kTtl + 1, int64_t(0), int64_t(-1)}) {
        clk.Set(bad);
        CHECK(G.AcquireCharacterLease(c2, A, kTtl).error() == Error::Io);
        CHECK(leaseRows(c2) == 0);
    }

    // Renew
    clk.Set(kMax - kTtl - 7);
    auto rn = G.RenewCharacterLease(f, kTtl);
    CHECK(rn.ok() && rn.value().expiresAtMs == kMax - 7);
    CHECK(leaseExp(c1) == kMax - 7);
    for (int64_t bad : {kMax - kTtl + 1, int64_t(0), int64_t(-1)}) {
        clk.Set(bad);
        CHECK(G.RenewCharacterLease(f, kTtl).error() == Error::Io);
        CHECK(leaseExp(c1) == kMax - 7);  // unchanged: no lease UPDATE
    }
    // Re-acquire (Keep path) with an overflowing expiry: refused, lease unchanged.
    clk.Set(kMax - kTtl + 1);
    CHECK(G.AcquireCharacterLease(c1, A, kTtl).error() == Error::Io);
    CHECK(leaseExp(c1) == kMax - 7);

    // ---- transfer ticket issue: expires = now + ticket ttl
    auto ticketRows = [&]() { return sql.scalar("SELECT COUNT(*) FROM transfer_tickets WHERE character_id=" + N(c1)); };
    auto issue = [&](uint8_t k, uint32_t ttl, int64_t clock, CharacterFence& fence, TransferHash& hashOut) -> Error {
        clk.Set(clock);
        auto l = G.AcquireCharacterLease(c1, A, 1000);  // normal login by the source (Keep or new epoch)
        CHECK(l.ok());
        if (!l) return Error::Io;
        fence.epoch = l.value().epoch;
        auto cur = G.LoadCharacter(c1);
        CHECK(cur.ok());
        if (!cur) return Error::Io;
        TransferTicketIssue t;
        t.transferId.fill(k); t.transferId[15] = 0x5a;
        t.ticketHash.fill(uint8_t(k + 1)); t.ticketHash[0] = 0xEE;
        t.destination = {7, cur.value().mapId == 2 ? 3u : 2u, 70};
        t.x = 5.5f; t.y = 6.5f; t.ttlMs = ttl;
        hashOut = t.ticketHash;
        CharacterOp op;
        op.opId = 0x70000 + k; op.fingerprint = 0x7700 + k;
        CHECK(G.ArmNextOp(op));
        return G.IssueTransferTicket(cur.value(), fence, t).error();
    };
    TransferHash h1{}, h2{};
    const int64_t ticketsBefore = ticketRows();
    CHECK(issue(1, kTicket, kMax - kTicket, f, h1) == Error::Ok);  // now + ttl == INT64_MAX
    CHECK(ticketRows() == ticketsBefore + 1);
    CHECK(sql.scalar("SELECT MAX(expires_db_ms) FROM transfer_tickets WHERE character_id=" + N(c1)) == kMax);
    const auto afterFirst = G.LoadCharacter(c1);
    CHECK(afterFirst.ok());
    for (int64_t bad : {kMax - kTicket + 1, int64_t(0), int64_t(-1)}) {
        // The source login runs at a valid clock; only the issue itself sees the bad clock. The source lease stays
        // valid under it (expiry > bad), so the refusal comes from the ticket expiry check.
        clk.Set(kMax - kTicket);
        auto l = G.AcquireCharacterLease(c1, A, 1000);
        CHECK(l.ok());
        if (!l) return;
        f.epoch = l.value().epoch;
        auto cur = G.LoadCharacter(c1);
        CHECK(cur.ok());
        if (!cur) return;
        TransferTicketIssue t;
        t.transferId.fill(9); t.transferId[15] = uint8_t(bad & 0x7f);
        t.ticketHash.fill(9); t.ticketHash[1] = uint8_t(bad & 0x7f);
        t.destination = {7, cur.value().mapId == 2 ? 3u : 2u, 70};
        t.ttlMs = kTicket;
        CharacterOp op;
        op.opId = 0x79000 + uint64_t(bad & 0xff); op.fingerprint = 0x7900;
        CHECK(G.ArmNextOp(op));
        clk.Set(bad);
        CHECK(G.IssueTransferTicket(cur.value(), f, t).error() == Error::Io);
        CHECK(ticketRows() == ticketsBefore + 1);  // no ticket row
        auto after = G.LoadCharacter(c1);          // the map move rolled back with it
        CHECK(after.ok() && afterFirst.ok() && after.value().mapId == afterFirst.value().mapId &&
              after.value().dataVersion == afterFirst.value().dataVersion);
    }

    // ---- claim: the claimed session's lease expiry = now + lease ttl
    clk.Set(kMax - kTtl);
    CHECK(issue(2, kTicket, kMax - kTicket, f, h2) == Error::Ok);  // fresh ticket (source login invalidated #1)
    // The issue itself released the source lease (epoch + 1), so the claim is not LeaseHeld.
    auto dest = G.LoadCharacter(c1);
    CHECK(dest.ok());
    if (!dest) return;
    TransferClaim cl;
    cl.ticketHash = h2; cl.clientAttempt.fill(0x33); cl.clientAttempt[0] = 0xA7;
    cl.destination = {7, uint32_t(dest.value().mapId), 70};
    const int64_t releasedExp = leaseExp(c1);
    const int64_t releasedRows = leaseRows(c1);
    clk.Set(kMax - kTtl + 1);
    CHECK(G.ClaimTransferTicket(cl, T, kTtl).error() == Error::Io);  // one past the boundary
    CHECK(leaseExp(c1) == releasedExp && leaseRows(c1) == releasedRows);  // no lease write
    for (int64_t bad : {int64_t(0), int64_t(-1)}) {
        // Zero / negative clock: refused before the lease write (the released row may already answer LeaseHeld
        // under such a clock; either way nothing is written).
        clk.Set(bad);
        CHECK(!G.ClaimTransferTicket(cl, T, kTtl).ok());
        CHECK(leaseExp(c1) == releasedExp && leaseRows(c1) == releasedRows);
    }
    clk.Set(kMax - kTtl);
    auto claimed = G.ClaimTransferTicket(cl, T, kTtl);  // now + ttl == INT64_MAX
    CHECK(claimed.ok() && claimed.value().lease.expiresAtMs == kMax);
    CHECK(leaseExp(c1) == kMax);
}

} // namespace exptest
