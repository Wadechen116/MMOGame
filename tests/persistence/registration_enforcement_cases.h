#pragma once
// Registration enforcement contract (StoreOptions::requireRegistration), shared by registration_enforcement_tests
// (SQLite) and pg_registration_enforcement_tests (PostgreSQL). Owner: Claude.
// Stores come from the StoreFactory overloads with StoreOptions, so the factory wiring is covered too.
#include "GameStore.h"
#include "IWorldStore.h"
#include "StoreFactory.h"
#include "registry_store_cases.h"  // CHECK, Peer, Reg, Sql, Ok/Err

#include <string>

namespace enftest {

using namespace mmo;
using namespace mmo::store;
using namespace mmo::services;
using regtest::Err;
using regtest::Ok;
using regtest::Peer;
using regtest::Reg;

template <typename T> persist::Error PErr(const persist::Result<T>& r) { return r.error(); }

// G/W: enforcement ON; Goff/Woff: enforcement OFF (old overload). All on one database.
inline void Run(registry::RegistryEngine& R, persist::IGameStore& G, IWorldStore& W, persist::IGameStore& Goff,
                IWorldStore& Woff, IReadyProofPublisher& P, const regtest::Sql& sql)
{
    using persist::Error;
    constexpr auto Map = ControlRole::Map;
    const uint64_t N = 60, B1 = 6001, B2 = 6002;
    const uint32_t ttl = 60000;  // every refusal below happens long before any TTL
    auto acct = G.CreateAccount("enf_acct", "secret1");
    CHECK(acct.ok());
    if (!acct.ok()) return;
    persist::CharacterId c[4] = {};
    const char* names[4] = {"EnfA", "EnfB", "EnfC", "EnfD"};
    for (int i = 0; i < 4; i++) {
        auto r = G.CreateCharacter(acct.value(), names[i], 0);
        CHECK(r.ok());
        if (!r.ok()) return;
        c[i] = r.value();
    }
    auto leaseRows = [&](persist::CharacterId id) {
        return sql.scalar("SELECT COUNT(*) FROM character_leases WHERE character_id=" + std::to_string(id));
    };
    auto regionRows = [&](uint64_t region) {
        return sql.scalar("SELECT COUNT(*) FROM world_regions WHERE world_id=6 AND region_id=" + std::to_string(region) +
                          " AND owner_node<>0");
    };
    const RegionKey R1{6, 1, 1}, R2{6, 1, 2}, R3{6, 1, 3};
    auto charRows = [&](const std::string& name) {
        return sql.scalar("SELECT COUNT(*) FROM characters WHERE name='" + name + "'");
    };
    // CreateCharacterAs: refused with Unregistered and NO characters row while `who` is not authorized.
    auto createRefused = [&](const std::string& name, NodeIdentity who) {
        CHECK(PErr(G.CreateCharacterAs(acct.value(), name, 0, who)) == Error::Unregistered);
        CHECK(charRows(name) == 0);
    };

    // ---- unregistered node (no registry row at all): refused, nothing written
    CHECK(PErr(G.AcquireCharacterLease(c[0], {N, B1}, ttl)) == Error::Unregistered);
    CHECK(Err(W.Acquire(R1, {N, B1}, ttl)) == WErr::NotOwner);
    CHECK(leaseRows(c[0]) == 0);
    CHECK(regionRows(1) == 0);
    createRefused("EnfNew0", {N, B1});
    // policy row only (never registered): still refused
    CHECK(R.SetPolicy(N, Map, true) == WErr::Ok);
    CHECK(PErr(G.AcquireCharacterLease(c[0], {N, B1}, ttl)) == Error::Unregistered);
    CHECK(leaseRows(c[0]) == 0);
    createRefused("EnfNew1", {N, B1});

    // ---- registered active boot: Ok (character + region), renew Ok
    CHECK(R.IssueAdmission(N, B1, 600, Map, 0, 60000) == WErr::Ok);
    CHECK(R.Register(Peer(N, B1, Map), {60, 1}, Reg(Map, 7600)).status == WireStatus::Ok);
    auto l0 = G.AcquireCharacterLease(c[0], {N, B1}, ttl);
    CHECK(l0.ok() && l0.value().epoch == 1);
    auto w1 = W.Acquire(R1, {N, B1}, ttl);
    CHECK(Ok(w1));
    const persist::CharacterFence f0{c[0], {N, B1}, 1};
    CHECK(G.RenewCharacterLease(f0, ttl).ok());
    CHECK(Ok(W.Renew(Fence{R1, {N, B1}, 1}, ttl)));
    {   // active boot creates; normal CreateCharacter errors keep their codes under enforcement
        auto nc = G.CreateCharacterAs(acct.value(), "EnfMade", 0, {N, B1});
        CHECK(nc.ok() && charRows("EnfMade") == 1);
        CHECK(PErr(G.CreateCharacterAs(acct.value(), "enfmade", 0, {N, B1})) == Error::NameTaken);
        CHECK(PErr(G.CreateCharacterAs(acct.value(), "X", 0, {N, B1})) == Error::InvalidInput);
        CHECK(PErr(G.CreateCharacterAs(acct.value() + 99999, "EnfOrphan", 0, {N, B1})) == Error::ForeignKey);
        CHECK(charRows("EnfOrphan") == 0);
    }
    createRefused("EnfNew2", {N, 6099});  // non-active boot
    // another (non-active) boot of the same node is refused
    CHECK(PErr(G.AcquireCharacterLease(c[1], {N, 6099}, ttl)) == Error::Unregistered);
    CHECK(Err(W.Acquire(R2, {N, 6099}, ttl)) == WErr::NotOwner);
    CHECK(leaseRows(c[1]) == 0);
    CHECK(regionRows(2) == 0);

    // ---- Register of a new boot retires B1: every acquire/renew by B1 refused immediately (before TTL)
    CHECK(R.IssueAdmission(N, B2, 601, Map, 1, 60000) == WErr::Ok);
    CHECK(R.Register(Peer(N, B2, Map), {60, 2}, Reg(Map, 7601)).status == WireStatus::Ok);
    const int64_t expAfterRevoke = sql.scalar("SELECT expires_db_ms FROM character_leases WHERE character_id=" + std::to_string(c[0]));
    CHECK(PErr(G.RenewCharacterLease(f0, ttl)) == Error::Unregistered);
    CHECK(PErr(G.AcquireCharacterLease(c[0], {N, B1}, ttl)) == Error::Unregistered);
    CHECK(PErr(G.AcquireCharacterLease(c[1], {N, B1}, ttl)) == Error::Unregistered);
    CHECK(Err(W.Renew(Fence{R1, {N, B1}, 1}, ttl)) == WErr::NotOwner);
    CHECK(Err(W.Acquire(R1, {N, B1}, ttl)) == WErr::NotOwner);
    CHECK(Err(W.Acquire(R2, {N, B1}, ttl)) == WErr::NotOwner);
    CHECK(sql.scalar("SELECT expires_db_ms FROM character_leases WHERE character_id=" + std::to_string(c[0])) == expAfterRevoke);
    CHECK(sql.scalar("SELECT epoch FROM character_leases WHERE character_id=" + std::to_string(c[0])) == 1);
    CHECK(leaseRows(c[1]) == 0);
    CHECK(regionRows(2) == 0);
    createRefused("EnfNew3", {N, B1});  // retired boot
    // the new boot takes over (epoch + 1)
    auto l0b = G.AcquireCharacterLease(c[0], {N, B2}, ttl);
    CHECK(l0b.ok() && l0b.value().epoch == 2);
    auto w1b = W.Acquire(R1, {N, B2}, ttl);
    CHECK(Ok(w1b) && regtest::V(w1b).epoch == 2);
    // ready proof through the DAL publisher (path A): bound to the registration epoch (B2 = 2) and the lease fence
    const Fence fR1{R1, {N, B2}, 2};
    CHECK(sql.scalar("SELECT COUNT(*) FROM region_ready_proof WHERE owner_node=60") == 0);
    CHECK(P.PublishReadyProof(fR1, 1, 0, 2000) == WErr::StaleEpoch);           // stale registration epoch
    CHECK(P.PublishReadyProof(Fence{R1, {N, B1}, 1}, 1, 0, 2000) == WErr::NotOwner);  // retired boot
    CHECK(sql.scalar("SELECT COUNT(*) FROM region_ready_proof WHERE owner_node=60") == 0);
    CHECK(P.PublishReadyProof(fR1, 2, 0, 2000) == WErr::Ok);
    CHECK(sql.scalar("SELECT COUNT(*) FROM region_ready_proof WHERE owner_node=60") == 1);

    // ---- policy refusal (node disabled): even the active boot is refused, nothing written
    CHECK(R.SetPolicy(N, Map, false) == WErr::Ok);
    CHECK(PErr(G.AcquireCharacterLease(c[2], {N, B2}, ttl)) == Error::Unregistered);
    CHECK(PErr(G.RenewCharacterLease({c[0], {N, B2}, 2}, ttl)) == Error::Unregistered);
    CHECK(Err(W.Acquire(R3, {N, B2}, ttl)) == WErr::NotOwner);
    CHECK(leaseRows(c[2]) == 0);
    CHECK(regionRows(3) == 0);
    CHECK(sql.scalar("SELECT epoch FROM character_leases WHERE character_id=" + std::to_string(c[0])) == 2);
    createRefused("EnfNew4", {N, B2});  // policy revoked
    // re-enabled: the active boot works again
    CHECK(R.SetPolicy(N, Map, true) == WErr::Ok);
    CHECK(G.AcquireCharacterLease(c[2], {N, B2}, ttl).ok());
    CHECK(G.CreateCharacterAs(acct.value(), "EnfNew4", 0, {N, B2}).ok());

    // ---- policy for another role (Gateway) never authorizes a Map lease
    CHECK(R.SetPolicy(61, ControlRole::Gateway, true) == WErr::Ok);
    CHECK(R.IssueAdmission(61, 6101, 610, ControlRole::Gateway, 0, 60000) == WErr::Ok);
    CHECK(R.Register(Peer(61, 6101, ControlRole::Gateway), {61, 1}, Reg(ControlRole::Gateway, 7610)).status == WireStatus::Ok);
    CHECK(PErr(G.AcquireCharacterLease(c[3], {61, 6101}, ttl)) == Error::Unregistered);
    CHECK(Err(W.Acquire(R3, {61, 6101}, ttl)) == WErr::NotOwner);
    CHECK(leaseRows(c[3]) == 0);
    createRefused("EnfNew5", {61, 6101});

    // ---- enforcement OFF: unchanged standalone behaviour for an unregistered node
    auto off = Goff.AcquireCharacterLease(c[3], {4242, 1}, ttl);
    CHECK(off.ok() && off.value().epoch == 1);
    CHECK(Goff.RenewCharacterLease({c[3], {4242, 1}, 1}, ttl).ok());
    CHECK(Goff.CreateCharacterAs(acct.value(), "EnfOff", 0, {4242, 1}).ok() && charRows("EnfOff") == 1);
    CHECK(Ok(Woff.Acquire(RegionKey{6, 2, 1}, {4242, 1}, ttl)));
}

} // namespace enftest
