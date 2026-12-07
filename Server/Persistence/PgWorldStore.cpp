#include "PgWorldStore.h"

#include "WorldStoreCommon.h"

#include <algorithm>

namespace mmo::store {

using namespace detail;
using pg::Param;

namespace {

constexpr const char* kNow = "(extract(epoch from clock_timestamp()) * 1000)::bigint";

// Forward-only PG migrations, mirror of the SQLite schema (same tables, same meaning).
const char* const kPgMigrations[] = {
    // v1: accounts, characters, inventory, equipment
    "CREATE TABLE accounts ("
    "  id BIGSERIAL PRIMARY KEY, username TEXT NOT NULL, password_hash TEXT NOT NULL,"
    "  created_at BIGINT NOT NULL DEFAULT (extract(epoch from now()))::bigint);"
    "CREATE UNIQUE INDEX ux_accounts_username ON accounts (lower(username));"
    "CREATE TABLE characters ("
    "  id BIGSERIAL PRIMARY KEY, account_id BIGINT NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
    "  name TEXT NOT NULL, class_id INTEGER NOT NULL CHECK (class_id BETWEEN 0 AND 15),"
    "  level INTEGER NOT NULL DEFAULT 1 CHECK (level >= 1), exp BIGINT NOT NULL DEFAULT 0 CHECK (exp >= 0),"
    "  hp INTEGER NOT NULL DEFAULT 0, mp INTEGER NOT NULL DEFAULT 0, gold BIGINT NOT NULL DEFAULT 0 CHECK (gold >= 0),"
    "  map_id INTEGER NOT NULL DEFAULT 0, x DOUBLE PRECISION NOT NULL DEFAULT 0, y DOUBLE PRECISION NOT NULL DEFAULT 0,"
    "  str INTEGER NOT NULL DEFAULT 0, dex INTEGER NOT NULL DEFAULT 0, intel INTEGER NOT NULL DEFAULT 0,"
    "  vit INTEGER NOT NULL DEFAULT 0);"
    "CREATE UNIQUE INDEX ux_characters_name ON characters (lower(name));"
    "CREATE INDEX idx_characters_account ON characters(account_id);"
    "CREATE TABLE inventory (character_id BIGINT NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  slot INTEGER NOT NULL CHECK (slot >= 0), item_id INTEGER NOT NULL CHECK (item_id > 0),"
    "  count INTEGER NOT NULL CHECK (count > 0), PRIMARY KEY (character_id, slot));"
    "CREATE TABLE equipment (character_id BIGINT NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  equip_slot INTEGER NOT NULL CHECK (equip_slot >= 0), item_id INTEGER NOT NULL CHECK (item_id > 0),"
    "  PRIMARY KEY (character_id, equip_slot));",
    // v2: guilds
    "CREATE TABLE guilds (id BIGSERIAL PRIMARY KEY, name TEXT NOT NULL,"
    "  leader_id BIGINT NOT NULL REFERENCES characters(id),"
    "  created_at BIGINT NOT NULL DEFAULT (extract(epoch from now()))::bigint);"
    "CREATE UNIQUE INDEX ux_guilds_name ON guilds (lower(name));"
    "CREATE TABLE guild_members (guild_id BIGINT NOT NULL REFERENCES guilds(id) ON DELETE CASCADE,"
    "  character_id BIGINT NOT NULL UNIQUE REFERENCES characters(id) ON DELETE CASCADE,"
    "  rank INTEGER NOT NULL CHECK (rank BETWEEN 0 AND 2), PRIMARY KEY (guild_id, character_id));"
    "CREATE FUNCTION mmo_guild_leader_deleted() RETURNS trigger LANGUAGE plpgsql AS $$"
    "  BEGIN DELETE FROM guilds WHERE leader_id = OLD.id; RETURN OLD; END $$;"
    "CREATE TRIGGER trg_guild_leader_deleted BEFORE DELETE ON characters"
    "  FOR EACH ROW EXECUTE FUNCTION mmo_guild_leader_deleted();",
    // v3: shared authoritative world
    "ALTER TABLE characters ADD COLUMN data_version BIGINT NOT NULL DEFAULT 0;"
    "CREATE TABLE world_regions (world_id BIGINT NOT NULL, map_id BIGINT NOT NULL, region_id BIGINT NOT NULL,"
    "  owner_node BIGINT NOT NULL DEFAULT 0, owner_boot BIGINT NOT NULL DEFAULT 0,"
    "  epoch BIGINT NOT NULL DEFAULT 0 CHECK (epoch >= 0), lease_expires_ms BIGINT NOT NULL DEFAULT 0,"
    "  committed_seq BIGINT NOT NULL DEFAULT 0 CHECK (committed_seq >= 0),"
    "  PRIMARY KEY (world_id, map_id, region_id));"
    "CREATE TABLE world_events (world_id BIGINT NOT NULL, map_id BIGINT NOT NULL, region_id BIGINT NOT NULL,"
    "  seq BIGINT NOT NULL, epoch BIGINT NOT NULL, type BIGINT NOT NULL, payload BYTEA NOT NULL,"
    "  PRIMARY KEY (world_id, map_id, region_id, seq));"
    "CREATE TABLE world_entities (world_id BIGINT NOT NULL, entity_id BIGINT NOT NULL, map_id BIGINT NOT NULL,"
    "  region_id BIGINT NOT NULL, kind BIGINT NOT NULL, generation BIGINT NOT NULL, version BIGINT NOT NULL,"
    "  alive BOOLEAN NOT NULL, state BYTEA NOT NULL, PRIMARY KEY (world_id, entity_id));"
    "CREATE INDEX idx_world_entities_region ON world_entities(world_id, map_id, region_id);"
    "CREATE TABLE world_ground_items (world_id BIGINT NOT NULL, entity_id BIGINT NOT NULL, generation BIGINT NOT NULL,"
    "  map_id BIGINT NOT NULL, region_id BIGINT NOT NULL, item_id INTEGER NOT NULL CHECK (item_id > 0),"
    "  count INTEGER NOT NULL CHECK (count > 0), taken_by BIGINT NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (world_id, entity_id, generation));"
    "CREATE TABLE world_kills (world_id BIGINT NOT NULL, entity_id BIGINT NOT NULL, generation BIGINT NOT NULL,"
    "  killer_character_id BIGINT NOT NULL, request_hi BIGINT NOT NULL, request_lo BIGINT NOT NULL,"
    "  seq BIGINT NOT NULL, PRIMARY KEY (world_id, entity_id, generation));"
    "CREATE TABLE world_requests (request_hi BIGINT NOT NULL, request_lo BIGINT NOT NULL, kind INTEGER NOT NULL,"
    "  target BIGINT NOT NULL, fingerprint BYTEA NOT NULL, seq BIGINT NOT NULL, slot INTEGER NOT NULL,"
    "  PRIMARY KEY (request_hi, request_lo));",
    // v4: persistent Registry (PgRegistryStore), same meaning as SQLite v4. Epoch/counter columns CHECK >= 0.
    "CREATE TABLE registry_node_policy (node_id BIGINT NOT NULL PRIMARY KEY,"
    "  authorized_role INTEGER NOT NULL CHECK (authorized_role BETWEEN 1 AND 4), enabled BOOLEAN NOT NULL);"
    "CREATE TABLE registry_nodes (node_id BIGINT NOT NULL PRIMARY KEY, active_boot BIGINT NOT NULL DEFAULT 0,"
    "  registration_epoch BIGINT NOT NULL DEFAULT 0 CHECK (registration_epoch >= 0),"
    "  role INTEGER NOT NULL DEFAULT 0 CHECK (role BETWEEN 0 AND 4),"
    "  endpoint BYTEA CHECK (endpoint IS NULL OR octet_length(endpoint) IN (7, 19)),"
    "  capacity BIGINT NOT NULL DEFAULT 0 CHECK (capacity BETWEEN 0 AND 4294967295),"
    "  register_payload BYTEA CHECK (register_payload IS NULL OR octet_length(register_payload) <= 65536),"
    "  last_heartbeat_db_ms BIGINT NOT NULL DEFAULT 0,"
    "  players BIGINT NOT NULL DEFAULT 0 CHECK (players BETWEEN 0 AND 4294967295),"
    "  tick_p99_us BIGINT NOT NULL DEFAULT 0 CHECK (tick_p99_us BETWEEN 0 AND 4294967295),"
    "  ingress_permille INTEGER NOT NULL DEFAULT 0 CHECK (ingress_permille BETWEEN 0 AND 1000),"
    "  ready BOOLEAN NOT NULL DEFAULT FALSE, draining BOOLEAN NOT NULL DEFAULT FALSE,"
    "  last_counter BIGINT NOT NULL DEFAULT 0 CHECK (last_counter >= 0),"
    "  last_heartbeat_payload BYTEA CHECK (last_heartbeat_payload IS NULL OR octet_length(last_heartbeat_payload) <= 65536));"
    "CREATE TABLE registry_boots (node_id BIGINT NOT NULL, boot_id BIGINT NOT NULL,"
    "  registration_epoch BIGINT NOT NULL CHECK (registration_epoch > 0), admitted_db_ms BIGINT NOT NULL,"
    "  retired_db_ms BIGINT, PRIMARY KEY (node_id, boot_id));"
    "CREATE TABLE registry_boot_admissions (node_id BIGINT NOT NULL, boot_id BIGINT NOT NULL,"
    "  grant_id BIGINT NOT NULL UNIQUE CHECK (grant_id > 0),"
    "  authorized_role INTEGER NOT NULL CHECK (authorized_role BETWEEN 1 AND 4),"
    "  expected_registration_epoch BIGINT NOT NULL CHECK (expected_registration_epoch >= 0),"
    "  expires_db_ms BIGINT NOT NULL, consumed_epoch BIGINT CHECK (consumed_epoch IS NULL OR consumed_epoch > 0),"
    "  PRIMARY KEY (node_id, boot_id));"
    "CREATE TABLE registry_request_log (request_hi BIGINT NOT NULL, request_lo BIGINT NOT NULL,"
    "  node_id BIGINT NOT NULL, boot_id BIGINT NOT NULL, role INTEGER NOT NULL CHECK (role BETWEEN 1 AND 4),"
    "  message_type INTEGER NOT NULL CHECK (message_type BETWEEN 0 AND 65535),"
    "  request_payload BYTEA NOT NULL CHECK (octet_length(request_payload) <= 65536),"
    "  wire_status INTEGER NOT NULL CHECK (wire_status BETWEEN 0 AND 14),"
    "  response_payload BYTEA NOT NULL CHECK (octet_length(response_payload) <= 65536),"
    "  PRIMARY KEY (request_hi, request_lo));"
    "CREATE TABLE region_ready_proof (world_id BIGINT NOT NULL, map_id BIGINT NOT NULL, region_id BIGINT NOT NULL,"
    "  owner_node BIGINT NOT NULL, owner_boot BIGINT NOT NULL, owner_epoch BIGINT NOT NULL CHECK (owner_epoch > 0),"
    "  registration_epoch BIGINT NOT NULL CHECK (registration_epoch > 0),"
    "  replayed_through BIGINT NOT NULL CHECK (replayed_through >= 0), expires_db_ms BIGINT NOT NULL,"
    "  PRIMARY KEY (world_id, map_id, region_id));"
    "CREATE INDEX idx_ready_proof_owner ON region_ready_proof(owner_node, owner_boot);"
    "CREATE INDEX idx_world_regions_owner ON world_regions(owner_node, owner_boot);",
};
constexpr int kPgLatest = int(sizeof(kPgMigrations) / sizeof(kPgMigrations[0]));

std::vector<Param> RegionParams(const RegionKey& r) { return {Param::I(S(r.world)), Param::I(S(r.map)), Param::I(S(r.region))}; }

// Maps a failed statement: constraint (class 23) -> Conflict, everything else (connection, serialization) -> Io.
WErr Fail(const pg::Result& res) { return res.SqlState().rfind("23", 0) == 0 ? WErr::Conflict : WErr::Io; }

struct RegionRow {
    bool exists = false;
    uint64_t node = 0, boot = 0, epoch = 0, seq = 0;
    int64_t expires = 0, now = 0;
};

// Locks the region row (FOR UPDATE) when it exists, THEN reads the DB clock in a separate statement, so the
// clock is taken after any lock wait (a clock projected in the locking SELECT may predate the wait).
WErr LockRegion(pg::Conn& c, const RegionKey& r, RegionRow& out)
{
    auto res = c.Exec("SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq"
                      " FROM world_regions WHERE world_id=$1 AND map_id=$2 AND region_id=$3 FOR UPDATE",
                      RegionParams(r));
    if (!res.Ok()) return WErr::Io;
    out = RegionRow{};
    if (res.Rows() == 1) {
        out.exists = true;
        out.node = U(res.I(0, 0)); out.boot = U(res.I(0, 1)); out.epoch = U(res.I(0, 2));
        out.expires = res.I(0, 3); out.seq = U(res.I(0, 4));
    }
    auto now = c.Exec(std::string("SELECT ") + kNow);
    if (!now.Ok() || now.Rows() != 1) return WErr::Io;
    out.now = now.I(0, 0);
    return WErr::Ok;
}

WErr CheckFence(pg::Conn& c, const Fence& f, uint64_t expectedSeq, RegionRow& row)
{
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;
    if (row.seq != expectedSeq) return WErr::Conflict;
    return WErr::Ok;
}

// Final fence with a fresh clock reading at the end of the transaction.
WErr AdvanceSeq(pg::Conn& c, const Fence& f, uint64_t expectedSeq, uint64_t seq)
{
    auto p = RegionParams(f.region);
    p.push_back(Param::I(S(seq)));
    p.push_back(Param::I(S(f.owner.node)));
    p.push_back(Param::I(S(f.owner.boot)));
    p.push_back(Param::I(S(f.epoch)));
    p.push_back(Param::I(S(expectedSeq)));
    auto res = c.Exec(std::string("UPDATE world_regions SET committed_seq=$4 WHERE world_id=$1 AND map_id=$2 AND region_id=$3"
                                  " AND owner_node=$5 AND owner_boot=$6 AND epoch=$7 AND committed_seq=$8 AND lease_expires_ms > ") + kNow,
                      p);
    if (!res.Ok()) return WErr::Io;
    return res.Affected() == 1 ? WErr::Ok : WErr::ExpiredLease;
}

bool InsertEvent(pg::Conn& c, const RegionKey& r, uint64_t seq, uint64_t epoch, uint32_t type, const std::string& payload)
{
    auto p = RegionParams(r);
    p.push_back(Param::I(S(seq)));
    p.push_back(Param::I(S(epoch)));
    p.push_back(Param::I(type));
    p.push_back(Param::B(payload));
    return c.Exec("INSERT INTO world_events(world_id, map_id, region_id, seq, epoch, type, payload) VALUES($1,$2,$3,$4,$5,$6,$7)", p).Ok();
}

WErr LookupRequest(pg::Conn& c, const RequestId& id, int kind, uint64_t target, const std::string& fp, uint64_t& seq, int& slot)
{
    auto res = c.Exec("SELECT kind, target, seq, slot, fingerprint FROM world_requests WHERE request_hi=$1 AND request_lo=$2",
                      {Param::I(S(id.hi)), Param::I(S(id.lo))});
    if (!res.Ok()) return WErr::Io;
    if (res.Rows() == 0) return WErr::NotFound;
    if (res.I(0, 0) != kind || U(res.I(0, 1)) != target || res.Bytea(0, 4) != fp) return WErr::Conflict;
    seq = U(res.I(0, 2));
    slot = int(res.I(0, 3));
    return WErr::Ok;
}

bool RecordRequest(pg::Conn& c, const RequestId& id, int kind, uint64_t target, const std::string& fp, uint64_t seq, int slot)
{
    return c.Exec("INSERT INTO world_requests(request_hi, request_lo, kind, target, fingerprint, seq, slot) VALUES($1,$2,$3,$4,$5,$6,$7)",
                  {Param::I(S(id.hi)), Param::I(S(id.lo)), Param::I(kind), Param::I(S(target)), Param::B(fp), Param::I(S(seq)),
                   Param::I(slot)})
        .Ok();
}

WErr IdInUse(pg::Conn& c, uint64_t world, uint64_t id, bool& used)
{
    auto res = c.Exec("SELECT 1 FROM world_entities WHERE world_id=$1 AND entity_id=$2 UNION ALL "
                      "SELECT 1 FROM world_ground_items WHERE world_id=$1 AND entity_id=$2 LIMIT 1",
                      {Param::I(S(world)), Param::I(S(id))});
    if (!res.Ok()) return WErr::Io;
    used = res.Rows() > 0;
    return WErr::Ok;
}

// Distributed enforcement: lock the caller's node row FOR SHARE (to commit), then check registration + policy.
WErr CheckRegistration(pg::Conn& c, const NodeIdentity& who)
{
    // Step 1: take the node row lock (Register/SetPolicy hold it exclusively while they change node or policy).
    auto node = c.Exec("SELECT active_boot, role, registration_epoch FROM registry_nodes WHERE node_id=$1 FOR SHARE",
                       {Param::I(S(who.node))});
    if (!node.Ok()) return WErr::Io;
    if (node.Rows() != 1) return WErr::NotOwner;
    // Step 2: read the policy in a NEW statement, after the lock wait, so a policy change committed while we
    // waited is visible (a policy column read in the locking SELECT could predate the wait).
    auto pol = c.Exec("SELECT enabled, authorized_role FROM registry_node_policy WHERE node_id=$1", {Param::I(S(who.node))});
    if (!pol.Ok()) return WErr::Io;
    if (pol.Rows() != 1) return WErr::NotOwner;
    const bool ok = U(node.I(0, 0)) == who.boot && node.I(0, 1) == 3 /*Map*/ && node.I(0, 2) > 0 &&
                    pol.Text(0, 0) == "t" && pol.I(0, 1) == 3;
    return ok ? WErr::Ok : WErr::NotOwner;
}

} // namespace

bool ApplyPgSchema(pg::Conn& c, std::string& error)
{
    pg::Tx t(c);
    if (!t.begun()) { error = c.LastError(); return false; }
    // Serialize concurrent first starts of several nodes against the same database.
    if (!c.Run("SELECT pg_advisory_xact_lock(7469382910)") ||
        !c.Run("CREATE TABLE IF NOT EXISTS mmo_schema_version (version INTEGER NOT NULL)")) {
        error = c.LastError();
        return false;
    }
    auto v = c.Exec("SELECT version FROM mmo_schema_version");
    if (!v.Ok()) { error = c.LastError(); return false; }
    int version = 0;
    if (v.Rows() == 0) {
        if (!c.Run("INSERT INTO mmo_schema_version VALUES (0)")) { error = c.LastError(); return false; }
    } else {
        version = int(v.I(0, 0));
    }
    if (version > kPgLatest) { error = "database schema is newer than this server build"; return false; }
    for (; version < kPgLatest; ++version) {
        if (!c.Run(kPgMigrations[version]) ||
            !c.Exec("UPDATE mmo_schema_version SET version=$1", {Param::I(version + 1)}).Ok()) {
            error = c.LastError();
            return false;
        }
    }
    if (!t.Commit()) { error = c.LastError(); return false; }
    return true;
}

std::unique_ptr<PgWorldStore> PgWorldStore::Open(const std::string& conninfo, std::string& error)
{
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ApplyPgSchema(*c, error)) return nullptr;
    return std::unique_ptr<PgWorldStore>(new PgWorldStore(std::move(c)));
}

WResult<Lease> PgWorldStore::Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs)
{
    if (who.node == 0 || who.boot == 0 || ttlMs == 0 || ttlMs > kMaxTtlMs) return WErr::InvalidInput;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return WErr::Io;
    if (requireRegistration_)
        if (WErr e = CheckRegistration(c, who); e != WErr::Ok) return e;
    // Make sure the row exists so FOR UPDATE can serialize competing acquirers.
    if (!c.Exec("INSERT INTO world_regions(world_id, map_id, region_id) VALUES($1,$2,$3) ON CONFLICT DO NOTHING",
                RegionParams(r)).Ok())
        return WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, r, row); e != WErr::Ok) return e;
    const bool mine = row.node == who.node && row.boot == who.boot;
    const bool valid = row.expires > row.now;
    if (valid && !mine) return WErr::LeaseHeld;
    Lease l;
    l.region = r;
    l.owner = who;
    l.dbNowMs = row.now;
    l.committedSeq = row.seq;
    if (valid && mine) {
        l.epoch = row.epoch;
        l.expiresAtMs = row.expires;
        return t.Commit() ? WResult<Lease>(l) : WResult<Lease>(WErr::Io);
    }
    l.epoch = row.epoch + 1;
    l.expiresAtMs = row.now + ttlMs;
    auto p = RegionParams(r);
    p.push_back(Param::I(S(who.node)));
    p.push_back(Param::I(S(who.boot)));
    p.push_back(Param::I(S(l.epoch)));
    p.push_back(Param::I(l.expiresAtMs));
    if (!c.Exec("UPDATE world_regions SET owner_node=$4, owner_boot=$5, epoch=$6, lease_expires_ms=$7"
                " WHERE world_id=$1 AND map_id=$2 AND region_id=$3", p).Ok())
        return WErr::Io;
    if (!t.Commit()) return WErr::Io;
    return l;
}

WResult<Lease> PgWorldStore::Renew(const Fence& f, uint32_t ttlMs)
{
    if (ttlMs == 0 || ttlMs > kMaxTtlMs) return WErr::InvalidInput;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return WErr::Io;
    if (requireRegistration_)
        if (WErr e = CheckRegistration(c, f.owner); e != WErr::Ok) return e;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;
    auto p = RegionParams(f.region);
    p.push_back(Param::I(row.now + ttlMs));
    if (!c.Exec("UPDATE world_regions SET lease_expires_ms=$4 WHERE world_id=$1 AND map_id=$2 AND region_id=$3", p).Ok() ||
        !t.Commit())
        return WErr::Io;
    Lease l;
    l.region = f.region;
    l.owner = f.owner;
    l.epoch = f.epoch;
    l.dbNowMs = row.now;
    l.expiresAtMs = row.now + ttlMs;
    l.committedSeq = row.seq;
    return l;
}

WResult<persist::Unit> PgWorldStore::Release(const Fence& f)
{
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (!c.Exec("UPDATE world_regions SET lease_expires_ms=0 WHERE world_id=$1 AND map_id=$2 AND region_id=$3",
                RegionParams(f.region)).Ok() ||
        !t.Commit())
        return WErr::Io;
    return persist::Unit{};
}

WResult<uint64_t> PgWorldStore::Append(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                       std::vector<Event> events, const std::vector<EntityState>& upserts)
{
    std::string fpb;
    if (WErr e = AppendFp(f, expectedSeq, events, upserts, fpb); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return WErr::Io;
    uint64_t prevSeq = 0;
    int unused = 0;
    // Lock the region first so the request lookup and the write are serialized with other writers.
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    WErr r = LookupRequest(c, request, kReqAppend, f.region.region, fpb, prevSeq, unused);
    if (r == WErr::Ok) return prevSeq;
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;
    for (const auto& u : upserts) {
        auto cur = c.Exec("SELECT generation, version, map_id, region_id, kind, alive FROM world_entities"
                          " WHERE world_id=$1 AND entity_id=$2 FOR UPDATE",
                          {Param::I(S(f.region.world)), Param::I(S(u.entityId))});
        if (!cur.Ok()) return WErr::Io;
        if (cur.Rows() == 1) {
            const uint64_t g = U(cur.I(0, 0)), v = U(cur.I(0, 1));
            if (u.generation < g || (u.generation == g && u.version <= v)) return WErr::Conflict;
            if (U(cur.I(0, 2)) != f.region.map || U(cur.I(0, 3)) != f.region.region) return WErr::NotOwner;
            if (uint32_t(cur.I(0, 4)) != u.kind) return WErr::Conflict;
            if (u.generation == g && cur.Text(0, 5) == "f" && u.alive) return WErr::Conflict;
        } else {
            bool used = false;
            if (WErr e = IdInUse(c, f.region.world, u.entityId, used); e != WErr::Ok) return e;
            if (used) return WErr::Conflict;
        }
        auto up = c.Exec("INSERT INTO world_entities(world_id, entity_id, map_id, region_id, kind, generation, version, alive, state)"
                         " VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9) ON CONFLICT (world_id, entity_id) DO UPDATE SET kind=EXCLUDED.kind,"
                         " generation=EXCLUDED.generation, version=EXCLUDED.version, alive=EXCLUDED.alive, state=EXCLUDED.state",
                         {Param::I(S(f.region.world)), Param::I(S(u.entityId)), Param::I(S(f.region.map)),
                          Param::I(S(f.region.region)), Param::I(u.kind), Param::I(S(u.generation)), Param::I(S(u.version)),
                          Param::T(u.alive ? "true" : "false"), Param::B(u.state)});
        if (!up.Ok()) return Fail(up);
    }
    uint64_t seq = expectedSeq;
    for (auto& e : events) {
        e.seq = ++seq;
        e.epoch = f.epoch;
        if (!InsertEvent(c, f.region, e.seq, e.epoch, e.type, e.payload)) return WErr::Io;
    }
    if (!RecordRequest(c, request, kReqAppend, f.region.region, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return seq;
}

WResult<KillOutcome> PgWorldStore::CommitKill(const Fence& f, uint64_t expectedSeq, const KillRequest& k)
{
    std::string fpb;
    if (WErr e = KillFp(f, k, fpb); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(c, k.request, kReqKill, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Ok) return KillOutcome{true, prevSeq};
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;

    auto ent = c.Exec("SELECT generation, alive, version, map_id, region_id, kind FROM world_entities"
                      " WHERE world_id=$1 AND entity_id=$2 FOR UPDATE",
                      {Param::I(S(f.region.world)), Param::I(S(k.entityId))});
    if (!ent.Ok()) return WErr::Io;
    if (ent.Rows() == 0) return WErr::NotFound;
    if (ent.I(0, 5) != 2) return WErr::InvalidInput;
    if (U(ent.I(0, 3)) != f.region.map || U(ent.I(0, 4)) != f.region.region) return WErr::NotOwner;
    if (U(ent.I(0, 0)) != k.generation || ent.Text(0, 1) == "f") return WErr::Conflict;
    const uint64_t version = U(ent.I(0, 2)) + 1;
    const uint64_t seq = expectedSeq + 1;

    auto kill = c.Exec("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
                       " VALUES($1,$2,$3,$4,$5,$6,$7)",
                       {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation)),
                        Param::I(k.killerCharacterId), Param::I(S(k.request.hi)), Param::I(S(k.request.lo)), Param::I(S(seq))});
    if (!kill.Ok()) return Fail(kill);
    if (!c.Exec("UPDATE world_entities SET alive=false, version=$3, state=$4 WHERE world_id=$1 AND entity_id=$2",
                {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(version)), Param::B(k.finalState)}).Ok())
        return WErr::Io;

    auto cur = c.Exec("SELECT exp, gold FROM characters WHERE id=$1 FOR UPDATE", {Param::I(k.killerCharacterId)});
    if (!cur.Ok()) return WErr::Io;
    if (cur.Rows() == 0) return WErr::NotFound;
    const int64_t exp = std::min(kMaxCharValue, cur.I(0, 0) + k.expReward);
    const int64_t gold = std::min(kMaxCharValue, cur.I(0, 1) + k.goldReward);
    if (!c.Exec("UPDATE characters SET exp=$2, gold=$3, data_version = data_version + 1 WHERE id=$1",
                {Param::I(k.killerCharacterId), Param::I(exp), Param::I(gold)}).Ok())
        return WErr::Io;

    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(c, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        auto ins = c.Exec("INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count)"
                          " VALUES($1,$2,$3,$4,$5,$6,$7)",
                          {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)),
                           Param::I(S(f.region.map)), Param::I(S(f.region.region)), Param::I(d.itemId), Param::I(d.count)});
        if (!ins.Ok()) return Fail(ins);
    }
    if (!InsertEvent(c, f.region, seq, f.epoch, 1, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(c, k.request, kReqKill, k.entityId, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return KillOutcome{false, seq};
}

WResult<PickupOutcome> PgWorldStore::CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p)
{
    std::string fpb;
    if (WErr e = PickupFp(f, p, fpb); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    uint64_t prevSeq = 0;
    int prevSlot = -1;
    WErr r = LookupRequest(c, p.request, kReqPickup, p.entityId, fpb, prevSeq, prevSlot);
    if (r == WErr::Ok) return PickupOutcome{true, prevSeq, prevSlot};
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;

    auto item = c.Exec("SELECT item_id, count, taken_by, map_id, region_id FROM world_ground_items"
                       " WHERE world_id=$1 AND entity_id=$2 AND generation=$3 FOR UPDATE",
                       {Param::I(S(f.region.world)), Param::I(S(p.entityId)), Param::I(S(p.generation))});
    if (!item.Ok()) return WErr::Io;
    if (item.Rows() == 0) return WErr::NotFound;
    if (U(item.I(0, 3)) != f.region.map || U(item.I(0, 4)) != f.region.region) return WErr::NotOwner;
    if (item.I(0, 2) != 0) return WErr::AlreadyTaken;
    const int64_t itemId = item.I(0, 0), count = item.I(0, 1);

    // Lock the character row: serializes inventory changes for this character across all writers.
    auto ch = c.Exec("SELECT id FROM characters WHERE id=$1 FOR UPDATE", {Param::I(p.characterId)});
    if (!ch.Ok()) return WErr::Io;
    if (ch.Rows() == 0) return WErr::NotFound;

    int slot = -1;
    auto same = c.Exec("SELECT slot, count FROM inventory WHERE character_id=$1 AND item_id=$2 AND slot < $3 ORDER BY slot LIMIT 1",
                       {Param::I(p.characterId), Param::I(itemId), Param::I(p.maxSlots)});
    if (!same.Ok()) return WErr::Io;
    if (same.Rows() == 1) {
        slot = int(same.I(0, 0));
        if (same.I(0, 1) > kMaxStack - count) return WErr::InventoryFull;
        if (!c.Exec("UPDATE inventory SET count = count + $3 WHERE character_id=$1 AND slot=$2",
                    {Param::I(p.characterId), Param::I(slot), Param::I(count)}).Ok())
            return WErr::Io;
    } else {
        auto used = c.Exec("SELECT slot FROM inventory WHERE character_id=$1 ORDER BY slot", {Param::I(p.characterId)});
        if (!used.Ok()) return WErr::Io;
        int next = 0;
        for (int i = 0; i < used.Rows(); i++) {
            if (used.I(i, 0) != next) break;
            ++next;
        }
        if (next >= p.maxSlots) return WErr::InventoryFull;
        slot = next;
        auto ins = c.Exec("INSERT INTO inventory(character_id, slot, item_id, count) VALUES($1,$2,$3,$4)",
                          {Param::I(p.characterId), Param::I(slot), Param::I(itemId), Param::I(count)});
        if (!ins.Ok()) return Fail(ins);
    }
    if (!c.Exec("UPDATE characters SET data_version = data_version + 1 WHERE id=$1", {Param::I(p.characterId)}).Ok())
        return WErr::Io;
    auto take = c.Exec("UPDATE world_ground_items SET taken_by=$4 WHERE world_id=$1 AND entity_id=$2 AND generation=$3 AND taken_by=0",
                       {Param::I(S(f.region.world)), Param::I(S(p.entityId)), Param::I(S(p.generation)), Param::I(p.characterId)});
    if (!take.Ok()) return WErr::Io;
    if (take.Affected() != 1) return WErr::AlreadyTaken;

    const uint64_t seq = expectedSeq + 1;
    if (!InsertEvent(c, f.region, seq, f.epoch, 2, p.eventPayload)) return WErr::Io;
    if (!RecordRequest(c, p.request, kReqPickup, p.entityId, fpb, seq, slot)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return PickupOutcome{false, seq, slot};
}

WResult<RegionSnapshot> PgWorldStore::LoadRegion(const RegionKey& r)
{
    pg::Conn& c = *conn_;
    // REPEATABLE READ: lease, entities and items form one consistent cut.
    if (!c.Idle() || !c.Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) return WErr::Io;
    struct End { pg::Conn& c; ~End() { if (!c.Idle()) c.Run("ROLLBACK"); if (c.Healthy() && !c.Idle()) c.Reset(); } } end{c};
    RegionSnapshot snap;
    auto reg = c.Exec(std::string("SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq, ") + kNow +
                          " FROM world_regions WHERE world_id=$1 AND map_id=$2 AND region_id=$3",
                      RegionParams(r));
    if (!reg.Ok()) return WErr::Io;
    snap.lease.region = r;
    if (reg.Rows() == 1) {
        snap.lease.owner = {U(reg.I(0, 0)), U(reg.I(0, 1))};
        snap.lease.epoch = U(reg.I(0, 2));
        snap.lease.expiresAtMs = reg.I(0, 3);
        snap.lease.committedSeq = U(reg.I(0, 4));
        snap.lease.dbNowMs = reg.I(0, 5);
    }
    auto e = c.Exec("SELECT entity_id, kind, generation, version, alive, state FROM world_entities"
                    " WHERE world_id=$1 AND map_id=$2 AND region_id=$3 ORDER BY entity_id",
                    RegionParams(r));
    if (!e.Ok()) return WErr::Io;
    for (int i = 0; i < e.Rows(); i++)
        snap.entities.push_back({U(e.I(i, 0)), uint32_t(e.I(i, 1)), U(e.I(i, 2)), U(e.I(i, 3)), e.Text(i, 4) == "t", e.Bytea(i, 5)});
    auto g = c.Exec("SELECT entity_id, generation, item_id, count FROM world_ground_items"
                    " WHERE world_id=$1 AND map_id=$2 AND region_id=$3 AND taken_by=0 ORDER BY entity_id",
                    RegionParams(r));
    if (!g.Ok()) return WErr::Io;
    for (int i = 0; i < g.Rows(); i++) snap.items.push_back({U(g.I(i, 0)), U(g.I(i, 1)), int32_t(g.I(i, 2)), int32_t(g.I(i, 3))});
    return snap;
}

WResult<std::vector<Event>> PgWorldStore::ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max)
{
    if (max == 0 || max > 4096) return WErr::InvalidInput;
    auto p = RegionParams(r);
    p.push_back(Param::I(S(afterSeq)));
    p.push_back(Param::I(max));
    auto res = conn_->Exec("SELECT seq, epoch, type, payload FROM world_events WHERE world_id=$1 AND map_id=$2 AND region_id=$3"
                           " AND seq > $4 ORDER BY seq LIMIT $5",
                           p);
    if (!res.Ok()) return WErr::Io;
    std::vector<Event> out;
    for (int i = 0; i < res.Rows(); i++) out.push_back({U(res.I(i, 0)), U(res.I(i, 1)), uint32_t(res.I(i, 2)), res.Bytea(i, 3)});
    return out;
}

} // namespace mmo::store
