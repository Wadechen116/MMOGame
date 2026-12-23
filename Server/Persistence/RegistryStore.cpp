// SQLite primitives of the persistent Registry. uint64 values are bit-cast into INTEGER (detail::S / detail::U).
#include "ExpiryClock.h"
#include "RegistryStore.h"
#include "WorldStoreCommon.h"

#include "sqlite3.h"

#include <string>

namespace mmo::store {

namespace {
using namespace detail;
using namespace registry;

constexpr const char* kDbNowMs = "SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)";

class Q {
public:
    Q(sqlite3* db, const char* sql) { if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr; }
    ~Q() { sqlite3_finalize(s_); }
    Q(const Q&) = delete;
    Q& operator=(const Q&) = delete;
    bool ok() const { return s_ != nullptr; }
    Q& B(int i, int64_t v) { sqlite3_bind_int64(s_, i, v); return *this; }
    Q& Blob(int i, const std::string& v) { sqlite3_bind_blob(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT); return *this; }
    int Step() { return s_ ? sqlite3_step(s_) : SQLITE_ERROR; }
    int64_t I(int c) const { return sqlite3_column_int64(s_, c); }
    bool Null(int c) const { return sqlite3_column_type(s_, c) == SQLITE_NULL; }
    std::string Bytes(int c) const
    {
        auto* p = static_cast<const char*>(sqlite3_column_blob(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
    bool Done() { return Step() == SQLITE_DONE; }
private:
    sqlite3_stmt* s_ = nullptr;
};

class SqliteRegistryTx final : public RegistryTx {
public:
    explicit SqliteRegistryTx(sqlite3* db) : db_(db) {}
    ~SqliteRegistryTx() override { Rollback(); }
    bool OwnershipLost() const override { return persist::detail::CapOwnershipLost(db_); }  // v15 phase 3 C3c (sticky)

    bool Begin() override
    {
        // Top-level only: refuse to nest inside someone else's transaction.
        active_ = sqlite3_get_autocommit(db_) && sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
        // v15 phase 3 cap guard: refuse (sticky persist::Database::OwnershipLost()) when version/identity changed.
        if (active_ && !persist::detail::CapGuardCheck(db_)) Rollback();
        return active_;
    }
    bool Commit() override
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) { Rollback(); return false; }
        active_ = false;
        return true;
    }
    void Rollback() override
    {
        if (active_ && !sqlite3_get_autocommit(db_)) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        active_ = false;
    }
    bool Now(int64_t& ms) override
    {
        Q q(db_, kDbNowMs);
        if (!q.ok() || q.Step() != SQLITE_ROW) return false;
        ms = persist::expiry::ObserveDbClock(q.I(0));
        return true;
    }
    bool LockNodes(const std::vector<uint64_t>& ids, bool, std::vector<NodeRow>& out) override
    {
        out.clear();
        for (uint64_t id : ids) {
            Q q(db_, "SELECT active_boot, registration_epoch, role, register_payload, last_heartbeat_db_ms, ready, draining,"
                     " last_counter, last_heartbeat_payload FROM registry_nodes WHERE node_id=?1");
            if (!q.ok()) return false;
            q.B(1, S(id));
            NodeRow n;
            n.node = id;
            const int rc = q.Step();
            if (rc == SQLITE_ROW) {
                n.exists = true;
                n.activeBoot = U(q.I(0)); n.registrationEpoch = U(q.I(1)); n.role = int(q.I(2));
                n.registerPayload = q.Bytes(3); n.lastHeartbeatDbMs = q.I(4); n.ready = q.I(5) != 0;
                n.draining = q.I(6) != 0; n.lastCounter = U(q.I(7)); n.lastHeartbeatPayload = q.Bytes(8);
            } else if (rc != SQLITE_DONE) {
                return false;
            }
            out.push_back(std::move(n));
        }
        return true;
    }
    bool EnsureNode(uint64_t node) override
    {
        Q q(db_, "INSERT INTO registry_nodes(node_id) VALUES(?1) ON CONFLICT(node_id) DO NOTHING");
        return q.ok() && q.B(1, S(node)).Done();
    }
    bool ReadPolicy(uint64_t node, PolicyRow& out) override
    {
        Q q(db_, "SELECT authorized_role, enabled FROM registry_node_policy WHERE node_id=?1");
        if (!q.ok()) return false;
        q.B(1, S(node));
        out = PolicyRow{};
        const int rc = q.Step();
        if (rc == SQLITE_ROW) { out.exists = true; out.role = int(q.I(0)); out.enabled = q.I(1) != 0; }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool WritePolicy(uint64_t node, int role, bool enabled) override
    {
        Q q(db_, "INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(?1,?2,?3)"
                 " ON CONFLICT(node_id) DO UPDATE SET authorized_role=excluded.authorized_role, enabled=excluded.enabled");
        return q.ok() && q.B(1, S(node)).B(2, role).B(3, enabled ? 1 : 0).Done();
    }
    bool BootKnown(uint64_t node, uint64_t boot, bool& known) override
    {
        Q q(db_, "SELECT 1 FROM registry_boots WHERE node_id=?1 AND boot_id=?2");
        if (!q.ok()) return false;
        q.B(1, S(node)).B(2, S(boot));
        const int rc = q.Step();
        known = rc == SQLITE_ROW;
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool ReadAdmission(uint64_t node, uint64_t boot, AdmissionRow& out) override
    {
        Q q(db_, "SELECT authorized_role, expected_registration_epoch, expires_db_ms, consumed_epoch"
                 " FROM registry_boot_admissions WHERE node_id=?1 AND boot_id=?2");
        if (!q.ok()) return false;
        q.B(1, S(node)).B(2, S(boot));
        out = AdmissionRow{};
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.role = int(q.I(0)); out.expectedEpoch = U(q.I(1)); out.expiresDbMs = q.I(2); out.consumed = !q.Null(3);
        }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool InsertAdmission(uint64_t node, uint64_t boot, uint64_t grant, int role, uint64_t expected, int64_t expires,
                         bool& duplicate) override
    {
        Q q(db_, "INSERT INTO registry_boot_admissions(node_id, boot_id, grant_id, authorized_role, expected_registration_epoch,"
                 " expires_db_ms, consumed_epoch) VALUES(?1,?2,?3,?4,?5,?6,NULL)");
        if (!q.ok()) return false;
        q.B(1, S(node)).B(2, S(boot)).B(3, S(grant)).B(4, role).B(5, S(expected)).B(6, expires);
        if (q.Done()) return true;
        duplicate = (sqlite3_extended_errcode(db_) & 0xff) == SQLITE_CONSTRAINT;
        return false;
    }
    bool ConsumeAdmission(uint64_t node, uint64_t boot, uint64_t expected, uint64_t newEpoch, bool& changed) override
    {
        Q q(db_, "UPDATE registry_boot_admissions SET consumed_epoch=?4 WHERE node_id=?1 AND boot_id=?2"
                 " AND expected_registration_epoch=?3 AND consumed_epoch IS NULL");
        if (!q.ok()) return false;
        if (!q.B(1, S(node)).B(2, S(boot)).B(3, S(expected)).B(4, S(newEpoch)).Done()) return false;
        changed = sqlite3_changes(db_) == 1;
        return true;
    }
    bool RetireBoot(uint64_t node, uint64_t boot, int64_t now) override
    {
        Q q(db_, "UPDATE registry_boots SET retired_db_ms=?3 WHERE node_id=?1 AND boot_id=?2 AND retired_db_ms IS NULL");
        return q.ok() && q.B(1, S(node)).B(2, S(boot)).B(3, now).Done();
    }
    bool InsertBoot(uint64_t node, uint64_t boot, uint64_t epoch, int64_t now) override
    {
        Q q(db_, "INSERT INTO registry_boots(node_id, boot_id, registration_epoch, admitted_db_ms, retired_db_ms)"
                 " VALUES(?1,?2,?3,?4,NULL)");
        return q.ok() && q.B(1, S(node)).B(2, S(boot)).B(3, S(epoch)).B(4, now).Done();
    }
    bool SetRegistration(uint64_t node, uint64_t boot, uint64_t epoch, int role, const std::string& endpoint, uint32_t capacity,
                         const std::string& payload) override
    {
        Q q(db_, "UPDATE registry_nodes SET active_boot=?2, registration_epoch=?3, role=?4, endpoint=?5, capacity=?6,"
                 " register_payload=?7, last_heartbeat_db_ms=0, players=0, tick_p99_us=0, ingress_permille=0, ready=0,"
                 " draining=0, last_counter=0, last_heartbeat_payload=NULL WHERE node_id=?1");
        if (!q.ok()) return false;
        q.B(1, S(node)).B(2, S(boot)).B(3, S(epoch)).B(4, role).Blob(5, endpoint).B(6, int64_t(capacity)).Blob(7, payload);
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    bool RevokeBoot(uint64_t node, uint64_t boot) override
    {
        Q a(db_, "UPDATE world_regions SET lease_expires_ms=0 WHERE owner_node=?1 AND owner_boot=?2");
        if (!a.ok() || !a.B(1, S(node)).B(2, S(boot)).Done()) return false;
        Q b(db_, "DELETE FROM region_ready_proof WHERE owner_node=?1 AND owner_boot=?2");
        if (!b.ok() || !b.B(1, S(node)).B(2, S(boot)).Done()) return false;
        // Character leases of the retired boot expire now: another server may take its characters over at once.
        // Exact count: every target row must be updated (0 rows is fine); a skipped row fails the revoke (Io).
        Q n(db_, "SELECT COUNT(*) FROM character_leases WHERE owner_node=?1 AND owner_boot=?2");
        if (!n.ok() || n.B(1, S(node)).B(2, S(boot)).Step() != SQLITE_ROW) return false;
        const int64_t targets = n.I(0);
        Q c(db_, "UPDATE character_leases SET party_end_db_ms=CASE WHEN party_epoch<>0 AND epoch=party_epoch AND party_end_db_ms=0 AND expires_db_ms>0 THEN MIN(expires_db_ms, CAST(unixepoch('subsec') * 1000 AS INTEGER)) ELSE party_end_db_ms END, expires_db_ms=0"
                 " WHERE owner_node=?1 AND owner_boot=?2");  // v15 W1 per row
        return c.ok() && c.B(1, S(node)).B(2, S(boot)).Done() && int64_t(sqlite3_changes(db_)) == targets;
    }
    bool UpdateHeartbeat(uint64_t node, const services::Heartbeat& hb, const std::string& payload, int64_t now) override
    {
        Q q(db_, "UPDATE registry_nodes SET last_heartbeat_db_ms=?2, players=?3, tick_p99_us=?4, ingress_permille=?5, ready=?6,"
                 " draining=?7, last_counter=?8, last_heartbeat_payload=?9 WHERE node_id=?1");
        if (!q.ok()) return false;
        q.B(1, S(node)).B(2, now).B(3, int64_t(hb.players)).B(4, int64_t(hb.tickP99Us)).B(5, hb.ingressPermille)
            .B(6, hb.ready ? 1 : 0).B(7, hb.draining ? 1 : 0).B(8, S(hb.counter)).Blob(9, payload);
        return q.Done() && sqlite3_changes(db_) == 1;
    }
    bool ReadLog(uint64_t hi, uint64_t lo, LogRow& out) override
    {
        Q q(db_, "SELECT node_id, boot_id, role, message_type, request_payload, wire_status, response_payload"
                 " FROM registry_request_log WHERE request_hi=?1 AND request_lo=?2");
        if (!q.ok()) return false;
        q.B(1, S(hi)).B(2, S(lo));
        out = LogRow{};
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.hi = hi; out.lo = lo;
            out.node = U(q.I(0)); out.boot = U(q.I(1)); out.role = int(q.I(2)); out.messageType = int(q.I(3));
            out.request = q.Bytes(4); out.status = int(q.I(5)); out.response = q.Bytes(6);
        }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool InsertLog(const LogRow& l) override
    {
        Q q(db_, "INSERT INTO registry_request_log(request_hi, request_lo, node_id, boot_id, role, message_type,"
                 " request_payload, wire_status, response_payload) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)");
        if (!q.ok()) return false;
        q.B(1, S(l.hi)).B(2, S(l.lo)).B(3, S(l.node)).B(4, S(l.boot)).B(5, l.role).B(6, l.messageType).Blob(7, l.request)
            .B(8, l.status).Blob(9, l.response);
        return q.Done();
    }
    bool ReadLease(const RegionKey& r, bool, LeaseRow& out) override
    {
        Q q(db_, "SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq FROM world_regions"
                 " WHERE world_id=?1 AND map_id=?2 AND region_id=?3");
        if (!q.ok()) return false;
        q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
        out = LeaseRow{};
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.node = U(q.I(0)); out.boot = U(q.I(1)); out.epoch = U(q.I(2)); out.expiresDbMs = q.I(3);
            out.committedSeq = U(q.I(4));
        }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool ReadProof(const RegionKey& r, bool, ProofRow& out) override
    {
        Q q(db_, "SELECT owner_node, owner_boot, owner_epoch, registration_epoch, replayed_through, expires_db_ms"
                 " FROM region_ready_proof WHERE world_id=?1 AND map_id=?2 AND region_id=?3");
        if (!q.ok()) return false;
        q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
        out = ProofRow{};
        const int rc = q.Step();
        if (rc == SQLITE_ROW) {
            out.exists = true;
            out.ownerNode = U(q.I(0)); out.ownerBoot = U(q.I(1)); out.ownerEpoch = U(q.I(2));
            out.registrationEpoch = U(q.I(3)); out.replayedThrough = U(q.I(4)); out.expiresDbMs = q.I(5);
        }
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool ForeignEventsAfter(const RegionKey& r, uint64_t afterSeq, uint64_t epoch, bool& any) override
    {
        // seq/epoch are < 2^63 (CHECK constraints), so signed comparison of the bit-cast values is exact.
        Q q(db_, "SELECT 1 FROM world_events WHERE world_id=?1 AND map_id=?2 AND region_id=?3 AND seq > ?4 AND epoch <> ?5 LIMIT 1");
        if (!q.ok()) return false;
        q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(afterSeq)).B(5, S(epoch));
        const int rc = q.Step();
        any = rc == SQLITE_ROW;
        return rc == SQLITE_ROW || rc == SQLITE_DONE;
    }
    bool UpsertProof(const RegionKey& r, const ProofRow& p) override
    {
        Q q(db_, "INSERT INTO region_ready_proof(world_id, map_id, region_id, owner_node, owner_boot, owner_epoch,"
                 " registration_epoch, replayed_through, expires_db_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9)"
                 " ON CONFLICT(world_id, map_id, region_id) DO UPDATE SET owner_node=excluded.owner_node,"
                 " owner_boot=excluded.owner_boot, owner_epoch=excluded.owner_epoch,"
                 " registration_epoch=excluded.registration_epoch, replayed_through=excluded.replayed_through,"
                 " expires_db_ms=excluded.expires_db_ms");
        if (!q.ok()) return false;
        q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(p.ownerNode)).B(5, S(p.ownerBoot)).B(6, S(p.ownerEpoch))
            .B(7, S(p.registrationEpoch)).B(8, S(p.replayedThrough)).B(9, p.expiresDbMs);
        return q.Done();
    }

private:
    sqlite3* db_;
    bool active_ = false;
};

} // namespace

RegistryStore::RegistryStore(persist::Database& db, persist::RawHandleForTest, registry::RegistryOptions options)
    : RegistryEngine(options), tx_(new SqliteRegistryTx(db.Handle()))
{
}

std::unique_ptr<RegistryStore> RegistryStore::FromCapped(persist::Database& db, registry::RegistryOptions options,
                                                         std::string& error)
{
    error.clear();
    if (!db.IsCapped() || db.OwnershipLost()) { error = "RegistryStore::FromCapped: handle is not capped"; return nullptr; }
    return std::make_unique<RegistryStore>(db, persist::kRawHandleForTest, options);
}

RegistryStore::~RegistryStore() = default;

registry::RegistryTx& RegistryStore::Tx() { return *tx_; }

} // namespace mmo::store
