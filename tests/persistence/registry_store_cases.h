#pragma once
// Registry storage acceptance cases shared by registry_store_tests (SQLite) and pg_registry_store_tests (PostgreSQL).
// Owner: Claude. Contract: docs/design/registry-storage.md. Two Registry stores + two world stores on ONE database
// stand in for two Registry providers / two Map hosts.
#include "IWorldStore.h"
#include "RegistryStoreCommon.h"

#include <chrono>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>

namespace regtest {

using namespace mmo;
using namespace mmo::store;
using namespace mmo::services;

inline int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++regtest::g_pass; else { ++regtest::g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

template <typename T> bool Ok(const WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> WErr Err(const WResult<T>& r) { return Ok(r) ? WErr::Ok : std::get<WErr>(r); }
template <typename T> const T& V(const WResult<T>& r) { return std::get<T>(r); }

inline void Sleep(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

inline AuthenticatedPeer Peer(uint64_t node, uint64_t boot, ControlRole role) { return AuthenticatedPeer{node, boot, role}; }
inline RegisterNode Reg(ControlRole role, uint16_t port, uint32_t capacity = 100)
{
    RegisterNode m;
    m.role = role;
    m.endpoint.family = 4;
    m.endpoint.port = port;
    m.endpoint.address = {10, 0, 0, 1};
    m.capacity = capacity;
    return m;
}
inline mmo::services::Heartbeat Hb(uint64_t epoch, uint64_t counter, bool ready = true, bool draining = false, uint32_t players = 5)
{
    mmo::services::Heartbeat h;
    h.registrationEpoch = epoch; h.counter = counter; h.players = players; h.tickP99Us = 900; h.ingressPermille = 10;
    h.ready = ready; h.draining = draining;
    return h;
}
inline ResolveRegion Rr(const RegionKey& k) { return ResolveRegion{ControlRegion{k.world, k.map, k.region}}; }

// Raw SQL access for setup/inspection: exec(sql) -> ok; scalar(sql) -> first column of first row, or -1.
struct Sql {
    std::function<bool(const std::string&)> exec;
    std::function<int64_t(const std::string&)> scalar;
    std::function<int64_t()> nowMs;  // R-30: the store's own DB clock, for gate diagnostics
};

// heartbeatFreshMs of both stores must be kHeartbeatFreshMs (R-30: 1500, so that a few store calls between a
// heartbeat and the Resolve that needs it stay fresh under ctest -j4 load; every sleep that waits out a TTL is
// >= TTL + 500 ms).
constexpr uint32_t kHeartbeatFreshMs = 1500;
inline void RunCases(registry::RegistryEngine& RA, registry::RegistryEngine& RB, IWorldStore& WA, IWorldStore& WB, const Sql& sql)
{
    constexpr auto Map = ControlRole::Map;
    constexpr auto Gw = ControlRole::Gateway;
    const uint64_t N = 10, G = 20;
    const RegionKey R{1, 1, 1}, R2{1, 1, 2}, R3{1, 1, 3};

    // ---- policy / admission prerequisites
    CHECK(RA.Register(Peer(N, 1001, Map), {1, 1}, Reg(Map, 7001)).status == WireStatus::Unauthorized);  // no policy
    CHECK(RA.SetPolicy(N, Map, true) == WErr::Ok);
    CHECK(RA.Register(Peer(N, 1001, Map), {1, 1}, Reg(Map, 7001)).status == WireStatus::Unauthorized);  // no admission
    CHECK(RA.IssueAdmission(N, 1001, 1, Map, 0, 60000) == WErr::Ok);
    CHECK(RA.IssueAdmission(N, 1002, 2, Map, 0, 60000) == WErr::Ok);
    CHECK(RA.IssueAdmission(N, 1009, 2, Map, 0, 60000) == WErr::Conflict);  // grant id unique
    CHECK(RA.IssueAdmission(99, 1, 3, Map, 0, 60000) == WErr::NotFound);    // unknown node (no policy)
    CHECK(RA.Register(Peer(N, 1001, Gw), {1, 2}, Reg(Gw, 7001)).status == WireStatus::Unauthorized);  // role not authorized
    {   // expired admission
        CHECK(RA.IssueAdmission(N, 1005, 5, Map, 0, 1) == WErr::Ok);
        Sleep(20);
        CHECK(RA.Register(Peer(N, 1005, Map), {1, 3}, Reg(Map, 7001)).status == WireStatus::Unauthorized);
    }

    // ---- two providers race two admissions (both expecting epoch 0): exactly one registration epoch
    RegisterNodeResult ra, rb;
    {
        std::thread a([&] { ra = RA.Register(Peer(N, 1001, Map), {2, 1}, Reg(Map, 7001)); });
        std::thread b([&] { rb = RB.Register(Peer(N, 1002, Map), {2, 2}, Reg(Map, 7002)); });
        a.join();
        b.join();
    }
    CHECK((ra.status == WireStatus::Ok) != (rb.status == WireStatus::Ok));
    const bool aWon = ra.status == WireStatus::Ok;
    const auto& win = aWon ? ra : rb;
    const auto& lose = aWon ? rb : ra;
    CHECK(win.registrationEpoch && *win.registrationEpoch == 1);
    CHECK(lose.status == WireStatus::StaleEpoch);
    CHECK(sql.scalar("SELECT registration_epoch FROM registry_nodes WHERE node_id=10") == 1);
    CHECK(sql.scalar("SELECT COUNT(*) FROM registry_boots WHERE node_id=10") == 1);
    const uint64_t W = aWon ? 1001 : 1002, L = aWon ? 1002 : 1001;
    const uint16_t wPort = aWon ? 7001 : 7002;
    const RegistryRequestId wId = aWon ? RegistryRequestId{2, 1} : RegistryRequestId{2, 2};
    const auto pW = Peer(N, W, Map);

    // ---- RequestId replay vs conflict; same boot re-register
    auto rep = RB.Register(pW, wId, Reg(Map, wPort));
    CHECK(rep.status == WireStatus::Ok && rep.registrationEpoch && *rep.registrationEpoch == 1);
    CHECK(RB.Register(pW, wId, Reg(Map, 7999)).status == WireStatus::Conflict);              // different content
    CHECK(RB.Register(Peer(N, L, Map), wId, Reg(Map, wPort)).status == WireStatus::Conflict); // different identity
    auto same = RA.Register(pW, {2, 9}, Reg(Map, wPort));
    CHECK(same.status == WireStatus::Ok && *same.registrationEpoch == 1);                    // no new generation
    CHECK(RA.Register(pW, {2, 10}, Reg(Map, 7999)).status == WireStatus::Conflict);          // cannot rewrite identity
    CHECK(RA.Register(Peer(N, L, Map), {2, 11}, Reg(Map, 7002)).status == WireStatus::StaleEpoch);  // loser's stale admission

    // ---- heartbeat ordering
    CHECK(RA.Heartbeat(pW, {3, 1}, Hb(1, 1)).status == WireStatus::Ok);
    CHECK(RB.Heartbeat(pW, {3, 1}, Hb(1, 1)).status == WireStatus::Ok);                      // replay
    CHECK(RB.Heartbeat(pW, {3, 1}, Hb(1, 1, true, false, 6)).status == WireStatus::Conflict); // same id, other content
    CHECK(RB.Heartbeat(pW, {3, 2}, Hb(1, 1)).status == WireStatus::Ok);                      // same counter, same payload
    CHECK(RB.Heartbeat(pW, {3, 3}, Hb(1, 1, true, false, 7)).status == WireStatus::Conflict); // same counter, other payload
    CHECK(RB.Heartbeat(pW, {3, 4}, Hb(2, 2)).status == WireStatus::StaleEpoch);              // wrong registration epoch
    CHECK(RB.Heartbeat(Peer(N, L, Map), {3, 5}, Hb(1, 2)).status == WireStatus::StaleEpoch); // not the active boot
    CHECK(RB.Heartbeat(pW, {3, 6}, Hb(1, 0)).status == WireStatus::InvalidInput);            // counter must be nonzero

    // ---- gateway registration (resolver)
    CHECK(RA.SetPolicy(G, Gw, true) == WErr::Ok);
    CHECK(RA.IssueAdmission(G, 2001, 20, Gw, 0, 60000) == WErr::Ok);
    const auto pG = Peer(G, 2001, Gw);
    CHECK(RA.Register(pG, {4, 1}, Reg(Gw, 8001)).status == WireStatus::Ok);

    // ---- equal-counter heartbeat with a FRESH RequestId still binds that id (fingerprint), across connections
    CHECK(RA.Heartbeat(pG, {9, 1}, Hb(1, 1)).status == WireStatus::Ok);
    CHECK(RB.Heartbeat(pG, {9, 2}, Hb(1, 1)).status == WireStatus::Ok);                 // fresh id, same counter+payload
    CHECK(RA.Heartbeat(pG, {9, 2}, Hb(1, 2)).status == WireStatus::Conflict);           // reuse with other content
    CHECK(RA.Heartbeat(pG, {9, 2}, Hb(1, 1, true, false, 9)).status == WireStatus::Conflict);
    CHECK(RA.Resolve(pG, {9, 2}, 1, Rr(R)).status == WireStatus::Conflict);             // reuse as another operation
    CHECK(RA.Register(pG, {9, 2}, Reg(Gw, 8001)).status == WireStatus::Conflict);
    CHECK(RA.Heartbeat(pG, {9, 2}, Hb(1, 1)).status == WireStatus::Ok);                 // identical replay

    // ---- world enforcement: only the active Map boot gets leases
    CHECK(Err(WA.Acquire(R, {77, 1}, 3000)) == WErr::NotOwner);    // no registry entry
    CHECK(Err(WA.Acquire(R, {G, 2001}, 3000)) == WErr::NotOwner);  // not a Map node
    CHECK(Err(WA.Acquire(R, {N, L}, 3000)) == WErr::NotOwner);     // not the active boot
    auto lw = WA.Acquire(R, {N, W}, 3000);
    CHECK(Ok(lw) && V(lw).epoch == 1);
    const Fence fW{R, {N, W}, 1};
    CHECK(Ok(WA.Append(fW, {100, 1}, 0, {{0, 0, 10, "spawn"}}, {})));

    // Resolve before proof: refusal, never an invented owner.
    CHECK(RB.Resolve(pG, {5, 1}, 1, Rr(R)).status == WireStatus::RetryLater);
    CHECK(RB.Resolve(pG, {5, 2}, 1, Rr(R3)).status == WireStatus::NotFound);   // no lease at all
    CHECK(RB.Resolve(pG, {5, 1}, 1, Rr(R2)).status == WireStatus::Conflict);   // same id, other region
    CHECK(RB.Resolve(pG, {5, 3}, 2, Rr(R)).status == WireStatus::StaleEpoch);  // caller's epoch is not current
    CHECK(RB.Resolve(Peer(G, 2002, Gw), {5, 4}, 1, Rr(R)).status == WireStatus::StaleEpoch);

    // Ready proof fencing.
    CHECK(RA.PublishReadyProof(fW, 2, 1, 2000) == WErr::StaleEpoch);                  // wrong registration epoch
    CHECK(RA.PublishReadyProof(Fence{R, {N, W}, 2}, 1, 1, 2000) == WErr::StaleEpoch); // wrong owner epoch
    CHECK(RA.PublishReadyProof(Fence{R, {N, L}, 1}, 1, 1, 2000) == WErr::NotOwner);   // not the active boot
    CHECK(RA.PublishReadyProof(fW, 1, 2, 2000) == WErr::InvalidInput);                // beyond committed sequence
    CHECK(RA.PublishReadyProof(fW, 1, 1, 2000) == WErr::Ok);
    auto res = RB.Resolve(pG, {5, 1}, 1, Rr(R));  // same RequestId as the earlier refusal: recomputed, now Ok
    CHECK(res.status == WireStatus::Ok && res.ownerNode == N && res.ownerBoot == W && res.ownerEpoch == 1u &&
          res.committedSequence == 1u && res.endpoint && res.endpoint->port == wPort && res.ready == true &&
          res.leaseRemainingMs && *res.leaseRemainingMs > 0 && *res.leaseRemainingMs <= 3000 &&
          res.proofRemainingMs && *res.proofRemainingMs > 0 && *res.proofRemainingMs <= 2000);
    CHECK(RB.Resolve(pG, {5, 1}, 1, Rr(R)).status == WireStatus::Ok);  // replay recomputes again

    // Proof expiry is capped by the lease and NOT extended by Renew.
    const int64_t proofExp = sql.scalar("SELECT expires_db_ms FROM region_ready_proof WHERE region_id=1");
    const int64_t leaseExp = sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE region_id=1");
    CHECK(proofExp > 0 && proofExp <= leaseExp);
    CHECK(Ok(WA.Renew(fW, 5000)));
    CHECK(sql.scalar("SELECT expires_db_ms FROM region_ready_proof WHERE region_id=1") == proofExp);

    // Draining or not-ready heartbeat stops routing; a newer counter restores it.
    CHECK(RA.Heartbeat(pW, {3, 10}, Hb(1, 3, true, true)).status == WireStatus::Ok);
    CHECK(RB.Resolve(pG, {5, 5}, 1, Rr(R)).status == WireStatus::RetryLater);
    CHECK(RA.Heartbeat(pW, {3, 11}, Hb(1, 4)).status == WireStatus::Ok);
    CHECK(RB.Resolve(pG, {5, 6}, 1, Rr(R)).status == WireStatus::Ok);

    // ---- heartbeat replay does NOT extend health (heartbeatFreshMs = kHeartbeatFreshMs)
    // R-30: Resolve has three independent RetryLater gates (lease, heartbeat freshness, proof). Isolate the
    // heartbeat gate: lease and proof are pushed far into the future first (Renew alone does not extend the proof,
    // asserted above), so the outcomes below depend only on health. Proof expiry has its own phase further down.
    CHECK(Ok(WA.Renew(fW, 60000)));
    CHECK(RA.PublishReadyProof(fW, 1, 1, 60000) == WErr::Ok);
    auto gates = [&](const char* at) {  // diagnostic: DB clock vs. every gate of region 1 / node W
        const int64_t now = sql.nowMs();
        std::printf("  [%s] dbNow=%lld proofExp=%lld leaseExp=%lld lastHeartbeat=%lld freshMs=%u\n", at, (long long)now,
                    (long long)sql.scalar("SELECT expires_db_ms FROM region_ready_proof WHERE region_id=1"),
                    (long long)sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE region_id=1"),
                    (long long)sql.scalar("SELECT last_heartbeat_db_ms FROM registry_nodes WHERE node_id=" + std::to_string(N)),
                    kHeartbeatFreshMs);
    };
    Sleep(static_cast<int>(kHeartbeatFreshMs) + 500);
    {
        const auto st = RB.Resolve(pG, {5, 7}, 1, Rr(R)).status;
        CHECK(st == WireStatus::RetryLater);  // stale health
        // Negative control: at the refusal the lease and proof are still live by the DB clock, so the refusal can only
        // come from the stale heartbeat; and the heartbeat really is older than heartbeatFreshMs.
        const int64_t now = sql.nowMs();
        const bool liveLeaseProof = sql.scalar("SELECT expires_db_ms FROM region_ready_proof WHERE region_id=1") > now &&
                                    sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE region_id=1") > now;
        const bool staleHb = now - sql.scalar("SELECT last_heartbeat_db_ms FROM registry_nodes WHERE node_id=" + std::to_string(N)) >
                             int64_t(kHeartbeatFreshMs);
        CHECK(liveLeaseProof && staleHb);
        if (st != WireStatus::RetryLater || !liveLeaseProof || !staleHb) gates("stale-health");
    }
    CHECK(RA.Heartbeat(pW, {3, 11}, Hb(1, 4)).status == WireStatus::Ok);        // replayed request id
    CHECK(RA.Heartbeat(pW, {3, 12}, Hb(1, 4)).status == WireStatus::Ok);        // equal counter + payload
    CHECK(RB.Resolve(pG, {5, 7}, 1, Rr(R)).status == WireStatus::RetryLater);  // still stale
    CHECK(RA.Heartbeat(pW, {3, 13}, Hb(1, 3)).status == WireStatus::Conflict);  // older counter
    CHECK(RA.Heartbeat(pW, {3, 14}, Hb(1, 5)).status == WireStatus::Ok);
    {
        const auto st = RB.Resolve(pG, {5, 7}, 1, Rr(R)).status;
        CHECK(st == WireStatus::Ok);
        if (st != WireStatus::Ok) gates("fresh-counter-restores");
    }

    // ---- recovery barrier: events of an older epoch after replayed_through -> no proof
    CHECK(Ok(WA.Acquire(R2, {N, W}, 3000)));
    CHECK(Ok(WA.Append(Fence{R2, {N, W}, 1}, {101, 1}, 0, {{0, 0, 1, "a"}, {0, 0, 1, "b"}}, {})));
    CHECK(Ok(WA.Release(Fence{R2, {N, W}, 1})));
    auto l2 = WA.Acquire(R2, {N, W}, 3000);
    CHECK(Ok(l2) && V(l2).epoch == 2 && V(l2).committedSeq == 2);
    const Fence f2{R2, {N, W}, 2};
    CHECK(RA.PublishReadyProof(f2, 1, 1, 2000) == WErr::Conflict);  // barrier (seq 2 of epoch 1) not reached
    CHECK(RB.Resolve(pG, {5, 8}, 1, Rr(R2)).status == WireStatus::RetryLater);
    CHECK(Ok(WA.Append(f2, {101, 2}, 2, {{0, 0, 1, "c"}}, {})));
    CHECK(RA.PublishReadyProof(f2, 1, 2, 2000) == WErr::Ok);  // own-epoch events after the barrier are fine
    CHECK(RB.Resolve(pG, {5, 8}, 1, Rr(R2)).status == WireStatus::Ok);

    // ---- delayed older admission (bound to epoch 0) cannot retire the epoch-1 boot
    CHECK(RA.IssueAdmission(N, 1004, 40, Map, 0, 60000) == WErr::Ok);
    CHECK(RA.Register(Peer(N, 1004, Map), {6, 1}, Reg(Map, 7004)).status == WireStatus::StaleEpoch);
    CHECK(sql.scalar("SELECT active_boot FROM registry_nodes WHERE node_id=10") == int64_t(W));

    // ---- boot replacement: Register commit revokes the old boot's leases and proofs
    // Character leases (schema v5): one held by the boot about to be retired, one by another node's boot.
    CHECK(sql.exec("INSERT INTO accounts(id, username, password_hash) VALUES (9001, 'reg_lease_acct', 'x')"));
    CHECK(sql.exec("INSERT INTO characters(id, account_id, name, class_id) VALUES (9001, 9001, 'RegLeaseA', 0)"));
    CHECK(sql.exec("INSERT INTO characters(id, account_id, name, class_id) VALUES (9002, 9001, 'RegLeaseB', 0)"));
    CHECK(sql.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (9001, " +
                   std::to_string(N) + ", " + std::to_string(W) + ", 3, 4000000000000000)"));
    CHECK(sql.exec("INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms) VALUES (9002, 77, 7700, 1, 4000000000000000)"));
    CHECK(Ok(WB.Append(fW, {100, 2}, 1, {{0, 0, 11, "before-register"}}, {})));  // committed before Register: stays
    CHECK(RA.IssueAdmission(N, 1003, 41, Map, 1, 60000) == WErr::Ok);
    const auto pN = Peer(N, 1003, Map);
    auto r2 = RB.Register(pN, {6, 2}, Reg(Map, 7003));
    CHECK(r2.status == WireStatus::Ok && r2.registrationEpoch && *r2.registrationEpoch == 2);
    CHECK(sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE region_id=1") == 0);
    CHECK(sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE region_id=2") == 0);
    CHECK(sql.scalar("SELECT COUNT(*) FROM region_ready_proof WHERE owner_boot=" + std::to_string(W)) == 0);
    CHECK(sql.scalar("SELECT COUNT(*) FROM registry_boots WHERE node_id=10 AND retired_db_ms IS NOT NULL") == 1);
    CHECK(sql.scalar("SELECT last_heartbeat_db_ms FROM registry_nodes WHERE node_id=10") == 0);  // health cleared
    // Retired boot's character leases expired in the same transaction (epoch kept: the next owner gets epoch+1);
    // another node's lease is untouched.
    CHECK(sql.scalar("SELECT expires_db_ms FROM character_leases WHERE character_id=9001") == 0);
    CHECK(sql.scalar("SELECT epoch FROM character_leases WHERE character_id=9001") == 3);
    CHECK(sql.scalar("SELECT expires_db_ms FROM character_leases WHERE character_id=9002") == 4000000000000000LL);
    // Old owner after the Register commit: every write and lease operation fails.
    CHECK(Err(WA.Append(fW, {100, 3}, 2, {{0, 0, 12, "late"}}, {})) == WErr::ExpiredLease);
    CHECK(Err(WA.Renew(fW, 3000)) == WErr::NotOwner);                // enforcement: retired boot
    CHECK(Err(WA.Acquire(R3, {N, W}, 3000)) == WErr::NotOwner);
    CHECK(RA.PublishReadyProof(fW, 1, 2, 2000) == WErr::NotOwner);
    CHECK(sql.scalar("SELECT committed_seq FROM world_regions WHERE region_id=1") == 2);  // pre-Register write kept
    // Retired boot never re-registers, not even by replaying its original successful request.
    CHECK(RA.Register(pW, wId, Reg(Map, wPort)).status == WireStatus::StaleEpoch);
    CHECK(RA.Register(pW, {6, 3}, Reg(Map, wPort)).status == WireStatus::StaleEpoch);
    CHECK(RA.IssueAdmission(N, W, 42, Map, 2, 60000) == WErr::Conflict);  // one admission per boot, ever
    CHECK(sql.exec("DELETE FROM registry_boot_admissions WHERE boot_id=" + std::to_string(W)));
    CHECK(RA.IssueAdmission(N, W, 42, Map, 2, 60000) == WErr::Ok);  // even a fresh, correctly bound admission
    CHECK(RA.Register(pW, {6, 4}, Reg(Map, wPort)).status == WireStatus::StaleEpoch);
    CHECK(RA.Heartbeat(pW, {3, 15}, Hb(1, 6)).status == WireStatus::StaleEpoch);
    CHECK(RA.Heartbeat(pW, {3, 14}, Hb(1, 5)).status == WireStatus::StaleEpoch);  // replay of a past success

    // Old proof is not routable; the same Resolve RequestId never replays the old route.
    CHECK(RB.Resolve(pG, {5, 7}, 1, Rr(R)).status == WireStatus::RetryLater);
    auto ln = WB.Acquire(R, {N, 1003}, 3000);
    CHECK(Ok(ln) && V(ln).epoch == 2 && V(ln).committedSeq == 2);
    const Fence fN{R, {N, 1003}, 2};
    CHECK(RB.Resolve(pG, {5, 7}, 1, Rr(R)).status == WireStatus::RetryLater);  // no proof for the new owner yet
    CHECK(RB.Heartbeat(pN, {7, 1}, Hb(2, 1)).status == WireStatus::Ok);
    CHECK(RB.PublishReadyProof(fN, 2, 1, 1500) == WErr::Conflict);  // barrier: seq 2 written by epoch 1
    CHECK(RB.PublishReadyProof(fN, 2, 2, 1500) == WErr::Ok);
    auto rn = RA.Resolve(pG, {5, 1}, 1, Rr(R));  // the very first RequestId again
    CHECK(rn.status == WireStatus::Ok && rn.ownerBoot == 1003u && rn.ownerEpoch == 2u && rn.endpoint &&
          rn.endpoint->port == 7003 && rn.proofRemainingMs && *rn.proofRemainingMs <= 1500);
    // Expiry after a successful Resolve: the same RequestId returns fresh (refused) state.
    Sleep(2000);  // > proof TTL 1500
    CHECK(RB.Heartbeat(pN, {7, 2}, Hb(2, 2)).status == WireStatus::Ok);  // health fresh; only the proof expired
    CHECK(RA.Resolve(pG, {5, 1}, 1, Rr(R)).status == WireStatus::RetryLater);

    // ---- policy disable revokes immediately
    CHECK(RB.PublishReadyProof(fN, 2, 2, 2000) == WErr::Ok);
    CHECK(RA.Resolve(pG, {5, 9}, 1, Rr(R)).status == WireStatus::Ok);
    CHECK(RA.SetPolicy(N, Map, false) == WErr::Ok);
    CHECK(sql.scalar("SELECT lease_expires_ms FROM world_regions WHERE region_id=1") == 0);
    CHECK(RA.Resolve(pG, {5, 10}, 1, Rr(R)).status == WireStatus::RetryLater);
    CHECK(Err(WB.Renew(fN, 3000)) == WErr::NotOwner);
    CHECK(RB.Heartbeat(pN, {7, 3}, Hb(2, 3)).status == WireStatus::Unauthorized);

    // ---- epoch overflow is refused, never wrapped
    CHECK(RA.SetPolicy(30, Map, true) == WErr::Ok);
    CHECK(sql.exec("UPDATE registry_nodes SET registration_epoch=9223372036854775807 WHERE node_id=30"));
    CHECK(RA.IssueAdmission(30, 3001, 50, Map, 9223372036854775807ULL, 60000) == WErr::Ok);
    CHECK(RA.Register(Peer(30, 3001, Map), {8, 1}, Reg(Map, 7300)).status == WireStatus::Conflict);
    CHECK(RA.Heartbeat(pG, {8, 2}, Hb(1, 9223372036854775808ULL)).status == WireStatus::InvalidInput);
    CHECK(!sql.exec("UPDATE registry_nodes SET last_counter=-1 WHERE node_id=30"));  // CHECK constraint
}

// Run on a NEW store instance (reopened connection) after RunCases: the fingerprint of {9,2} persisted.
inline void RunReopenCases(registry::RegistryEngine& R)
{
    const auto pG = Peer(20, 2001, ControlRole::Gateway);
    CHECK(R.Heartbeat(pG, {9, 2}, Hb(1, 2)).status == WireStatus::Conflict);
    CHECK(R.Resolve(pG, {9, 2}, 1, Rr(RegionKey{1, 1, 1})).status == WireStatus::Conflict);
    CHECK(R.Heartbeat(pG, {9, 2}, Hb(1, 1)).status == WireStatus::Ok);
}

} // namespace regtest
