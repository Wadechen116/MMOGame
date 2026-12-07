// SQLite backend of WorldStore. Writes use BEGIN IMMEDIATE so concurrent processes on the same file serialize
// their authoritative transactions; every write re-checks the lease inside the transaction.
#include "WorldStore.h"
#include "WorldStoreCommon.h"

#include "sqlite3.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace mmo::store {

const char* ToString(WErr e)
{
    switch (e) {
    case WErr::Ok: return "Ok";
    case WErr::InvalidInput: return "InvalidInput";
    case WErr::NotOwner: return "NotOwner";
    case WErr::StaleEpoch: return "StaleEpoch";
    case WErr::ExpiredLease: return "ExpiredLease";
    case WErr::Conflict: return "Conflict";
    case WErr::NotFound: return "NotFound";
    case WErr::AlreadyTaken: return "AlreadyTaken";
    case WErr::InventoryFull: return "InventoryFull";
    case WErr::LeaseHeld: return "LeaseHeld";
    case WErr::Io: return "Io";
    }
    return "Unknown";
}

namespace {
using namespace detail;

constexpr const char* kDbNowMs = "CAST(unixepoch('subsec') * 1000 AS INTEGER)";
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
    void Reset() { sqlite3_reset(s_); sqlite3_clear_bindings(s_); }
    int64_t I(int c) const { return sqlite3_column_int64(s_, c); }
    std::string Bytes(int c) const
    {
        auto* p = static_cast<const char*>(sqlite3_column_blob(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }
private:
    sqlite3_stmt* s_ = nullptr;
};

// BEGIN IMMEDIATE ... COMMIT; rolls back unless committed. Refuses to nest (authoritative writes are top level).
class WriteTxn {
public:
    explicit WriteTxn(sqlite3* db) : db_(db)
    {
        active_ = sqlite3_get_autocommit(db) && sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    ~WriteTxn() { if (active_) sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr); }
    bool begun() const { return active_; }
    bool Commit()
    {
        if (!active_) return false;
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) return false;  // dtor rolls back
        active_ = false;
        return true;
    }
private:
    sqlite3* db_;
    bool active_ = false;
};

struct RegionRow {
    bool exists = false;
    uint64_t node = 0, boot = 0, epoch = 0, seq = 0;
    int64_t expires = 0, now = 0;
};

bool ReadRegion(sqlite3* db, const RegionKey& r, RegionRow& out)
{
    std::string sql = std::string("SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq, ") + kDbNowMs +
                      " FROM world_regions WHERE world_id=?1 AND map_id=?2 AND region_id=?3";
    Q q(db, sql.c_str());
    if (!q.ok()) return false;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
    int rc = q.Step();
    if (rc == SQLITE_ROW) {
        out.exists = true;
        out.node = U(q.I(0)); out.boot = U(q.I(1)); out.epoch = U(q.I(2));
        out.expires = q.I(3); out.seq = U(q.I(4)); out.now = q.I(5);
        return true;
    }
    if (rc != SQLITE_DONE) return false;
    Q n(db, (std::string("SELECT ") + kDbNowMs).c_str());
    if (!n.ok() || n.Step() != SQLITE_ROW) return false;
    out = RegionRow{};
    out.now = n.I(0);
    return true;
}

// Inside a write transaction: the caller is the current, unexpired owner with the expected sequence.
WErr CheckFence(sqlite3* db, const Fence& f, uint64_t expectedSeq, RegionRow& row)
{
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;
    if (row.seq != expectedSeq) return WErr::Conflict;
    return WErr::Ok;
}

bool InsertEvent(sqlite3* db, const RegionKey& r, uint64_t seq, uint64_t epoch, uint32_t type, const std::string& payload)
{
    Q q(db, "INSERT INTO world_events(world_id, map_id, region_id, seq, epoch, type, payload) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!q.ok()) return false;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(seq)).B(5, S(epoch)).B(6, type).Blob(7, payload);
    return q.Step() == SQLITE_DONE;
}

// Final conditional fence, evaluated at the END of the transaction with a fresh DB clock reading: the sequence
// only advances if the caller still owns an unexpired lease and nobody advanced the sequence. A slow transaction
// that outlived its lease fails here (ExpiredLease) and rolls back. (Commit/fsync time after this check is not
// covered; the lease TTL must exceed the worst commit latency, see contract.)
WErr AdvanceSeq(sqlite3* db, const Fence& f, uint64_t expectedSeq, uint64_t seq)
{
    std::string sql = std::string("UPDATE world_regions SET committed_seq=?4 WHERE world_id=?1 AND map_id=?2 AND region_id=?3"
                                  " AND owner_node=?5 AND owner_boot=?6 AND epoch=?7 AND committed_seq=?8 AND lease_expires_ms > ") + kDbNowMs;
    Q q(db, sql.c_str());
    if (!q.ok()) return WErr::Io;
    q.B(1, S(f.region.world)).B(2, S(f.region.map)).B(3, S(f.region.region)).B(4, S(seq)).B(5, S(f.owner.node))
        .B(6, S(f.owner.boot)).B(7, S(f.epoch)).B(8, S(expectedSeq));
    if (q.Step() != SQLITE_DONE) return WErr::Io;
    return sqlite3_changes(db) == 1 ? WErr::Ok : WErr::ExpiredLease;
}

// Step result of a single-row lookup: ROW -> Ok, DONE -> NotFound, anything else -> Io (outcome unknown, retry).
WErr RowOr(int rc) { return rc == SQLITE_ROW ? WErr::Ok : rc == SQLITE_DONE ? WErr::NotFound : WErr::Io; }
// Failed INSERT/UPDATE: constraint -> Conflict, anything else -> Io.
WErr WriteFail(sqlite3* db) { return (sqlite3_extended_errcode(db) & 0xff) == SQLITE_CONSTRAINT ? WErr::Conflict : WErr::Io; }

// Returns Ok and fills (seq, slot) if the request was already committed; NotFound if new; Conflict if the same id
// was used for a different operation/target.
WErr LookupRequest(sqlite3* db, const RequestId& id, int kind, uint64_t target, const std::string& fp, uint64_t& seq, int& slot)
{
    Q q(db, "SELECT kind, target, seq, slot, fingerprint FROM world_requests WHERE request_hi=?1 AND request_lo=?2");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(id.hi)).B(2, S(id.lo));
    int rc = q.Step();
    if (rc == SQLITE_DONE) return WErr::NotFound;
    if (rc != SQLITE_ROW) return WErr::Io;
    if (q.I(0) != kind || U(q.I(1)) != target || q.Bytes(4) != fp) return WErr::Conflict;
    seq = U(q.I(2));
    slot = int(q.I(3));
    return WErr::Ok;
}

bool RecordRequest(sqlite3* db, const RequestId& id, int kind, uint64_t target, const std::string& fp, uint64_t seq, int slot)
{
    Q q(db, "INSERT INTO world_requests(request_hi, request_lo, kind, target, fingerprint, seq, slot) VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!q.ok()) return false;
    q.B(1, S(id.hi)).B(2, S(id.lo)).B(3, kind).B(4, S(target)).Blob(5, fp).B(6, S(seq)).B(7, slot);
    return q.Step() == SQLITE_DONE;
}

// True if the global entity id is already used by an entity or a ground item of this world (one id namespace).
WErr IdInUse(sqlite3* db, uint64_t world, uint64_t id, bool& used)
{
    Q q(db, "SELECT 1 FROM world_entities WHERE world_id=?1 AND entity_id=?2 UNION ALL "
            "SELECT 1 FROM world_ground_items WHERE world_id=?1 AND entity_id=?2 LIMIT 1");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(world)).B(2, S(id));
    int rc = q.Step();
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) return WErr::Io;
    used = rc == SQLITE_ROW;
    return WErr::Ok;
}

// Distributed enforcement: caller boot must be the active registration of an enabled Map node. Runs first in the
// write transaction (lock order registry_nodes -> world_regions; BEGIN IMMEDIATE already excludes Register).
WErr CheckRegistration(sqlite3* db, const NodeIdentity& who)
{
    Q q(db, "SELECT n.active_boot, n.role, n.registration_epoch, p.enabled, p.authorized_role FROM registry_nodes n"
            " JOIN registry_node_policy p ON p.node_id = n.node_id WHERE n.node_id=?1");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(who.node));
    const int rc = q.Step();
    if (rc == SQLITE_DONE) return WErr::NotOwner;
    if (rc != SQLITE_ROW) return WErr::Io;
    const bool ok = U(q.I(0)) == who.boot && q.I(1) == 3 /*Map*/ && q.I(2) > 0 && q.I(3) != 0 && q.I(4) == 3;
    return ok ? WErr::Ok : WErr::NotOwner;
}

} // namespace

WResult<Lease> WorldStore::Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs)
{
    if (who.node == 0 || who.boot == 0 || ttlMs == 0 || ttlMs > detail::kMaxTtlMs) return WErr::InvalidInput;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return WErr::Io;
    if (requireRegistration_)
        if (WErr e = CheckRegistration(db, who); e != WErr::Ok) return e;
    RegionRow row;
    if (!ReadRegion(db, r, row)) return WErr::Io;
    const bool mine = row.exists && row.node == who.node && row.boot == who.boot;
    const bool valid = row.exists && row.expires > row.now;
    if (valid && !mine) return WErr::LeaseHeld;
    Lease l;
    l.region = r;
    l.owner = who;
    l.dbNowMs = row.now;
    l.committedSeq = row.seq;
    if (valid && mine) {  // idempotent re-acquire: same epoch, lease unchanged
        l.epoch = row.epoch;
        l.expiresAtMs = row.expires;
        return t.Commit() ? WResult<Lease>(l) : WResult<Lease>(WErr::Io);
    }
    l.epoch = row.epoch + 1;  // new owner (or same node after expiry/restart): always a new epoch
    l.expiresAtMs = row.now + ttlMs;
    Q q(db, "INSERT INTO world_regions(world_id, map_id, region_id, owner_node, owner_boot, epoch, lease_expires_ms, committed_seq)"
            " VALUES(?1,?2,?3,?4,?5,?6,?7,0) ON CONFLICT(world_id, map_id, region_id) DO UPDATE SET"
            " owner_node=excluded.owner_node, owner_boot=excluded.owner_boot, epoch=excluded.epoch,"
            " lease_expires_ms=excluded.lease_expires_ms");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(who.node)).B(5, S(who.boot)).B(6, S(l.epoch)).B(7, l.expiresAtMs);
    if (q.Step() != SQLITE_DONE) return WErr::Io;
    if (!t.Commit()) return WErr::Io;
    return l;
}

WResult<Lease> WorldStore::Renew(const Fence& f, uint32_t ttlMs)
{
    if (ttlMs == 0 || ttlMs > detail::kMaxTtlMs) return WErr::InvalidInput;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return WErr::Io;
    if (requireRegistration_)
        if (WErr e = CheckRegistration(db, f.owner); e != WErr::Ok) return e;
    RegionRow row;
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;  // never revive an expired lease
    Q q(db, "UPDATE world_regions SET lease_expires_ms=?4 WHERE world_id=?1 AND map_id=?2 AND region_id=?3");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(f.region.world)).B(2, S(f.region.map)).B(3, S(f.region.region)).B(4, row.now + ttlMs);
    if (q.Step() != SQLITE_DONE || !t.Commit()) return WErr::Io;
    Lease l;
    l.region = f.region;
    l.owner = f.owner;
    l.epoch = f.epoch;
    l.dbNowMs = row.now;
    l.expiresAtMs = row.now + ttlMs;
    l.committedSeq = row.seq;
    return l;
}

WResult<persist::Unit> WorldStore::Release(const Fence& f)
{
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return WErr::Io;
    RegionRow row;
    if (!ReadRegion(db, f.region, row)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    Q q(db, "UPDATE world_regions SET lease_expires_ms=0 WHERE world_id=?1 AND map_id=?2 AND region_id=?3");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(f.region.world)).B(2, S(f.region.map)).B(3, S(f.region.region));
    if (q.Step() != SQLITE_DONE || !t.Commit()) return WErr::Io;
    return persist::Unit{};
}

WResult<uint64_t> WorldStore::Append(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                     std::vector<Event> events, const std::vector<EntityState>& upserts)
{
    std::string fpb;
    if (WErr e = detail::AppendFp(f, expectedSeq, events, upserts, fpb); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return WErr::Io;
    uint64_t prevSeq = 0;
    int unused = 0;
    WErr r = LookupRequest(db, request, kReqAppend, f.region.region, fpb, prevSeq, unused);
    if (r == WErr::Ok) return prevSeq;
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;
    for (const auto& u : upserts) {
        Q cur(db, "SELECT generation, version, map_id, region_id, kind, alive FROM world_entities WHERE world_id=?1 AND entity_id=?2");
        if (!cur.ok()) return WErr::Io;
        cur.B(1, S(f.region.world)).B(2, S(u.entityId));
        int rc = cur.Step();
        if (rc == SQLITE_ROW) {
            const uint64_t g = U(cur.I(0)), v = U(cur.I(1));
            if (u.generation < g || (u.generation == g && u.version <= v)) return WErr::Conflict;  // no regression
            // Only the owner of the region currently holding the entity may write it (handoff moves it explicitly).
            if (U(cur.I(2)) != f.region.map || U(cur.I(3)) != f.region.region) return WErr::NotOwner;
            if (uint32_t(cur.I(4)) != u.kind) return WErr::Conflict;                       // kind is immutable
            if (u.generation == g && cur.I(5) == 0 && u.alive) return WErr::Conflict;     // revival needs generation + 1
        } else if (rc == SQLITE_DONE) {
            bool used = false;
            if (WErr e = IdInUse(db, f.region.world, u.entityId, used); e != WErr::Ok) return e;
            if (used) return WErr::Conflict;  // id belongs to a ground item
        } else {
            return WErr::Io;
        }
        Q q(db, "INSERT INTO world_entities(world_id, entity_id, map_id, region_id, kind, generation, version, alive, state)"
                " VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9) ON CONFLICT(world_id, entity_id) DO UPDATE SET kind=excluded.kind,"
                " generation=excluded.generation, version=excluded.version, alive=excluded.alive, state=excluded.state");
        if (!q.ok()) return WErr::Io;
        q.B(1, S(f.region.world)).B(2, S(u.entityId)).B(3, S(f.region.map)).B(4, S(f.region.region)).B(5, u.kind)
            .B(6, S(u.generation)).B(7, S(u.version)).B(8, u.alive ? 1 : 0).Blob(9, u.state);
        if (q.Step() != SQLITE_DONE) return WErr::Io;
    }
    uint64_t seq = expectedSeq;
    for (auto& e : events) {
        e.seq = ++seq;
        e.epoch = f.epoch;
        if (!InsertEvent(db, f.region, e.seq, e.epoch, e.type, e.payload)) return WErr::Io;
    }
    if (!RecordRequest(db, request, kReqAppend, f.region.region, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return seq;
}

WResult<KillOutcome> WorldStore::CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k)
{
    std::string fpb;
    if (WErr e = detail::KillFp(f, k, fpb); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return WErr::Io;
    // Replay first: a committed request answers with its original outcome even after the lease moved on.
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(db, k.request, kReqKill, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Ok) return KillOutcome{true, prevSeq};
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;

    Q ent(db, "SELECT generation, alive, version, map_id, region_id, kind FROM world_entities WHERE world_id=?1 AND entity_id=?2");
    if (!ent.ok()) return WErr::Io;
    ent.B(1, S(f.region.world)).B(2, S(k.entityId));
    if (WErr e = RowOr(ent.Step()); e != WErr::Ok) return e;
    if (ent.I(5) != 2) return WErr::InvalidInput;  // only monsters can be killed for rewards
    if (U(ent.I(3)) != f.region.map || U(ent.I(4)) != f.region.region) return WErr::NotOwner;
    if (U(ent.I(0)) != k.generation || ent.I(1) == 0) return WErr::Conflict;  // old life or already dead
    const uint64_t version = U(ent.I(2)) + 1;

    const uint64_t seq = expectedSeq + 1;
    Q kill(db, "INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
               " VALUES(?1,?2,?3,?4,?5,?6,?7)");
    if (!kill.ok()) return WErr::Io;
    kill.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(k.generation)).B(4, k.killerCharacterId)
        .B(5, S(k.request.hi)).B(6, S(k.request.lo)).B(7, S(seq));
    if (kill.Step() != SQLITE_DONE) return WriteFail(db);  // constraint: this life was already killed by another request

    Q dead(db, "UPDATE world_entities SET alive=0, version=?3, state=?4 WHERE world_id=?1 AND entity_id=?2");
    if (!dead.ok()) return WErr::Io;
    dead.B(1, S(f.region.world)).B(2, S(k.entityId)).B(3, S(version)).Blob(4, k.finalState);
    if (dead.Step() != SQLITE_DONE) return WErr::Io;

    {
        Q cur(db, "SELECT exp, gold FROM characters WHERE id=?1");
        if (!cur.ok()) return WErr::Io;
        cur.B(1, k.killerCharacterId);
        if (WErr e = RowOr(cur.Step()); e != WErr::Ok) return e;
        // Saturate instead of overflowing the game's uint32 fields (checked arithmetic; no REAL promotion).
        const int64_t exp = std::min(kMaxCharValue, cur.I(0) + k.expReward);
        const int64_t gold = std::min(kMaxCharValue, cur.I(1) + k.goldReward);
        Q reward(db, "UPDATE characters SET exp=?2, gold=?3, data_version = data_version + 1 WHERE id=?1");
        if (!reward.ok()) return WErr::Io;
        reward.B(1, k.killerCharacterId).B(2, exp).B(3, gold);
        if (reward.Step() != SQLITE_DONE) return WErr::Io;
    }

    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(db, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        Q q(db, "INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count)"
                " VALUES(?1,?2,?3,?4,?5,?6,?7)");
        if (!q.ok()) return WErr::Io;
        q.B(1, S(f.region.world)).B(2, S(d.entityId)).B(3, S(d.generation)).B(4, S(f.region.map)).B(5, S(f.region.region))
            .B(6, d.itemId).B(7, d.count);
        if (q.Step() != SQLITE_DONE) return WriteFail(db);
    }
    if (!InsertEvent(db, f.region, seq, f.epoch, 1 /*kill*/, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(db, k.request, kReqKill, k.entityId, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return KillOutcome{false, seq};
}

WResult<PickupOutcome> WorldStore::CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p)
{
    std::string fpb;
    if (WErr e = detail::PickupFp(f, p, fpb); e != WErr::Ok) return e;
    sqlite3* db = db_.Handle();
    WriteTxn t(db);
    if (!t.begun()) return WErr::Io;
    uint64_t prevSeq = 0;
    int prevSlot = -1;
    WErr r = LookupRequest(db, p.request, kReqPickup, p.entityId, fpb, prevSeq, prevSlot);
    if (r == WErr::Ok) return PickupOutcome{true, prevSeq, prevSlot};
    if (r != WErr::NotFound) return r;
    RegionRow row;
    if (WErr e = CheckFence(db, f, expectedSeq, row); e != WErr::Ok) return e;

    Q item(db, "SELECT item_id, count, taken_by, map_id, region_id FROM world_ground_items"
               " WHERE world_id=?1 AND entity_id=?2 AND generation=?3");
    if (!item.ok()) return WErr::Io;
    item.B(1, S(f.region.world)).B(2, S(p.entityId)).B(3, S(p.generation));
    if (WErr e = RowOr(item.Step()); e != WErr::Ok) return e;
    if (U(item.I(3)) != f.region.map || U(item.I(4)) != f.region.region) return WErr::NotOwner;
    if (item.I(2) != 0) return WErr::AlreadyTaken;
    const int64_t itemId = item.I(0), count = item.I(1);

    // Stack onto the same item if present, otherwise the lowest free slot. Full -> reject, nothing consumed.
    int slot = -1;
    {
        Q same(db, "SELECT slot FROM inventory WHERE character_id=?1 AND item_id=?2 AND slot < ?3 ORDER BY slot LIMIT 1");
        if (!same.ok()) return WErr::Io;
        same.B(1, p.characterId).B(2, itemId).B(3, p.maxSlots);
        int rc = same.Step();
        if (rc == SQLITE_ROW) slot = int(same.I(0));
        else if (rc != SQLITE_DONE) return WErr::Io;
    }
    if (slot >= 0) {
        Q have(db, "SELECT count FROM inventory WHERE character_id=?1 AND slot=?2");
        if (!have.ok()) return WErr::Io;
        have.B(1, p.characterId).B(2, slot);
        if (have.Step() != SQLITE_ROW) return WErr::Io;
        if (have.I(0) > kMaxStack - count) return WErr::InventoryFull;  // stack would overflow: reject, consume nothing
        Q q(db, "UPDATE inventory SET count = count + ?3 WHERE character_id=?1 AND slot=?2");
        if (!q.ok()) return WErr::Io;
        q.B(1, p.characterId).B(2, slot).B(3, count);
        if (q.Step() != SQLITE_DONE) return WErr::Io;
    } else {
        Q used(db, "SELECT slot FROM inventory WHERE character_id=?1 ORDER BY slot");
        if (!used.ok()) return WErr::Io;
        used.B(1, p.characterId);
        int next = 0;
        while (used.Step() == SQLITE_ROW) {
            if (used.I(0) != next) break;
            ++next;
        }
        if (next >= p.maxSlots) return WErr::InventoryFull;
        slot = next;
        Q q(db, "INSERT INTO inventory(character_id, slot, item_id, count) VALUES(?1,?2,?3,?4)");
        if (!q.ok()) return WErr::Io;
        q.B(1, p.characterId).B(2, slot).B(3, itemId).B(4, count);
        if (q.Step() != SQLITE_DONE) return sqlite3_extended_errcode(db) == SQLITE_CONSTRAINT_FOREIGNKEY ? WErr::NotFound : WErr::Io;
    }
    {
        Q bump(db, "UPDATE characters SET data_version = data_version + 1 WHERE id=?1");
        if (!bump.ok()) return WErr::Io;
        bump.B(1, p.characterId);
        if (bump.Step() != SQLITE_DONE) return WErr::Io;
    }
    // CAS: only an untaken item flips to taken (the tombstone row stays for replay safety).
    Q take(db, "UPDATE world_ground_items SET taken_by=?4 WHERE world_id=?1 AND entity_id=?2 AND generation=?3 AND taken_by=0");
    if (!take.ok()) return WErr::Io;
    take.B(1, S(f.region.world)).B(2, S(p.entityId)).B(3, S(p.generation)).B(4, p.characterId);
    if (take.Step() != SQLITE_DONE || sqlite3_changes(db) != 1) return WErr::AlreadyTaken;

    const uint64_t seq = expectedSeq + 1;
    if (!InsertEvent(db, f.region, seq, f.epoch, 2 /*pickup*/, p.eventPayload)) return WErr::Io;
    if (!RecordRequest(db, p.request, kReqPickup, p.entityId, fpb, seq, slot)) return WErr::Io;
    if (WErr e = AdvanceSeq(db, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return PickupOutcome{false, seq, slot};
}

WResult<RegionSnapshot> WorldStore::LoadRegion(const RegionKey& r)
{
    sqlite3* db = db_.Handle();
    // One read transaction so lease, sequence, entities and items are a consistent cut.
    if (sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) return WErr::Io;
    struct End { sqlite3* db; ~End() { sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr); } } end{db};
    RegionSnapshot snap;
    RegionRow row;
    if (!ReadRegion(db, r, row)) return WErr::Io;
    snap.lease.region = r;
    snap.lease.owner = {row.node, row.boot};
    snap.lease.epoch = row.epoch;
    snap.lease.expiresAtMs = row.expires;
    snap.lease.dbNowMs = row.now;
    snap.lease.committedSeq = row.seq;
    Q e(db, "SELECT entity_id, kind, generation, version, alive, state FROM world_entities"
            " WHERE world_id=?1 AND map_id=?2 AND region_id=?3 ORDER BY entity_id");
    if (!e.ok()) return WErr::Io;
    e.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
    int rc;
    while ((rc = e.Step()) == SQLITE_ROW)
        snap.entities.push_back({U(e.I(0)), uint32_t(e.I(1)), U(e.I(2)), U(e.I(3)), e.I(4) != 0, e.Bytes(5)});
    if (rc != SQLITE_DONE) return WErr::Io;
    Q g(db, "SELECT entity_id, generation, item_id, count FROM world_ground_items"
            " WHERE world_id=?1 AND map_id=?2 AND region_id=?3 AND taken_by=0 ORDER BY entity_id");
    if (!g.ok()) return WErr::Io;
    g.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region));
    while ((rc = g.Step()) == SQLITE_ROW) snap.items.push_back({U(g.I(0)), U(g.I(1)), int32_t(g.I(2)), int32_t(g.I(3))});
    if (rc != SQLITE_DONE) return WErr::Io;
    return snap;
}

WResult<std::vector<Event>> WorldStore::ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max)
{
    if (max == 0 || max > 4096) return WErr::InvalidInput;
    Q q(db_.Handle(), "SELECT seq, epoch, type, payload FROM world_events WHERE world_id=?1 AND map_id=?2 AND region_id=?3"
                      " AND seq > ?4 ORDER BY seq LIMIT ?5");
    if (!q.ok()) return WErr::Io;
    q.B(1, S(r.world)).B(2, S(r.map)).B(3, S(r.region)).B(4, S(afterSeq)).B(5, max);
    std::vector<Event> out;
    int rc;
    while ((rc = q.Step()) == SQLITE_ROW) out.push_back({U(q.I(0)), U(q.I(1)), uint32_t(q.I(2)), q.Bytes(3)});
    if (rc != SQLITE_DONE) return WErr::Io;
    return out;
}

} // namespace mmo::store
