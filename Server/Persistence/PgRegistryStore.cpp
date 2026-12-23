// PostgreSQL primitives of the persistent Registry. uint64 values are bit-cast into BIGINT (detail::S / detail::U).
#include "ExpiryClock.h"
#include "PgRegistryStore.h"

#include "PgWorldStore.h"  // ApplyPgSchema
#include "WorldStoreCommon.h"

#include <optional>

namespace mmo::store {

namespace {
using namespace detail;
using namespace registry;
using pg::Param;

constexpr const char* kNow = "SELECT (extract(epoch from clock_timestamp()) * 1000)::bigint";

Param P(uint64_t v) { return Param::I(S(v)); }
std::vector<Param> RegionParams(const RegionKey& r) { return {P(r.world), P(r.map), P(r.region)}; }
bool Bool(const pg::Result& r, int row, int col) { return r.Text(row, col) == "t"; }

class PgRegistryTx final : public RegistryTx {
public:
    explicit PgRegistryTx(pg::Conn& c) : c_(c) {}
    ~PgRegistryTx() override { Rollback(); }
    bool OwnershipLost() const override { return c_.OwnershipLost(); }  // v15 phase 3 C3c (sticky)

    bool Begin() override
    {
        tx_.reset();
        tx_.emplace(c_);
        if (!tx_->begun()) { tx_.reset(); return false; }
        return true;
    }
    bool Commit() override
    {
        if (!tx_) return false;
        const bool ok = tx_->Commit();
        tx_.reset();  // rolls back / resets the connection if COMMIT did not complete
        return ok;
    }
    void Rollback() override { tx_.reset(); }

    bool Now(int64_t& ms) override
    {
        auto r = c_.Exec(kNow);
        if (!r.Ok() || r.Rows() != 1) return false;
        ms = persist::expiry::ObserveDbClock(r.I(0, 0));
        return true;
    }
    bool LockNodes(const std::vector<uint64_t>& ids, bool exclusive, std::vector<NodeRow>& out) override
    {
        out.clear();
        const std::string sql = std::string("SELECT active_boot, registration_epoch, role, register_payload, last_heartbeat_db_ms,"
                                            " ready, draining, last_counter, last_heartbeat_payload FROM registry_nodes"
                                            " WHERE node_id=$1 ") + (exclusive ? "FOR UPDATE" : "FOR SHARE");
        for (uint64_t id : ids) {  // caller passes ids in ascending order
            auto r = c_.Exec(sql, {P(id)});
            if (!r.Ok()) return false;
            NodeRow n;
            n.node = id;
            if (r.Rows() == 1) {
                n.exists = true;
                n.activeBoot = U(r.I(0, 0)); n.registrationEpoch = U(r.I(0, 1)); n.role = int(r.I(0, 2));
                n.registerPayload = r.IsNull(0, 3) ? std::string() : r.Bytea(0, 3);
                n.lastHeartbeatDbMs = r.I(0, 4); n.ready = Bool(r, 0, 5); n.draining = Bool(r, 0, 6);
                n.lastCounter = U(r.I(0, 7));
                n.lastHeartbeatPayload = r.IsNull(0, 8) ? std::string() : r.Bytea(0, 8);
            }
            out.push_back(std::move(n));
        }
        return true;
    }
    bool EnsureNode(uint64_t node) override
    {
        return c_.Exec("INSERT INTO registry_nodes(node_id) VALUES($1) ON CONFLICT DO NOTHING", {P(node)}).Ok();
    }
    bool ReadPolicy(uint64_t node, PolicyRow& out) override
    {
        auto r = c_.Exec("SELECT authorized_role, enabled FROM registry_node_policy WHERE node_id=$1", {P(node)});
        if (!r.Ok()) return false;
        out = PolicyRow{};
        if (r.Rows() == 1) { out.exists = true; out.role = int(r.I(0, 0)); out.enabled = Bool(r, 0, 1); }
        return true;
    }
    bool WritePolicy(uint64_t node, int role, bool enabled) override
    {
        return c_.Exec("INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES($1,$2,$3)"
                       " ON CONFLICT(node_id) DO UPDATE SET authorized_role=excluded.authorized_role, enabled=excluded.enabled",
                       {P(node), Param::I(role), Param::T(enabled ? "true" : "false")})
            .Ok();
    }
    bool BootKnown(uint64_t node, uint64_t boot, bool& known) override
    {
        auto r = c_.Exec("SELECT 1 FROM registry_boots WHERE node_id=$1 AND boot_id=$2", {P(node), P(boot)});
        if (!r.Ok()) return false;
        known = r.Rows() > 0;
        return true;
    }
    bool ReadAdmission(uint64_t node, uint64_t boot, AdmissionRow& out) override
    {
        auto r = c_.Exec("SELECT authorized_role, expected_registration_epoch, expires_db_ms, consumed_epoch"
                         " FROM registry_boot_admissions WHERE node_id=$1 AND boot_id=$2 FOR UPDATE",
                         {P(node), P(boot)});
        if (!r.Ok()) return false;
        out = AdmissionRow{};
        if (r.Rows() == 1) {
            out.exists = true;
            out.role = int(r.I(0, 0)); out.expectedEpoch = U(r.I(0, 1)); out.expiresDbMs = r.I(0, 2);
            out.consumed = !r.IsNull(0, 3);
        }
        return true;
    }
    bool InsertAdmission(uint64_t node, uint64_t boot, uint64_t grant, int role, uint64_t expected, int64_t expires,
                         bool& duplicate) override
    {
        auto r = c_.Exec("INSERT INTO registry_boot_admissions(node_id, boot_id, grant_id, authorized_role,"
                         " expected_registration_epoch, expires_db_ms) VALUES($1,$2,$3,$4,$5,$6)",
                         {P(node), P(boot), P(grant), Param::I(role), P(expected), Param::I(expires)});
        if (r.Ok()) return true;
        duplicate = r.SqlState().rfind("23", 0) == 0;
        return false;
    }
    bool ConsumeAdmission(uint64_t node, uint64_t boot, uint64_t expected, uint64_t newEpoch, bool& changed) override
    {
        auto r = c_.Exec("UPDATE registry_boot_admissions SET consumed_epoch=$4 WHERE node_id=$1 AND boot_id=$2"
                         " AND expected_registration_epoch=$3 AND consumed_epoch IS NULL",
                         {P(node), P(boot), P(expected), P(newEpoch)});
        if (!r.Ok()) return false;
        changed = r.Affected() == 1;
        return true;
    }
    bool RetireBoot(uint64_t node, uint64_t boot, int64_t now) override
    {
        return c_.Exec("UPDATE registry_boots SET retired_db_ms=$3 WHERE node_id=$1 AND boot_id=$2 AND retired_db_ms IS NULL",
                       {P(node), P(boot), Param::I(now)})
            .Ok();
    }
    bool InsertBoot(uint64_t node, uint64_t boot, uint64_t epoch, int64_t now) override
    {
        return c_.Exec("INSERT INTO registry_boots(node_id, boot_id, registration_epoch, admitted_db_ms) VALUES($1,$2,$3,$4)",
                       {P(node), P(boot), P(epoch), Param::I(now)})
            .Ok();
    }
    bool SetRegistration(uint64_t node, uint64_t boot, uint64_t epoch, int role, const std::string& endpoint, uint32_t capacity,
                         const std::string& payload) override
    {
        auto r = c_.Exec("UPDATE registry_nodes SET active_boot=$2, registration_epoch=$3, role=$4, endpoint=$5, capacity=$6,"
                         " register_payload=$7, last_heartbeat_db_ms=0, players=0, tick_p99_us=0, ingress_permille=0,"
                         " ready=FALSE, draining=FALSE, last_counter=0, last_heartbeat_payload=NULL WHERE node_id=$1",
                         {P(node), P(boot), P(epoch), Param::I(role), Param::B(endpoint), Param::I(int64_t(capacity)),
                          Param::B(payload)});
        return r.Ok() && r.Affected() == 1;
    }
    bool RevokeBoot(uint64_t node, uint64_t boot) override
    {
        // Lock order: world_regions rows (key order) -> region_ready_proof rows (key order), then modify.
        if (!c_.Exec("SELECT 1 FROM world_regions WHERE owner_node=$1 AND owner_boot=$2"
                     " ORDER BY world_id, map_id, region_id FOR UPDATE", {P(node), P(boot)}).Ok())
            return false;
        if (!c_.Exec("UPDATE world_regions SET lease_expires_ms=0 WHERE owner_node=$1 AND owner_boot=$2", {P(node), P(boot)}).Ok())
            return false;
        if (!c_.Exec("SELECT 1 FROM region_ready_proof WHERE owner_node=$1 AND owner_boot=$2"
                     " ORDER BY world_id, map_id, region_id FOR UPDATE", {P(node), P(boot)}).Ok())
            return false;
        if (!c_.Exec("DELETE FROM region_ready_proof WHERE owner_node=$1 AND owner_boot=$2", {P(node), P(boot)}).Ok())
            return false;
        // Then character_leases rows (key order). No characters row is locked here: a lease row is never locked
        // before its characters row in any transaction, and this one waits only for lease rows, so no cycle.
        auto locked = c_.Exec("SELECT 1 FROM character_leases WHERE owner_node=$1 AND owner_boot=$2"
                              " ORDER BY character_id FOR UPDATE", {P(node), P(boot)});
        if (!locked.Ok()) return false;
        // v15 W1 per row, with a DB clock read after the lease locks above. Exact count: every locked target row
        // must be updated (0 is fine for a boot without leases); a skipped row fails the whole revoke (Io, rollback).
        auto w = c_.Exec("UPDATE character_leases SET party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN LEAST(expires_db_ms, (extract(epoch from clock_timestamp()) * 1000)::bigint) ELSE party_end_db_ms END, expires_db_ms=0"
                       " WHERE owner_node=$1 AND owner_boot=$2", {P(node), P(boot)});
        return w.Ok() && w.Affected() == int64_t(locked.Rows());
    }
    bool UpdateHeartbeat(uint64_t node, const services::Heartbeat& hb, const std::string& payload, int64_t now) override
    {
        auto r = c_.Exec("UPDATE registry_nodes SET last_heartbeat_db_ms=$2, players=$3, tick_p99_us=$4, ingress_permille=$5,"
                         " ready=$6, draining=$7, last_counter=$8, last_heartbeat_payload=$9 WHERE node_id=$1",
                         {P(node), Param::I(now), Param::I(int64_t(hb.players)), Param::I(int64_t(hb.tickP99Us)),
                          Param::I(hb.ingressPermille), Param::T(hb.ready ? "true" : "false"),
                          Param::T(hb.draining ? "true" : "false"), P(hb.counter), Param::B(payload)});
        return r.Ok() && r.Affected() == 1;
    }
    bool ReadLog(uint64_t hi, uint64_t lo, LogRow& out) override
    {
        auto r = c_.Exec("SELECT node_id, boot_id, role, message_type, request_payload, wire_status, response_payload"
                         " FROM registry_request_log WHERE request_hi=$1 AND request_lo=$2", {P(hi), P(lo)});
        if (!r.Ok()) return false;
        out = LogRow{};
        if (r.Rows() == 1) {
            out.exists = true;
            out.hi = hi; out.lo = lo;
            out.node = U(r.I(0, 0)); out.boot = U(r.I(0, 1)); out.role = int(r.I(0, 2)); out.messageType = int(r.I(0, 3));
            out.request = r.Bytea(0, 4); out.status = int(r.I(0, 5)); out.response = r.Bytea(0, 6);
        }
        return true;
    }
    bool InsertLog(const LogRow& l) override
    {
        // A concurrent insert of the same RequestId fails (unique violation) -> RetryLater; the retry then sees it.
        return c_.Exec("INSERT INTO registry_request_log(request_hi, request_lo, node_id, boot_id, role, message_type,"
                       " request_payload, wire_status, response_payload) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)",
                       {P(l.hi), P(l.lo), P(l.node), P(l.boot), Param::I(l.role), Param::I(l.messageType), Param::B(l.request),
                        Param::I(l.status), Param::B(l.response)})
            .Ok();
    }
    bool ReadLease(const RegionKey& k, bool lock, LeaseRow& out) override
    {
        auto r = c_.Exec(std::string("SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq FROM world_regions"
                                     " WHERE world_id=$1 AND map_id=$2 AND region_id=$3") + (lock ? " FOR SHARE" : ""),
                         RegionParams(k));
        if (!r.Ok()) return false;
        out = LeaseRow{};
        if (r.Rows() == 1) {
            out.exists = true;
            out.node = U(r.I(0, 0)); out.boot = U(r.I(0, 1)); out.epoch = U(r.I(0, 2)); out.expiresDbMs = r.I(0, 3);
            out.committedSeq = U(r.I(0, 4));
        }
        return true;
    }
    bool ReadProof(const RegionKey& k, bool lock, ProofRow& out) override
    {
        auto r = c_.Exec(std::string("SELECT owner_node, owner_boot, owner_epoch, registration_epoch, replayed_through, expires_db_ms"
                                     " FROM region_ready_proof WHERE world_id=$1 AND map_id=$2 AND region_id=$3") +
                             (lock ? " FOR SHARE" : ""),
                         RegionParams(k));
        if (!r.Ok()) return false;
        out = ProofRow{};
        if (r.Rows() == 1) {
            out.exists = true;
            out.ownerNode = U(r.I(0, 0)); out.ownerBoot = U(r.I(0, 1)); out.ownerEpoch = U(r.I(0, 2));
            out.registrationEpoch = U(r.I(0, 3)); out.replayedThrough = U(r.I(0, 4)); out.expiresDbMs = r.I(0, 5);
        }
        return true;
    }
    bool ForeignEventsAfter(const RegionKey& k, uint64_t afterSeq, uint64_t epoch, bool& any) override
    {
        auto p = RegionParams(k);
        p.push_back(P(afterSeq));
        p.push_back(P(epoch));
        auto r = c_.Exec("SELECT 1 FROM world_events WHERE world_id=$1 AND map_id=$2 AND region_id=$3 AND seq > $4"
                         " AND epoch <> $5 LIMIT 1", p);
        if (!r.Ok()) return false;
        any = r.Rows() > 0;
        return true;
    }
    bool UpsertProof(const RegionKey& k, const ProofRow& pr) override
    {
        auto p = RegionParams(k);
        for (uint64_t v : {pr.ownerNode, pr.ownerBoot, pr.ownerEpoch, pr.registrationEpoch, pr.replayedThrough}) p.push_back(P(v));
        p.push_back(Param::I(pr.expiresDbMs));
        return c_.Exec("INSERT INTO region_ready_proof(world_id, map_id, region_id, owner_node, owner_boot, owner_epoch,"
                       " registration_epoch, replayed_through, expires_db_ms) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9)"
                       " ON CONFLICT(world_id, map_id, region_id) DO UPDATE SET owner_node=excluded.owner_node,"
                       " owner_boot=excluded.owner_boot, owner_epoch=excluded.owner_epoch,"
                       " registration_epoch=excluded.registration_epoch, replayed_through=excluded.replayed_through,"
                       " expires_db_ms=excluded.expires_db_ms", p)
            .Ok();
    }

private:
    pg::Conn& c_;
    std::optional<pg::Tx> tx_;
};

} // namespace

PgRegistryStore::PgRegistryStore(std::unique_ptr<pg::Conn> c, RegistryOptions options, ExperienceProfile profile)
    : RegistryEngine(options), conn_(std::move(c)), profile_(profile), tx_(new PgRegistryTx(*conn_))
{
}

PgRegistryStore::~PgRegistryStore() { tx_.reset(); }

std::unique_ptr<PgRegistryStore> PgRegistryStore::Open(const std::string& conninfo, std::string& error, RegistryOptions options)
{
    return Open(conninfo, ExperienceProfile::Legacy, error, options);
}

std::unique_ptr<PgRegistryStore> PgRegistryStore::Open(const std::string& conninfo, ExperienceProfile profile,
                                                     std::string& error, RegistryOptions options)
{
    if (profile != ExperienceProfile::Legacy && profile != ExperienceProfile::Exp16) {
        error = "unknown registry experience profile";
        return nullptr;
    }
    if (profile == ExperienceProfile::Exp16 && !pg::testing::UncappedProfileOpenAllowed()) {
        error = pg::kUncappedProfileOpenRefused;
        return nullptr;
    }
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (profile == ExperienceProfile::Exp16) {
        if (!ValidatePgExp16Schema(*c, error)) return nullptr;
        c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgExp16Schema(reopened, why); });
    } else if (!ApplyPgSchema(*c, error)) return nullptr;
    return std::unique_ptr<PgRegistryStore>(new PgRegistryStore(std::move(c), options, profile));
}

std::unique_ptr<PgRegistryStore> PgRegistryStore::AdoptCapped(std::unique_ptr<pg::Conn> c, RegistryOptions options,
                                                            const pg::CapExpect* expected)
{
    std::string error;
    return AdoptCapped(std::move(c), ExperienceProfile::Legacy, error, options, expected);
}

std::unique_ptr<PgRegistryStore> PgRegistryStore::AdoptCapped(std::unique_ptr<pg::Conn> c, ExperienceProfile profile,
                                                            std::string& error, RegistryOptions options,
                                                            const pg::CapExpect* expected)
{
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why) || !c->Healthy() || !c->Idle()) {
        error = "registry adoption requires a healthy idle deployment-capped connection" + (why.empty() ? std::string() : ": " + why);
        return nullptr;
    }
    if (profile == ExperienceProfile::Legacy) {
        if (c->Fence()->maxVersion > kPgProductionSchemaVersion) {
            error = "Legacy registry adoption refuses a schema16 cap";
            return nullptr;
        }
    } else if (profile == ExperienceProfile::Exp16) {
        if (c->Fence()->minVersion != kPgExp16SchemaVersion || c->Fence()->maxVersion != kPgExp16SchemaVersion) {
            error = "Exp16 registry adoption requires an exact schema16 deployment cap";
            return nullptr;
        }
        if (!ValidatePgExp16Schema(*c, error)) return nullptr;
        c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgExp16Schema(reopened, why); });
    } else { error = "unknown registry experience profile"; return nullptr; }
    return std::unique_ptr<PgRegistryStore>(new PgRegistryStore(std::move(c), options, profile));
}

std::unique_ptr<PgRegistryStore> PgRegistryStore::AdoptCappedParty17(std::unique_ptr<pg::Conn> c, std::string& error,
                                                                   RegistryOptions options,
                                                                   const pg::CapExpect* expected)
{
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why) || !c->Healthy() || !c->Idle()) {
        error = "registry adoption requires a healthy idle deployment-capped connection" + (why.empty() ? std::string() : ": " + why);
        return nullptr;
    }
    if (c->Fence()->minVersion != kPgParty17SchemaVersion || c->Fence()->maxVersion != kPgParty17SchemaVersion) {
        error = "Party17 registry adoption requires an exact schema17 deployment cap";
        return nullptr;
    }
    if (!ValidatePgParty17Schema(*c, error)) return nullptr;
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgParty17Schema(reopened, why); });
    return std::unique_ptr<PgRegistryStore>(new PgRegistryStore(std::move(c), options, ExperienceProfile::Exp16));
}

registry::RegistryTx& PgRegistryStore::Tx() { return *tx_; }

} // namespace mmo::store
