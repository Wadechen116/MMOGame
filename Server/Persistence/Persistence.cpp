#include "Persistence.h"
#include "Crypto.h"
#include "RepoRules.h"

#include "TownOutboxMark.h"  // lane outbox (R-64)
#include "sqlite3.h"

#include <bitset>
#include <cctype>
#include <cmath>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace mmo::persist {

using rules::ValidIdent;
using rules::ValidRecord;

const char* ToString(Error e)
{
    switch (e) {
    case Error::Ok: return "Ok";
    case Error::InvalidInput: return "InvalidInput";
    case Error::UsernameTaken: return "UsernameTaken";
    case Error::InvalidCredentials: return "InvalidCredentials";
    case Error::NameTaken: return "NameTaken";
    case Error::NotFound: return "NotFound";
    case Error::ForeignKey: return "ForeignKey";
    case Error::AlreadyInGuild: return "AlreadyInGuild";
    case Error::NotInGuild: return "NotInGuild";
    case Error::GuildFull: return "GuildFull";
    case Error::StaleSnapshot: return "StaleSnapshot";
    case Error::Io: return "Io";
    case Error::NotOwner: return "NotOwner";
    case Error::LeaseExpired: return "LeaseExpired";
    case Error::LeaseHeld: return "LeaseHeld";
    case Error::Unregistered: return "Unregistered";
    case Error::NotAuthorized: return "NotAuthorized";
    case Error::OpConflict: return "OpConflict";
    case Error::OpIdsExhausted: return "OpIdsExhausted";
    case Error::TicketInvalid: return "TicketInvalid";
    case Error::TicketExpired: return "TicketExpired";
    case Error::TicketConsumed: return "TicketConsumed";
    case Error::OwnershipLost: return "OwnershipLost";
    case Error::SchemaTooNew: return "SchemaTooNew";
    case Error::SchemaUpgradeRequired: return "SchemaUpgradeRequired";
    case Error::LockBusy: return "LockBusy";
    }
    return "Unknown";
}

// Identity DDL (plan R2 §5). IF NOT EXISTS: a v14 DB made by offline local-init may already carry the table when the
// 14->15 migration runs. STRICT needs SQLite >= 3.37 (checked below at compile time and in CappedOpen at run time).
// no_insert covers INSERT OR REPLACE / REPLACE / UPSERT / INSERT OR IGNORE (BEFORE INSERT fires before conflict
// resolution; the delete REPLACE performs does not fire DELETE triggers). Scope: cooperative writers only; DROP
// TABLE / DROP TRIGGER by the DB owner is detected by the per-transaction guard, not prevented.
#define MMO_DB_IDENTITY_DDL \
    "CREATE TABLE IF NOT EXISTS mmo_db_identity (" \
    "  k INTEGER PRIMARY KEY CHECK (k = 1)," \
    "  db_instance_id TEXT NOT NULL CHECK (length(db_instance_id) BETWEEN 8 AND 64" \
    "                                      AND db_instance_id NOT GLOB '*[^A-Za-z0-9_-]*')," \
    "  created_by TEXT NOT NULL) STRICT;" \
    "CREATE TRIGGER IF NOT EXISTS mmo_db_identity_no_insert BEFORE INSERT ON mmo_db_identity" \
    "  WHEN (SELECT count(*) FROM mmo_db_identity) > 0 BEGIN SELECT RAISE(ABORT, 'identity immutable'); END;" \
    "CREATE TRIGGER IF NOT EXISTS mmo_db_identity_no_update BEFORE UPDATE ON mmo_db_identity" \
    "  BEGIN SELECT RAISE(ABORT, 'identity immutable'); END;" \
    "CREATE TRIGGER IF NOT EXISTS mmo_db_identity_no_delete BEFORE DELETE ON mmo_db_identity" \
    "  BEGIN SELECT RAISE(ABORT, 'identity immutable'); END;"

// Schema16 step B: SHA-256 over the big-endian u64 thresholds of the approved curves, derived independently of the C++
// builders (exact integer arithmetic: 10*L^3 for L = 1..1000; floor(100*3^(L-1)/2^(L-1)) for L = 1..100, every value
// from the first one above UINT32_MAX on replaced by UINT32_MAX). Re-checked against the builders before any upgrade.
#define MMO_EXP16_CURVE_SHA256 "7f2f113f66a56440c5ff10bb1392fdffb6e3ff45e1cd52bb53ab40553c9aeec5"
#define MMO_EXP16_LEGACY_CURVE_SHA256 "80182f3756fc87607a00233b91dd11a15a9b67fd3161cba32aeb1bab8834cc9c"

static_assert(SQLITE_VERSION_NUMBER >= 3037000, "mmo_db_identity uses STRICT (SQLite >= 3.37)");

namespace {

// RAII prepared statement.
class Stmt {
public:
    Stmt(sqlite3* db, const char* sql)
    {
        if (sqlite3_prepare_v2(db, sql, -1, &s_, nullptr) != SQLITE_OK) s_ = nullptr;
    }
    ~Stmt() { sqlite3_finalize(s_); }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    bool valid() const { return s_ != nullptr; }
    sqlite3_stmt* get() const { return s_; }
    void Bind(int i, int64_t v) { sqlite3_bind_int64(s_, i, v); }
    void Bind(int i, double v) { sqlite3_bind_double(s_, i, v); }
    void Bind(int i, const std::string& v) { sqlite3_bind_text(s_, i, v.data(), int(v.size()), SQLITE_TRANSIENT); }
    int Step() { return sqlite3_step(s_); }
    int64_t Int(int c) const { return sqlite3_column_int64(s_, c); }
    double Real(int c) const { return sqlite3_column_double(s_, c); }
    std::string Text(int c) const
    {
        auto* p = reinterpret_cast<const char*>(sqlite3_column_text(s_, c));
        return p ? std::string(p, size_t(sqlite3_column_bytes(s_, c))) : std::string();
    }

private:
    sqlite3_stmt* s_ = nullptr;
};

bool Exec(sqlite3* db, const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

// Scoped transaction built on SAVEPOINT so it nests safely inside a caller's transaction:
// Commit() releases only this level (outermost level commits); destruction without Commit()
// rolls back only the work done inside this scope and never commits the caller's pending writes.
// The OUTERMOST level runs the cap guard (detail::CapGuardCheck) right after its SAVEPOINT; on a mismatch it rolls
// back and begun() is false with failure() == OwnershipLost.
// R-33: at the OUTERMOST level a Write scope first takes the file write lock with BEGIN IMMEDIATE (busy_timeout
// waits for it), then nests the SAVEPOINT. A deferred top-level SAVEPOINT took a read snapshot in the cap guard and
// its later read->write upgrade failed at once with SQLITE_BUSY / SQLITE_BUSY_SNAPSHOT (no busy-handler retry) when
// another connection had committed or held the write lock -> Error::Io. Read scopes stay deferred (BEGIN). Nested
// scopes inherit the caller's transaction; the mode is ignored there.
class Txn {
public:
    enum class Mode { Write, Read };
    explicit Txn(sqlite3* db, Mode mode = Mode::Write) : db_(db)
    {
        const bool top = sqlite3_get_autocommit(db) != 0;
        if (top) {
#ifndef MMO_R33_MUTANT_DEFERRED  // mutant: old deferred top-level start (regression test must fail)
            outer_ = Exec(db, mode == Mode::Write ? "BEGIN IMMEDIATE" : "BEGIN");
#else
            (void)mode;
            outer_ = Exec(db, "BEGIN");
#endif
            if (!outer_) {
                lost_ = detail::CapOwnershipLost(db);
                return;
            }
        }
        active_ = Exec(db, "SAVEPOINT mmo_txn");
        if (active_ && top && !detail::CapGuardCheck(db)) {
            Exec(db_, "ROLLBACK TO mmo_txn");
            Exec(db_, "RELEASE mmo_txn");
            active_ = false;
            lost_ = true;
        } else if (!active_ && detail::CapOwnershipLost(db)) {
            lost_ = true;
        }
        if (!active_) EndOuter();
    }
    ~Txn()
    {
        if (active_) {
            Exec(db_, "ROLLBACK TO mmo_txn");
            Exec(db_, "RELEASE mmo_txn");
        }
        EndOuter();
    }
    Txn(const Txn&) = delete;
    Txn& operator=(const Txn&) = delete;
    bool begun() const { return active_; }
    Error failure() const { return lost_ ? Error::OwnershipLost : Error::Io; }
    bool Commit()
    {
        if (!active_) return false;
        if (!Exec(db_, "RELEASE mmo_txn")) return false;  // destructor will roll back
        active_ = false;
        if (outer_) {
            if (!Exec(db_, "COMMIT")) return false;  // destructor rolls the outer transaction back
            outer_ = false;
        }
        return true;
    }

private:
    void EndOuter()
    {
        if (outer_) {
            Exec(db_, "ROLLBACK");
            outer_ = false;
        }
    }
    sqlite3* db_;
    bool outer_ = false;
    bool active_ = false;
    bool lost_ = false;
};

Error MapConstraint(sqlite3* db, Error uniqueErr)
{
    int ext = sqlite3_extended_errcode(db);
    if (ext == SQLITE_CONSTRAINT_UNIQUE || ext == SQLITE_CONSTRAINT_PRIMARYKEY) return uniqueErr;
    if (ext == SQLITE_CONSTRAINT_FOREIGNKEY) return Error::ForeignKey;
    if ((ext & 0xff) == SQLITE_CONSTRAINT) return Error::InvalidInput;
    return Error::Io;
}

// Forward-only migrations. Index i upgrades schema version i -> i+1. Never edit a shipped entry.
const char* const kMigrations[] = {
    // v1: accounts, characters, inventory, equipment
    "CREATE TABLE accounts ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  username TEXT NOT NULL UNIQUE COLLATE NOCASE,"
    "  password_hash TEXT NOT NULL,"
    "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE characters ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
    "  name TEXT NOT NULL UNIQUE COLLATE NOCASE,"
    "  class_id INTEGER NOT NULL CHECK (class_id BETWEEN 0 AND 15),"
    "  level INTEGER NOT NULL DEFAULT 1 CHECK (level >= 1),"
    "  exp INTEGER NOT NULL DEFAULT 0 CHECK (exp >= 0),"
    "  hp INTEGER NOT NULL DEFAULT 0, mp INTEGER NOT NULL DEFAULT 0,"
    "  gold INTEGER NOT NULL DEFAULT 0 CHECK (gold >= 0),"
    "  map_id INTEGER NOT NULL DEFAULT 0, x REAL NOT NULL DEFAULT 0, y REAL NOT NULL DEFAULT 0,"
    "  str INTEGER NOT NULL DEFAULT 0, dex INTEGER NOT NULL DEFAULT 0,"
    "  intel INTEGER NOT NULL DEFAULT 0, vit INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX idx_characters_account ON characters(account_id);"
    "CREATE TABLE inventory ("
    "  character_id INTEGER NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  slot INTEGER NOT NULL CHECK (slot >= 0),"
    "  item_id INTEGER NOT NULL CHECK (item_id > 0),"
    "  count INTEGER NOT NULL CHECK (count > 0),"
    "  PRIMARY KEY (character_id, slot)"
    ");"
    "CREATE TABLE equipment ("
    "  character_id INTEGER NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  equip_slot INTEGER NOT NULL CHECK (equip_slot >= 0),"
    "  item_id INTEGER NOT NULL CHECK (item_id > 0),"
    "  PRIMARY KEY (character_id, equip_slot)"
    ");",
    // v2: guilds
    "CREATE TABLE guilds ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  name TEXT NOT NULL UNIQUE COLLATE NOCASE,"
    "  leader_id INTEGER NOT NULL REFERENCES characters(id),"
    "  created_at INTEGER NOT NULL DEFAULT (strftime('%s','now'))"
    ");"
    "CREATE TABLE guild_members ("
    "  guild_id INTEGER NOT NULL REFERENCES guilds(id) ON DELETE CASCADE,"
    "  character_id INTEGER NOT NULL UNIQUE REFERENCES characters(id) ON DELETE CASCADE,"
    "  rank INTEGER NOT NULL CHECK (rank BETWEEN 0 AND 2),"
    "  PRIMARY KEY (guild_id, character_id)"
    ");"
    // A deleted leader character disbands the guild.
    "CREATE TRIGGER trg_guild_leader_deleted BEFORE DELETE ON characters "
    "BEGIN DELETE FROM guilds WHERE leader_id = OLD.id; END;",
    // v3: shared authoritative world (WorldStore). uint64 ids are stored bit-cast into INTEGER.
    // data_version: bumped by every grant committed directly in the DB (WorldStore kill rewards / pickups).
    // A character snapshot taken before such a grant carries an older version and is rejected (StaleSnapshot).
    "ALTER TABLE characters ADD COLUMN data_version INTEGER NOT NULL DEFAULT 0;"
    "CREATE TABLE world_regions ("
    "  world_id INTEGER NOT NULL, map_id INTEGER NOT NULL, region_id INTEGER NOT NULL,"
    "  owner_node INTEGER NOT NULL DEFAULT 0, owner_boot INTEGER NOT NULL DEFAULT 0,"
    "  epoch INTEGER NOT NULL DEFAULT 0 CHECK (epoch >= 0),"
    "  lease_expires_ms INTEGER NOT NULL DEFAULT 0,"
    "  committed_seq INTEGER NOT NULL DEFAULT 0 CHECK (committed_seq >= 0),"
    "  PRIMARY KEY (world_id, map_id, region_id)"
    ");"
    "CREATE TABLE world_events ("
    "  world_id INTEGER NOT NULL, map_id INTEGER NOT NULL, region_id INTEGER NOT NULL,"
    "  seq INTEGER NOT NULL, epoch INTEGER NOT NULL, type INTEGER NOT NULL, payload BLOB NOT NULL,"
    "  PRIMARY KEY (world_id, map_id, region_id, seq)"
    ");"
    "CREATE TABLE world_entities ("
    "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL,"
    "  map_id INTEGER NOT NULL, region_id INTEGER NOT NULL, kind INTEGER NOT NULL,"
    "  generation INTEGER NOT NULL, version INTEGER NOT NULL, alive INTEGER NOT NULL, state BLOB NOT NULL,"
    "  PRIMARY KEY (world_id, entity_id)"
    ");"
    "CREATE INDEX idx_world_entities_region ON world_entities(world_id, map_id, region_id);"
    "CREATE TABLE world_ground_items ("
    "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL, generation INTEGER NOT NULL,"
    "  map_id INTEGER NOT NULL, region_id INTEGER NOT NULL,"
    "  item_id INTEGER NOT NULL CHECK (item_id > 0), count INTEGER NOT NULL CHECK (count > 0),"
    "  taken_by INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (world_id, entity_id, generation)"
    ");"
    "CREATE TABLE world_kills ("
    "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL, generation INTEGER NOT NULL,"
    "  killer_character_id INTEGER NOT NULL, request_hi INTEGER NOT NULL, request_lo INTEGER NOT NULL,"
    "  seq INTEGER NOT NULL,"
    "  PRIMARY KEY (world_id, entity_id, generation)"
    ");"
    "CREATE TABLE world_requests ("
    "  request_hi INTEGER NOT NULL, request_lo INTEGER NOT NULL, kind INTEGER NOT NULL,"
    "  target INTEGER NOT NULL, fingerprint BLOB NOT NULL, seq INTEGER NOT NULL, slot INTEGER NOT NULL,"
    "  PRIMARY KEY (request_hi, request_lo)"
    ");",
    // v4: persistent Registry (RegistryStore). Same meaning as PG v4. uint64 ids bit-cast into INTEGER; epoch/counter
    // columns CHECK >= 0, i.e. values must stay < 2^63 (an increment past that is refused, never wrapped).
    "CREATE TABLE registry_node_policy ("
    "  node_id INTEGER NOT NULL PRIMARY KEY,"
    "  authorized_role INTEGER NOT NULL CHECK (authorized_role BETWEEN 1 AND 4),"
    "  enabled INTEGER NOT NULL CHECK (enabled IN (0, 1))"
    ");"
    "CREATE TABLE registry_nodes ("
    "  node_id INTEGER NOT NULL PRIMARY KEY,"
    "  active_boot INTEGER NOT NULL DEFAULT 0,"
    "  registration_epoch INTEGER NOT NULL DEFAULT 0 CHECK (registration_epoch >= 0),"
    "  role INTEGER NOT NULL DEFAULT 0 CHECK (role BETWEEN 0 AND 4),"
    "  endpoint BLOB CHECK (endpoint IS NULL OR length(endpoint) IN (7, 19)),"
    "  capacity INTEGER NOT NULL DEFAULT 0 CHECK (capacity BETWEEN 0 AND 4294967295),"
    "  register_payload BLOB CHECK (register_payload IS NULL OR length(register_payload) <= 65536),"
    "  last_heartbeat_db_ms INTEGER NOT NULL DEFAULT 0,"
    "  players INTEGER NOT NULL DEFAULT 0 CHECK (players BETWEEN 0 AND 4294967295),"
    "  tick_p99_us INTEGER NOT NULL DEFAULT 0 CHECK (tick_p99_us BETWEEN 0 AND 4294967295),"
    "  ingress_permille INTEGER NOT NULL DEFAULT 0 CHECK (ingress_permille BETWEEN 0 AND 1000),"
    "  ready INTEGER NOT NULL DEFAULT 0 CHECK (ready IN (0, 1)),"
    "  draining INTEGER NOT NULL DEFAULT 0 CHECK (draining IN (0, 1)),"
    "  last_counter INTEGER NOT NULL DEFAULT 0 CHECK (last_counter >= 0),"
    "  last_heartbeat_payload BLOB CHECK (last_heartbeat_payload IS NULL OR length(last_heartbeat_payload) <= 65536)"
    ");"
    "CREATE TABLE registry_boots ("
    "  node_id INTEGER NOT NULL, boot_id INTEGER NOT NULL,"
    "  registration_epoch INTEGER NOT NULL CHECK (registration_epoch > 0),"
    "  admitted_db_ms INTEGER NOT NULL, retired_db_ms INTEGER,"
    "  PRIMARY KEY (node_id, boot_id)"
    ");"
    "CREATE TABLE registry_boot_admissions ("
    "  node_id INTEGER NOT NULL, boot_id INTEGER NOT NULL,"
    "  grant_id INTEGER NOT NULL UNIQUE CHECK (grant_id > 0),"
    "  authorized_role INTEGER NOT NULL CHECK (authorized_role BETWEEN 1 AND 4),"
    "  expected_registration_epoch INTEGER NOT NULL CHECK (expected_registration_epoch >= 0),"
    "  expires_db_ms INTEGER NOT NULL,"
    "  consumed_epoch INTEGER CHECK (consumed_epoch IS NULL OR consumed_epoch > 0),"
    "  PRIMARY KEY (node_id, boot_id)"
    ");"
    "CREATE TABLE registry_request_log ("
    "  request_hi INTEGER NOT NULL, request_lo INTEGER NOT NULL,"
    "  node_id INTEGER NOT NULL, boot_id INTEGER NOT NULL,"
    "  role INTEGER NOT NULL CHECK (role BETWEEN 1 AND 4),"
    "  message_type INTEGER NOT NULL CHECK (message_type BETWEEN 0 AND 65535),"
    "  request_payload BLOB NOT NULL CHECK (length(request_payload) <= 65536),"
    "  wire_status INTEGER NOT NULL CHECK (wire_status BETWEEN 0 AND 14),"
    "  response_payload BLOB NOT NULL CHECK (length(response_payload) <= 65536),"
    "  PRIMARY KEY (request_hi, request_lo)"
    ");"
    "CREATE TABLE region_ready_proof ("
    "  world_id INTEGER NOT NULL, map_id INTEGER NOT NULL, region_id INTEGER NOT NULL,"
    "  owner_node INTEGER NOT NULL, owner_boot INTEGER NOT NULL,"
    "  owner_epoch INTEGER NOT NULL CHECK (owner_epoch > 0),"
    "  registration_epoch INTEGER NOT NULL CHECK (registration_epoch > 0),"
    "  replayed_through INTEGER NOT NULL CHECK (replayed_through >= 0),"
    "  expires_db_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (world_id, map_id, region_id)"
    ");"
    "CREATE INDEX idx_ready_proof_owner ON region_ready_proof(owner_node, owner_boot);"
    "CREATE INDEX idx_world_regions_owner ON world_regions(owner_node, owner_boot);",
    // v5: character leases (SqliteGameStore). Same meaning as PG v5: exactly one writer (node, boot, epoch) per
    // character; expiry judged by the DB clock. owner_node/owner_boot are uint64 bit-cast; epoch CHECK >= 0.
    "CREATE TABLE character_leases ("
    "  character_id INTEGER NOT NULL PRIMARY KEY REFERENCES characters(id) ON DELETE CASCADE,"
    "  owner_node INTEGER NOT NULL, owner_boot INTEGER NOT NULL,"
    "  epoch INTEGER NOT NULL CHECK (epoch >= 0),"
    "  expires_db_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX idx_character_leases_owner ON character_leases(owner_node, owner_boot);",
    // v6: ground item positions (WorldStore drops lie where they fell after a restart). Same meaning as PG v6.
    // Expired ground items use the existing taken_by column: taken_by = -1 (kTakenByExpired) is a despawn tombstone
    // (never pickable, never returned by LoadRegion); > 0 = picked up by that character; 0 = on the ground.
    "ALTER TABLE world_ground_items ADD COLUMN x REAL NOT NULL DEFAULT 0;"
    "ALTER TABLE world_ground_items ADD COLUMN y REAL NOT NULL DEFAULT 0;",
    // v7: durable social chat (SocialStore.h) + guild membership generation. Same meaning as PG v7.
    // guild_members.generation comes from a monotonic counter on EVERY insert (trigger), so whichever path deletes a
    // membership (leave / kick / disband / cascade) invalidates it for good and a rejoin always gets a new one.
    // uint64 ids bit-cast into INTEGER; sequences / counters CHECK >= 0 (never past INT64_MAX).
    "CREATE TABLE guild_member_generation_counter ("
    "  id INTEGER NOT NULL PRIMARY KEY CHECK (id = 1), value INTEGER NOT NULL CHECK (value >= 0));"
    "ALTER TABLE guild_members ADD COLUMN generation INTEGER NOT NULL DEFAULT 0 CHECK (generation >= 0);"
    "INSERT INTO guild_member_generation_counter VALUES (1, (SELECT COUNT(*) FROM guild_members));"
    "UPDATE guild_members SET generation = (SELECT COUNT(*) FROM guild_members g2 WHERE g2.rowid <= guild_members.rowid);"
    "CREATE TRIGGER trg_guild_member_generation AFTER INSERT ON guild_members BEGIN"
    "  UPDATE guild_member_generation_counter SET value = value + 1 WHERE id = 1;"
    "  UPDATE guild_members SET generation = (SELECT value FROM guild_member_generation_counter WHERE id = 1)"
    "    WHERE rowid = NEW.rowid;"
    "END;"
    "CREATE TABLE social_messages ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  world_id INTEGER NOT NULL, sender_id INTEGER NOT NULL, client_hi INTEGER NOT NULL, client_lo INTEGER NOT NULL,"
    "  server_hi INTEGER NOT NULL CHECK (server_hi > 0), scope INTEGER NOT NULL CHECK (scope IN (1, 2)),"
    "  target_id INTEGER NOT NULL, body BLOB NOT NULL CHECK (length(body) BETWEEN 1 AND 512),"
    "  fingerprint BLOB NOT NULL CHECK (length(fingerprint) <= 1024),"
    "  recipient_count INTEGER NOT NULL CHECK (recipient_count BETWEEN 0 AND 4096),"
    "  created_db_ms INTEGER NOT NULL, expires_db_ms INTEGER NOT NULL, dedup_until_db_ms INTEGER NOT NULL,"
    "  UNIQUE (world_id, sender_id, client_hi, client_lo)"
    ");"
    "CREATE TABLE social_mailboxes ("
    "  world_id INTEGER NOT NULL, recipient_id INTEGER NOT NULL,"
    "  last_seq INTEGER NOT NULL DEFAULT 0 CHECK (last_seq >= 0),"
    "  pending_count INTEGER NOT NULL DEFAULT 0 CHECK (pending_count >= 0),"
    "  pending_bytes INTEGER NOT NULL DEFAULT 0 CHECK (pending_bytes >= 0),"
    "  reclaimed_count INTEGER NOT NULL DEFAULT 0 CHECK (reclaimed_count >= 0),"
    "  PRIMARY KEY (world_id, recipient_id)"
    ");"
    "CREATE TABLE social_outbox ("
    "  world_id INTEGER NOT NULL, recipient_id INTEGER NOT NULL,"
    "  message_id INTEGER NOT NULL REFERENCES social_messages(id),"
    "  seq INTEGER NOT NULL CHECK (seq > 0), state INTEGER NOT NULL CHECK (state IN (0, 1, 2)),"
    "  guild_id INTEGER NOT NULL DEFAULT 0, member_generation INTEGER NOT NULL DEFAULT 0,"
    "  bytes INTEGER NOT NULL CHECK (bytes BETWEEN 1 AND 512), expires_db_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (world_id, recipient_id, message_id), UNIQUE (world_id, recipient_id, seq)"
    ");"
    "CREATE INDEX idx_social_outbox_pending ON social_outbox(world_id, recipient_id, state, seq);"
    "CREATE INDEX idx_social_outbox_expiry ON social_outbox(state, expires_db_ms);"
    // Tombstone purge (CancelExpired): oldest horizons first, pending-entry check per message.
    "CREATE INDEX idx_social_messages_dedup ON social_messages(dedup_until_db_ms, id);"
    "CREATE INDEX idx_social_outbox_message ON social_outbox(message_id, state);"
    "CREATE TABLE social_inbox ("
    "  world_id INTEGER NOT NULL, recipient_id INTEGER NOT NULL, server_hi INTEGER NOT NULL, server_lo INTEGER NOT NULL,"
    "  seq INTEGER NOT NULL CHECK (seq > 0), fingerprint BLOB NOT NULL CHECK (length(fingerprint) <= 1024),"
    "  accepted_db_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (world_id, recipient_id, server_hi, server_lo)"
    ");"
    "CREATE TABLE social_sender_limits ("
    "  world_id INTEGER NOT NULL, sender_id INTEGER NOT NULL, window_start_ms INTEGER NOT NULL,"
    "  publishes INTEGER NOT NULL DEFAULT 0 CHECK (publishes >= 0), bytes INTEGER NOT NULL DEFAULT 0 CHECK (bytes >= 0),"
    "  PRIMARY KEY (world_id, sender_id, window_start_ms)"
    ");",
    // v8: durable monster HP (WorldStore::CheckpointMonsterHp). hp is valid only while hp_generation equals the
    // entity's generation (a respawn = generation + 1 makes an older checkpoint void). Same meaning as PG v8.
    "ALTER TABLE world_entities ADD COLUMN hp INTEGER NOT NULL DEFAULT 0 CHECK (hp >= 0);"
    "ALTER TABLE world_entities ADD COLUMN hp_generation INTEGER NOT NULL DEFAULT 0;",
    // v9: durable operation ids of fenced character writes (GameStore.h CharacterOp). One row per applied op;
    // applied_seq orders the rows of one character, only the newest kAppliedOpsPerCharacter are kept. Same as PG v9.
    "CREATE TABLE character_applied_ops ("
    "  character_id INTEGER NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  op_id INTEGER NOT NULL, fingerprint INTEGER NOT NULL,"
    "  result_data_version INTEGER NOT NULL, result_value INTEGER NOT NULL DEFAULT 0,"
    "  applied_seq INTEGER NOT NULL CHECK (applied_seq > 0), applied_at_ms INTEGER NOT NULL,"
    "  PRIMARY KEY (character_id, op_id)"
    ");"
    "CREATE UNIQUE INDEX ux_character_applied_ops_seq ON character_applied_ops(character_id, applied_seq);",
    // v10: per-sender social dedup floor (SocialStore.h): lexicographic max (hi, lo) client ID ever purged by
    // CancelExpired; an unseen client ID at or below it is ResyncRequired, never a new message. {0, 0} = none.
    // Rows created on demand (no backfill: IDs purged before v10 are not covered). Same meaning as PG v10.
    "CREATE TABLE social_sender_dedup_floor ("
    "  world_id INTEGER NOT NULL, sender_id INTEGER NOT NULL,"
    "  floor_hi INTEGER NOT NULL DEFAULT 0, floor_lo INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (world_id, sender_id)"
    ");",
    // v11: monster position checkpoint (WorldStore::CheckpointMonsterHp writes hp + cx/cy together). cx/cy are
    // valid only together with a valid hp checkpoint (hp_generation = generation); NULL = none (v10 rows). Same as PG v11.
    "ALTER TABLE world_entities ADD COLUMN cx REAL;"
    "ALTER TABLE world_entities ADD COLUMN cy REAL;",
    // v12: map-transfer handoff tickets (GameStore.h IssueTransferTicket / ClaimTransferTicket). Hash-only: the
    // 32-byte ticket secret is never stored, only its SHA-256. state 0 issued, 1 claimed, 2 finalized,
    // 3 invalidated (expiry is derived from expires_db_ms). Rows stay as receipts/tombstones until the purge
    // horizon (expires_db_ms + kTransferTicketRetentionMs). Same as PG v12.
    "CREATE TABLE transfer_tickets ("
    "  transfer_id BLOB PRIMARY KEY CHECK (length(transfer_id) = 16),"
    "  character_id INTEGER NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  account_id INTEGER NOT NULL, op_id INTEGER NOT NULL, fingerprint INTEGER NOT NULL,"
    "  source_node INTEGER NOT NULL, source_boot INTEGER NOT NULL, source_epoch INTEGER NOT NULL,"
    "  dest_world INTEGER NOT NULL, dest_map INTEGER NOT NULL, dest_region INTEGER NOT NULL,"
    "  result_data_version INTEGER NOT NULL,"
    "  ticket_hash BLOB NOT NULL UNIQUE CHECK (length(ticket_hash) = 32),"
    "  issued_db_ms INTEGER NOT NULL, expires_db_ms INTEGER NOT NULL,"
    "  state INTEGER NOT NULL DEFAULT 0 CHECK (state BETWEEN 0 AND 3),"
    "  claim_attempt BLOB CHECK (claim_attempt IS NULL OR length(claim_attempt) = 16),"
    "  claim_node INTEGER NOT NULL DEFAULT 0, claim_boot INTEGER NOT NULL DEFAULT 0,"
    "  claim_epoch INTEGER NOT NULL DEFAULT 0, claimed_db_ms INTEGER NOT NULL DEFAULT 0,"
    "  ended_db_ms INTEGER NOT NULL DEFAULT 0"
    ");"
    "CREATE INDEX ix_transfer_tickets_expires ON transfer_tickets(expires_db_ms);"
    "CREATE INDEX ix_transfer_tickets_character ON transfer_tickets(character_id, state);",
    // v13: loot windows of ground items (WorldStore CommitKill/CommitPickup; IWorldStore.h KillRequest::lootEligible).
    // loot_owner = killer's characters.id, 0 = public (every pre-v13 row: forward compatible). The deadlines are
    // ABSOLUTE DB-clock milliseconds (the same clock as lease_expires_ms) stamped once by the kill transaction, so a
    // restart or region takeover never resets them. world_ground_item_loot = the eligible set captured at kill time
    // (killer's party members, killer included), immutable after the kill. Same meaning as PG v13.
    "ALTER TABLE world_ground_items ADD COLUMN loot_owner INTEGER NOT NULL DEFAULT 0 CHECK (loot_owner >= 0);"
    "ALTER TABLE world_ground_items ADD COLUMN loot_created_db_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE world_ground_items ADD COLUMN loot_owner_until_db_ms INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE world_ground_items ADD COLUMN loot_public_at_db_ms INTEGER NOT NULL DEFAULT 0;"
    "CREATE TABLE world_ground_item_loot ("
    "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL, generation INTEGER NOT NULL,"
    "  character_id INTEGER NOT NULL CHECK (character_id > 0),"
    "  PRIMARY KEY (world_id, entity_id, generation, character_id)"
    ");",
    // v14: cross-map party authority (IPartyAuthorityStore.h, PartyAuthorityCore rules). u64 values (generation,
    // epoch, invite ids, session generations, request ids, boot) are stored bit-cast in INTEGER, so only <> 0 is
    // checked here. party_auth_counters: the single id-counter row (0 = exhausted) and the authority writer lock row.
    // Members: one row per character (PRIMARY KEY = UNIQUE(char)), pos 0 = leader, epochs globally unique.
    // Invites: one per target; the party reference is checked at COMMIT (a leaving last member deletes the party
    // before the same transaction drops its invites). Dedupe: party_auth_sessions = (actor, session) table with its
    // high-water; party_auth_requests = canonical body + stored Outcome. Same meaning as PG v14.
    "CREATE TABLE party_auth_counters ("
    "  id INTEGER PRIMARY KEY CHECK (id = 1),"
    "  next_party_id INTEGER NOT NULL CHECK (next_party_id >= 0),"
    "  next_invite_id INTEGER NOT NULL, next_epoch INTEGER NOT NULL"
    ");"
    "INSERT INTO party_auth_counters(id, next_party_id, next_invite_id, next_epoch) VALUES (1, 1, 1, 1);"
    "CREATE TABLE party_auth_parties ("
    "  party_id INTEGER PRIMARY KEY CHECK (party_id > 0),"
    "  generation INTEGER NOT NULL CHECK (generation <> 0)"
    ");"
    "CREATE TABLE party_auth_members ("
    "  character_id INTEGER PRIMARY KEY CHECK (character_id > 0),"
    "  party_id INTEGER NOT NULL REFERENCES party_auth_parties(party_id),"
    "  pos INTEGER NOT NULL CHECK (pos BETWEEN 0 AND 6),"
    "  epoch INTEGER NOT NULL UNIQUE CHECK (epoch <> 0),"
    "  UNIQUE (party_id, pos)"
    ");"
    "CREATE TABLE party_auth_invites ("
    "  target_id INTEGER PRIMARY KEY CHECK (target_id > 0),"
    "  invite_id INTEGER NOT NULL UNIQUE CHECK (invite_id <> 0),"
    "  inviter_id INTEGER NOT NULL CHECK (inviter_id > 0),"
    "  party_id INTEGER NOT NULL REFERENCES party_auth_parties(party_id) DEFERRABLE INITIALLY DEFERRED,"
    "  expires_ms INTEGER NOT NULL"
    ");"
    "CREATE INDEX ix_party_auth_invites_party ON party_auth_invites(party_id);"
    "CREATE INDEX ix_party_auth_invites_expires ON party_auth_invites(expires_ms);"
    "CREATE TABLE party_auth_presence ("
    "  character_id INTEGER PRIMARY KEY CHECK (character_id > 0),"
    "  node INTEGER NOT NULL CHECK (node BETWEEN 0 AND 4294967295),"
    "  boot INTEGER NOT NULL, session_gen INTEGER NOT NULL CHECK (session_gen <> 0)"
    ");"
    "CREATE TABLE party_auth_sessions ("
    "  actor_id INTEGER NOT NULL CHECK (actor_id > 0), session_gen INTEGER NOT NULL CHECK (session_gen <> 0),"
    "  high_water INTEGER NOT NULL CHECK (high_water <> 0),"
    "  PRIMARY KEY (actor_id, session_gen)"
    ");"
    "CREATE TABLE party_auth_requests ("
    "  actor_id INTEGER NOT NULL, session_gen INTEGER NOT NULL, request_id INTEGER NOT NULL CHECK (request_id <> 0),"
    "  op INTEGER NOT NULL CHECK (op BETWEEN 0 AND 6), target INTEGER NOT NULL, invite_id INTEGER NOT NULL,"
    "  expected_gen INTEGER NOT NULL, result INTEGER NOT NULL CHECK (result BETWEEN 0 AND 26),"
    "  party_id INTEGER NOT NULL, generation INTEGER NOT NULL, out_invite_id INTEGER NOT NULL, epoch INTEGER NOT NULL,"
    "  dropped TEXT NOT NULL,"
    "  PRIMARY KEY (actor_id, session_gen, request_id),"
    "  FOREIGN KEY (actor_id, session_gen) REFERENCES party_auth_sessions(actor_id, session_gen)"
    ");",
    // v15: peer-authorized party authority (.claude/proposals/peer-auth-dal-v15-R5.1.md s7). Forward only, one
    // transaction. M = one DB clock read. Presence rebuilt (u64 node, state 0..3 with per-state CHECK, lease_epoch,
    // presence_seq := session_gen bit for bit, offline_since, logout_intent); party members become unbound (state 3,
    // offline_since = M), others tombstones; every party pending_election = 1; dedupe dropped and re-keyed by
    // presence_seq; lease party marker (party_epoch / party_end_db_ms = 0); tickets rebuilt with finalize_by_db_ms
    // (claimed_db_ms + kTransferFinalizeWindowMs for claimed rows). Same meaning as PG v15.
    "CREATE TEMP TABLE pa_v15_m AS SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER) AS m;"
    "CREATE TABLE party_auth_presence_v15 ("
    "  character_id INTEGER PRIMARY KEY CHECK (character_id > 0),"
    "  state INTEGER NOT NULL CHECK (state IN (0, 1, 2, 3)),"
    "  node INTEGER NOT NULL, boot INTEGER NOT NULL, lease_epoch INTEGER NOT NULL DEFAULT 0,"
    "  session_gen INTEGER NOT NULL CHECK (session_gen <> 0),"
    "  presence_seq INTEGER NOT NULL CHECK (presence_seq <> 0),"
    "  offline_since_db_ms INTEGER NOT NULL DEFAULT 0,"
    "  logout_intent INTEGER NOT NULL DEFAULT 0 CHECK (logout_intent IN (0, 1)),"
    "  CHECK (CASE state WHEN 0 THEN node = 0 AND boot = 0 AND lease_epoch = 0 AND offline_since_db_ms = 0 AND logout_intent = 0 WHEN 1 THEN node <> 0 AND boot <> 0 AND lease_epoch <> 0 AND offline_since_db_ms = 0 WHEN 2 THEN node <> 0 AND boot <> 0 AND lease_epoch <> 0 AND offline_since_db_ms > 0 AND logout_intent = 0 WHEN 3 THEN node = 0 AND boot = 0 AND lease_epoch = 0 AND offline_since_db_ms > 0 AND logout_intent = 0 ELSE 0 END)"
    ");"
    "INSERT INTO party_auth_presence_v15(character_id, state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent) SELECT p.character_id, CASE WHEN m.character_id IS NULL THEN 0 ELSE 3 END, 0, 0, 0, p.session_gen, p.session_gen, CASE WHEN m.character_id IS NULL THEN 0 ELSE (SELECT m FROM pa_v15_m) END, 0 FROM party_auth_presence p LEFT JOIN party_auth_members m ON m.character_id = p.character_id;"
    "INSERT INTO party_auth_presence_v15(character_id, state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent) SELECT m.character_id, 3, 0, 0, 0, 1, 1, (SELECT m FROM pa_v15_m), 0 FROM party_auth_members m WHERE NOT EXISTS (SELECT 1 FROM party_auth_presence p WHERE p.character_id = m.character_id);"
    "DROP TABLE party_auth_presence;"
    "ALTER TABLE party_auth_presence_v15 RENAME TO party_auth_presence;"
    "ALTER TABLE party_auth_parties ADD COLUMN pending_election INTEGER NOT NULL DEFAULT 0 CHECK (pending_election IN (0, 1));"
    "UPDATE party_auth_parties SET pending_election = 1;"
    "DROP TABLE party_auth_requests;"
    "DROP TABLE party_auth_sessions;"
    "CREATE TABLE party_auth_sessions ("
    "  actor_id INTEGER NOT NULL CHECK (actor_id > 0), presence_seq INTEGER NOT NULL CHECK (presence_seq <> 0),"
    "  high_water INTEGER NOT NULL CHECK (high_water <> 0),"
    "  PRIMARY KEY (actor_id, presence_seq)"
    ");"
    "CREATE TABLE party_auth_requests ("
    "  actor_id INTEGER NOT NULL, presence_seq INTEGER NOT NULL, request_id INTEGER NOT NULL CHECK (request_id <> 0),"
    "  op INTEGER NOT NULL CHECK (op BETWEEN 0 AND 6), target INTEGER NOT NULL, invite_id INTEGER NOT NULL,"
    "  expected_gen INTEGER NOT NULL, result INTEGER NOT NULL CHECK (result BETWEEN 0 AND 26 OR result IN (34, 35)),"
    "  party_id INTEGER NOT NULL, generation INTEGER NOT NULL, out_invite_id INTEGER NOT NULL, epoch INTEGER NOT NULL,"
    "  dropped TEXT NOT NULL,"
    "  PRIMARY KEY (actor_id, presence_seq, request_id),"
    "  FOREIGN KEY (actor_id, presence_seq) REFERENCES party_auth_sessions(actor_id, presence_seq)"
    ");"
    "ALTER TABLE character_leases ADD COLUMN party_epoch INTEGER NOT NULL DEFAULT 0;"
    "ALTER TABLE character_leases ADD COLUMN party_end_db_ms INTEGER NOT NULL DEFAULT 0 CHECK (party_end_db_ms >= 0 AND (party_end_db_ms = 0 OR party_epoch <> 0));"
    "CREATE TABLE transfer_tickets_v15 ("
    "  transfer_id BLOB PRIMARY KEY CHECK (length(transfer_id) = 16),"
    "  character_id INTEGER NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  account_id INTEGER NOT NULL, op_id INTEGER NOT NULL, fingerprint INTEGER NOT NULL,"
    "  source_node INTEGER NOT NULL, source_boot INTEGER NOT NULL, source_epoch INTEGER NOT NULL,"
    "  dest_world INTEGER NOT NULL, dest_map INTEGER NOT NULL, dest_region INTEGER NOT NULL,"
    "  result_data_version INTEGER NOT NULL,"
    "  ticket_hash BLOB NOT NULL UNIQUE CHECK (length(ticket_hash) = 32),"
    "  issued_db_ms INTEGER NOT NULL, expires_db_ms INTEGER NOT NULL,"
    "  state INTEGER NOT NULL DEFAULT 0 CHECK (state BETWEEN 0 AND 3),"
    "  claim_attempt BLOB CHECK (claim_attempt IS NULL OR length(claim_attempt) = 16),"
    "  claim_node INTEGER NOT NULL DEFAULT 0, claim_boot INTEGER NOT NULL DEFAULT 0,"
    "  claim_epoch INTEGER NOT NULL DEFAULT 0, claimed_db_ms INTEGER NOT NULL DEFAULT 0,"
    "  ended_db_ms INTEGER NOT NULL DEFAULT 0,"
    "  finalize_by_db_ms INTEGER NOT NULL DEFAULT 0,"
    "  CHECK (state <> 1 OR finalize_by_db_ms <> 0)"
    ");"
    "INSERT INTO transfer_tickets_v15 SELECT transfer_id, character_id, account_id, op_id, fingerprint, source_node, source_boot, source_epoch, dest_world, dest_map, dest_region, result_data_version, ticket_hash, issued_db_ms, expires_db_ms, state, claim_attempt, claim_node, claim_boot, claim_epoch, claimed_db_ms, ended_db_ms, CASE WHEN state = 1 OR claimed_db_ms <> 0 THEN CASE WHEN claimed_db_ms > 9223372036854775807 - 30000 THEN 9223372036854775807 ELSE claimed_db_ms + 30000 END ELSE 0 END FROM transfer_tickets;"
    "DROP TABLE transfer_tickets;"
    "ALTER TABLE transfer_tickets_v15 RENAME TO transfer_tickets;"
    "CREATE INDEX ix_transfer_tickets_expires ON transfer_tickets(expires_db_ms);"
    "CREATE INDEX ix_transfer_tickets_character ON transfer_tickets(character_id, state);"
    "DROP TABLE pa_v15_m;"
    // v15 phase 3 C1 (plan R2 §5): the database identity table, created EMPTY. Only the offline migrator / local
    // init (CappedOpen.h, under the EXCLUSIVE deployment lock) inserts its single row.
    MMO_DB_IDENTITY_DDL,
    // v16 (schema16 step B, plan build-reports/schema16-plan/plan.md + Revision 1): the EXP64 profile. NEVER applied by
    // Database::Migrate (see kExp64SchemaVersion); only by the offline seam, which runs it with foreign_keys OFF
    // (set outside the transaction: the characters rebuild must not cascade) and checks foreign_key_check before
    // COMMIT. Same transaction as the row migration, the audit rows, the profile row and user_version = 16.
    //  - mmo_exp_profile: singleton (k = 1), every value pinned by CHECK to the approved profile (cubic 10*L^3,
    //    max level 1000, cap INT64_MAX; legacy capped reference curve, max level 100; SHA-256 of the big-endian u64
    //    thresholds). Immutable like mmo_db_identity (insert-once / no update / no delete triggers).
    //  - mmo_exp16_migration: one immutable audit row per character planned by Exp16Migration (KeepLevelProgressRatio).
    //  - characters rebuilt (v15 pattern): level 1..1000, exp_curve_version = 16. The AUTOINCREMENT high-water is
    //    carried over (a dropped table loses its sqlite_sequence row), the index and the guild trigger are recreated.
    //  - world_kills rebuilt: after-values level_after / exp_after / exp_applied / exp_capped / gold_after (0..UINT32_MAX) /
    //    data_version_after (>= 0) (same contract as PG step C). legacy_v15 = 1 marks a
    //    receipt written by v15 (after-values NULL, never fabricated, never read as 0); legacy_v15 = 0 requires all
    //    four. No DEFAULT: a writer must state which kind it writes.
    "CREATE TABLE mmo_exp_profile ("
    "  k INTEGER PRIMARY KEY CHECK (k = 1),"
    "  exp_curve_version INTEGER NOT NULL CHECK (exp_curve_version = 16),"
    "  max_level INTEGER NOT NULL CHECK (max_level = 1000),"
    "  exp_cap INTEGER NOT NULL CHECK (exp_cap = 9223372036854775807),"
    "  curve_sha256 TEXT NOT NULL CHECK (curve_sha256 = '" MMO_EXP16_CURVE_SHA256 "'),"
    "  legacy_max_level INTEGER NOT NULL CHECK (legacy_max_level = 100),"
    "  legacy_curve_sha256 TEXT NOT NULL CHECK (legacy_curve_sha256 = '" MMO_EXP16_LEGACY_CURVE_SHA256 "'),"
    "  backup_sha256 TEXT CHECK (backup_sha256 IS NULL OR (length(backup_sha256) = 64 AND backup_sha256 NOT GLOB '*[^0-9a-f]*')),"
    "  migrated_by TEXT NOT NULL CHECK (length(migrated_by) BETWEEN 1 AND 200),"
    "  migrated_db_ms INTEGER NOT NULL CHECK (migrated_db_ms > 0)) STRICT;"
    "CREATE TRIGGER mmo_exp_profile_no_insert BEFORE INSERT ON mmo_exp_profile"
    "  WHEN (SELECT count(*) FROM mmo_exp_profile) > 0 BEGIN SELECT RAISE(ABORT, 'exp profile immutable'); END;"
    "CREATE TRIGGER mmo_exp_profile_no_update BEFORE UPDATE ON mmo_exp_profile"
    "  BEGIN SELECT RAISE(ABORT, 'exp profile immutable'); END;"
    "CREATE TRIGGER mmo_exp_profile_no_delete BEFORE DELETE ON mmo_exp_profile"
    "  BEGIN SELECT RAISE(ABORT, 'exp profile immutable'); END;"
    "CREATE TABLE mmo_exp16_migration ("
    "  character_id INTEGER PRIMARY KEY CHECK (character_id > 0),"
    "  level INTEGER NOT NULL CHECK (level BETWEEN 1 AND 100),"
    "  old_exp INTEGER NOT NULL CHECK (old_exp >= 0),"
    "  new_exp INTEGER NOT NULL CHECK (new_exp >= 0),"
    "  old_threshold INTEGER NOT NULL CHECK (old_threshold > 0 AND old_exp <= old_threshold),"
    "  new_threshold INTEGER NOT NULL CHECK (new_threshold > 0 AND new_exp <= new_threshold),"
    "  remainder INTEGER NOT NULL CHECK (remainder >= 0 AND remainder < old_threshold),"
    "  at_full INTEGER NOT NULL CHECK (at_full IN (0, 1) AND (at_full = 1) = (new_exp = new_threshold)),"
    "  old_data_version INTEGER NOT NULL CHECK (old_data_version >= 0 AND old_data_version < 9223372036854775807),"
    "  new_data_version INTEGER NOT NULL CHECK (new_data_version = old_data_version + 1)) STRICT;"
    "CREATE TRIGGER mmo_exp16_migration_no_update BEFORE UPDATE ON mmo_exp16_migration"
    "  BEGIN SELECT RAISE(ABORT, 'exp16 audit immutable'); END;"
    "CREATE TRIGGER mmo_exp16_migration_no_delete BEFORE DELETE ON mmo_exp16_migration"
    "  BEGIN SELECT RAISE(ABORT, 'exp16 audit immutable'); END;"
    "CREATE TEMP TABLE exp16_char_seq AS SELECT seq FROM sqlite_sequence WHERE name = 'characters';"
    "CREATE TABLE characters_v16 ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  account_id INTEGER NOT NULL REFERENCES accounts(id) ON DELETE CASCADE,"
    "  name TEXT NOT NULL UNIQUE COLLATE NOCASE,"
    "  class_id INTEGER NOT NULL CHECK (class_id BETWEEN 0 AND 15),"
    "  level INTEGER NOT NULL DEFAULT 1 CHECK (level BETWEEN 1 AND 1000),"
    "  exp INTEGER NOT NULL DEFAULT 0 CHECK (exp >= 0),"
    "  hp INTEGER NOT NULL DEFAULT 0, mp INTEGER NOT NULL DEFAULT 0,"
    "  gold INTEGER NOT NULL DEFAULT 0 CHECK (gold >= 0),"
    "  map_id INTEGER NOT NULL DEFAULT 0, x REAL NOT NULL DEFAULT 0, y REAL NOT NULL DEFAULT 0,"
    "  str INTEGER NOT NULL DEFAULT 0, dex INTEGER NOT NULL DEFAULT 0,"
    "  intel INTEGER NOT NULL DEFAULT 0, vit INTEGER NOT NULL DEFAULT 0,"
    "  data_version INTEGER NOT NULL DEFAULT 0,"
    "  exp_curve_version INTEGER NOT NULL DEFAULT 16 CHECK (exp_curve_version = 16)"
    ");"
    "INSERT INTO characters_v16(id, account_id, name, class_id, level, exp, hp, mp, gold, map_id, x, y, str, dex, intel, vit, data_version, exp_curve_version)"
    "  SELECT id, account_id, name, class_id, level, exp, hp, mp, gold, map_id, x, y, str, dex, intel, vit, data_version, 16 FROM characters;"
    "DROP TABLE characters;"
    "ALTER TABLE characters_v16 RENAME TO characters;"
    "CREATE INDEX idx_characters_account ON characters(account_id);"
    "CREATE TRIGGER trg_guild_leader_deleted BEFORE DELETE ON characters "
    "BEGIN DELETE FROM guilds WHERE leader_id = OLD.id; END;"
    "INSERT INTO sqlite_sequence(name, seq) SELECT 'characters', seq FROM temp.exp16_char_seq"
    "  WHERE NOT EXISTS (SELECT 1 FROM sqlite_sequence WHERE name = 'characters');"
    "UPDATE sqlite_sequence SET seq = (SELECT seq FROM temp.exp16_char_seq)"
    "  WHERE name = 'characters' AND seq < (SELECT seq FROM temp.exp16_char_seq);"
    "DROP TABLE temp.exp16_char_seq;"
    "CREATE TABLE world_kills_v16 ("
    "  world_id INTEGER NOT NULL, entity_id INTEGER NOT NULL, generation INTEGER NOT NULL,"
    "  killer_character_id INTEGER NOT NULL, request_hi INTEGER NOT NULL, request_lo INTEGER NOT NULL,"
    "  seq INTEGER NOT NULL,"
    "  legacy_v15 INTEGER NOT NULL CHECK (legacy_v15 IN (0, 1)),"
    "  level_after INTEGER CHECK (level_after BETWEEN 1 AND 1000),"
    "  exp_after INTEGER CHECK (exp_after >= 0),"
    "  exp_applied INTEGER CHECK (exp_applied >= 0),"
    "  exp_capped INTEGER CHECK (exp_capped IN (0, 1)),"
    "  gold_after INTEGER CHECK (gold_after BETWEEN 0 AND 4294967295),"
    "  data_version_after INTEGER CHECK (data_version_after >= 0),"
    "  CHECK (CASE legacy_v15"
    "    WHEN 1 THEN level_after IS NULL AND exp_after IS NULL AND exp_applied IS NULL AND exp_capped IS NULL"
    "      AND gold_after IS NULL AND data_version_after IS NULL"
    "    ELSE level_after IS NOT NULL AND exp_after IS NOT NULL AND exp_applied IS NOT NULL AND exp_capped IS NOT NULL"
    "      AND gold_after IS NOT NULL AND data_version_after IS NOT NULL END),"
    "  PRIMARY KEY (world_id, entity_id, generation)"
    ");"
    "INSERT INTO world_kills_v16(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq, legacy_v15)"
    "  SELECT world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq, 1 FROM world_kills;"
    "DROP TABLE world_kills;"
    "ALTER TABLE world_kills_v16 RENAME TO world_kills;",
};
constexpr int kLatestVersion = int(sizeof(kMigrations) / sizeof(kMigrations[0]));
static_assert(kProductionSchemaVersion >= 0 && kProductionSchemaVersion <= kLatestVersion, "production pin out of range");
static_assert(kLatestVersion == kExp64SchemaVersion, "the v16 step is the last migration this build knows");

// C3f (R-09): pure-file probe of the EFFECTIVE schema version, with NO write of any kind: no sqlite3_open (not even
// read-only: a read-only connection may still rebuild / rewrite the -shm wal-index), no journal, no -shm touch.
// The main file and the -wal are read with plain std::ifstream. The -wal is parsed exactly the way SQLite's WAL
// recovery does (walIndexRecover): 32-byte header (magic 0x377f0682/3, version 3007000, power-of-two page size,
// header checksum), then frames of 24-byte header + page; a frame is valid while its salts equal the header salts and
// its cumulative checksum (seeded from the header checksum) matches; the WAL content is the prefix ending at the LAST
// valid COMMIT frame. The effective user_version is offset 60 of the latest committed page-1 frame, else of the main
// header. A -wal whose header is invalid is ignored, as SQLite ignores it.
struct Probe {
    enum Kind { Fresh, Version, Corrupt } kind = Fresh;
    int version = 0;
    const char* why = "";
};

uint32_t Be32(const unsigned char* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]); }

// Reads at most `limit` bytes of `path`; `size` = full file size (0 when absent).
bool ReadPrefix(const std::string& path, size_t limit, std::string& out, uintmax_t& size)
{
    out.clear();
    size = 0;
    std::error_code ec;
    const auto p = std::filesystem::u8path(path);  // sqlite paths are UTF-8
    const bool exists = std::filesystem::exists(p, ec);
    if (ec) return false;
    if (!exists) return true;
    size = std::filesystem::file_size(p, ec);
    if (ec) return false;
    if (size == 0 || limit == 0) return true;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    const size_t n = size_t(std::min<uintmax_t>(size, limit));
    out.resize(n);
    f.read(&out[0], std::streamsize(n));
    out.resize(size_t(f.gcount()));
    return !f.bad();
}

// SQLite WAL checksum (walChecksumBytes): pairs of 32-bit words, native = big-endian when magic & 1.
void WalChecksum(bool bigEndian, const unsigned char* d, size_t n, uint32_t& s0, uint32_t& s1)
{
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint32_t a, b;
        if (bigEndian) { a = Be32(d + i); b = Be32(d + i + 4); }
        else {
            a = uint32_t(d[i]) | (uint32_t(d[i + 1]) << 8) | (uint32_t(d[i + 2]) << 16) | (uint32_t(d[i + 3]) << 24);
            b = uint32_t(d[i + 4]) | (uint32_t(d[i + 5]) << 8) | (uint32_t(d[i + 6]) << 16) | (uint32_t(d[i + 7]) << 24);
        }
        s0 += a + s1;
        s1 += b + s0;
    }
}

// Streams `walPath` frame by frame (one page-sized buffer; never the whole file). Returns false on a read error.
// `found` = the WAL holds a committed page-1 frame, then `version` is its user_version. A missing, short or invalid
// -wal (bad magic / version / page size / header checksum) is IGNORED exactly as SQLite's recovery ignores it: the
// main file header is then authoritative. Frames are accepted while salts and the cumulative checksum match; the
// scan stops at the first bad frame (a torn tail or the zero-filled hole of a sparse file is never read past).
bool WalCommittedUserVersion(const std::string& walPath, bool& found, int& version)
{
    found = false;
    std::error_code ec;
    const auto p = std::filesystem::u8path(walPath);
    if (!std::filesystem::exists(p, ec)) return !ec;
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    unsigned char d[32];
    f.read(reinterpret_cast<char*>(d), 32);
    if (f.gcount() != 32) return !f.bad();
    const uint32_t magic = Be32(d);
    if ((magic & 0xFFFFFFFEu) != 0x377f0682u) return true;
    const bool be = (magic & 1) != 0;
    const uint32_t pageSize = Be32(d + 8);
    if (Be32(d + 4) != 3007000u || pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)) != 0) return true;
    uint32_t s0 = 0, s1 = 0;
    WalChecksum(be, d, 24, s0, s1);
    if (s0 != Be32(d + 24) || s1 != Be32(d + 28)) return true;
    const uint32_t salt1 = Be32(d + 16), salt2 = Be32(d + 20);
    std::vector<unsigned char> fr(24 + size_t(pageSize));
    int pending = 0;
    bool pendingSet = false;
    for (;;) {
        f.read(reinterpret_cast<char*>(fr.data()), std::streamsize(fr.size()));
        if (size_t(f.gcount()) != fr.size()) return !f.bad();
        const unsigned char* fh = fr.data();
        const uint32_t pgno = Be32(fh);
        if (pgno == 0 || Be32(fh + 8) != salt1 || Be32(fh + 12) != salt2) return true;
        uint32_t c0 = s0, c1 = s1;
        WalChecksum(be, fh, 8, c0, c1);
        WalChecksum(be, fh + 24, pageSize, c0, c1);
        if (c0 != Be32(fh + 16) || c1 != Be32(fh + 20)) return true;
        s0 = c0;
        s1 = c1;
        if (pgno == 1) { pending = int(Be32(fh + 24 + 60)); pendingSet = true; }
        if (Be32(fh + 4) != 0 && pendingSet) { version = pending; found = true; }  // commit frame
    }
}

// The MAIN file is read through SQLite's own VFS (xOpen READONLY, no create, no lock taken), never with a plain
// descriptor: POSIX fcntl locks belong to the process, so closing ANY other descriptor of the database file would
// silently drop the locks this process's live SQLite connections hold on it. The unix VFS shares one inode record
// per file and defers the close while locks are held, exactly for this. (The -wal carries no fcntl lock and is read
// with a plain stream; the -journal is only stat'ed.)
bool ReadMainHeaderViaVfs(const std::string& path, std::string& out, uintmax_t& size)
{
    out.clear();
    size = 0;
    std::error_code ec;
    const bool exists = std::filesystem::exists(std::filesystem::u8path(path), ec);
    if (ec) return false;
    if (!exists) return true;
    sqlite3_vfs* vfs = sqlite3_vfs_find(nullptr);
    if (!vfs) return false;
    std::vector<char> mem(size_t(vfs->szOsFile));
    auto* f = reinterpret_cast<sqlite3_file*>(mem.data());
    std::vector<char> name(path.begin(), path.end());
    name.insert(name.end(), 4, '\0');  // xOpen names are double-NUL terminated (URI parameter list)
    int outFlags = 0;
    if (vfs->xOpen(vfs, name.data(), f, SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_READONLY, &outFlags) != SQLITE_OK) {
        if (f->pMethods) f->pMethods->xClose(f);
        return false;
    }
    sqlite3_int64 sz = 0;
    bool ok = f->pMethods->xFileSize(f, &sz) == SQLITE_OK && sz >= 0;
    if (ok) {
        size = uintmax_t(sz);
        const int n = int(std::min<sqlite3_int64>(sz, 100));
        out.resize(size_t(n));
        if (n > 0) ok = f->pMethods->xRead(f, &out[0], n, 0) == SQLITE_OK;
    }
    f->pMethods->xClose(f);
    return ok;
}

Probe ProbeSchemaNoWrite(const std::string& path)
{
    Probe r;
    if (path.empty() || path == ":memory:") return r;  // private temporary / in-memory database: always fresh
    std::string main, journal;
    uintmax_t mainSize = 0, jSize = 0;
    int walVersion = 0;
    bool walHasPage1 = false;
    if (!ReadMainHeaderViaVfs(path, main, mainSize) || !ReadPrefix(path + "-journal", 0, journal, jSize)) {
        r.kind = Probe::Corrupt; r.why = "cannot read the database file or a sidecar"; return r;
    }
    // The committed WAL is ALWAYS scanned (streaming, bounded memory), even when the main header is at production:
    // a committed page-1 frame can carry a newer user_version, and that must be refused before any RW open.
    const bool wok = WalCommittedUserVersion(path + "-wal", walHasPage1, walVersion);
    if (!wok) {
        r.kind = Probe::Corrupt; r.why = "cannot read the -wal"; return r;
    }
    // A hot rollback journal may roll the header back: never guess, refuse (our databases always run in WAL mode).
    if (jSize != 0) { r.kind = Probe::Corrupt; r.why = "a non-empty rollback journal is present"; return r; }
    if (mainSize == 0 && !walHasPage1) return r;  // FRESH: absent or 0 bytes (and no committed page 1 in a WAL)
    if (mainSize != 0) {
        if (main.size() < 100) { r.kind = Probe::Corrupt; r.why = "database file shorter than a SQLite header"; return r; }
        if (std::memcmp(main.data(), "SQLite format 3", 16) != 0) { r.kind = Probe::Corrupt; r.why = "not a SQLite header"; return r; }
    }
    r.kind = Probe::Version;
    r.version = walHasPage1 ? walVersion : int(Be32(reinterpret_cast<const unsigned char*>(main.data()) + 60));
    return r;
}

// Default-open gate on an effective version of a NON-fresh database. Version 0 on a non-fresh file (tables or a
// header exist but no schema version) is never treated as fresh.
Error ProductionGate(int v)
{
    if (v < 0 || v > kLatestVersion) return Error::Io;  // newer server build (historic contract: Io)
    if (v > kProductionSchemaVersion) return Error::SchemaTooNew;
    if (v == 0) return Error::Io;  // non-fresh but unversioned: refuse, never initialize over it
    if (v < kProductionSchemaVersion) return Error::SchemaUpgradeRequired;
    return Error::Ok;
}

} // namespace

namespace detail {
const char* MigrationSql(int fromVersion)
{
    return (fromVersion >= 0 && fromVersion < kLatestVersion) ? kMigrations[fromVersion] : nullptr;
}
int LatestSchemaVersion() { return kLatestVersion; }
// R-07 L2 (DbMode::Legacy15): the same no-write header/WAL probe as the default open, for OpenCapped(Legacy15).
// 0 = fresh (absent / 0 bytes, no committed page 1 in a WAL), 1 = version in `version`, -1 = corrupt / unreadable.
int ProductionProbeNoWrite(const std::string& path, int& version)
{
    const Probe pr = ProbeSchemaNoWrite(path);
    version = pr.version;
    return pr.kind == Probe::Corrupt ? -1 : pr.kind == Probe::Version ? 1 : 0;
}
const char* IdentityDdl() { return MMO_DB_IDENTITY_DDL; }
const char* Exp16CurveSha256() { return MMO_EXP16_CURVE_SHA256; }
const char* Exp16LegacyCurveSha256() { return MMO_EXP16_LEGACY_CURVE_SHA256; }
}  // namespace detail

// ---------------- Database ----------------

Result<std::unique_ptr<Database>> Database::Open(const std::string& path) { return OpenImpl(path, -1); }

Result<std::unique_ptr<Database>> Database::OpenAtVersionForTest(const std::string& path, int version)
{
    if (version < 0 || version > kProductionSchemaVersion) return Error::InvalidInput;  // never 16 (kExp64SchemaVersion)
    return OpenImpl(path, version);
}

Result<std::unique_ptr<Database>> Database::OpenImpl(const std::string& path, int target)
{
    // C3f (R-09) refusal point: a default (production) open of an existing database that is not at the production
    // schema is refused here, before sqlite3_open / PRAGMA journal_mode / any migration. Explicit targets skip this.
    if (target < 0) {
        const Probe pr = ProbeSchemaNoWrite(path);
        if (pr.kind == Probe::Corrupt) return Error::Io;
        if (pr.kind == Probe::Version) {
            const Error gate = ProductionGate(pr.version);
            if (gate != Error::Ok) return gate;
        }
    }
    sqlite3* raw = nullptr;
    int rc = sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    std::unique_ptr<Database> db(new Database(raw));
    if (rc != SQLITE_OK) return Error::Io;
    sqlite3_busy_timeout(raw, 5000);
    if (!Exec(raw, "PRAGMA foreign_keys = ON") || !Exec(raw, "PRAGMA synchronous = FULL")) return Error::Io;
    if (path != ":memory:") {
        Stmt wal(raw, "PRAGMA journal_mode = WAL");
        if (!wal.valid() || wal.Step() != SQLITE_ROW || wal.Text(0) != "wal") return Error::Io;
    }
    Error e = db->Migrate(target);
    if (e != Error::Ok) return e;
    return db;
}

Database::~Database() { sqlite3_close_v2(db_); }

std::string Database::LastErrorMessage() const { return db_ ? sqlite3_errmsg(db_) : "no database"; }

int Database::SchemaVersion() const
{
    Stmt s(db_, "PRAGMA user_version");
    if (!s.valid() || s.Step() != SQLITE_ROW) return -1;
    return int(s.Int(0));
}

Error Database::Migrate(int target)
{
    const bool pinned = target < 0;
    if (pinned) target = kProductionSchemaVersion;
    if (target > kProductionSchemaVersion) return Error::InvalidInput;  // schema16: Migrate never writes 16
    bool firstStep = true;  // the gate applies to the version found at open, not to the steps of a fresh creation
    for (;;) {
        Txn t(db_);
        if (!t.begun()) return t.failure();
        int v = SchemaVersion();
        if (v < 0) return Error::Io;
        if (v > kLatestVersion) return Error::Io;  // database from a newer server build: refuse
        if (v > kProductionSchemaVersion) return Error::SchemaTooNew;  // e.g. 16: explicit targets too, nothing written
        // Second line of defence (the header probe in OpenImpl runs first): nothing was written in this txn.
        if (pinned && firstStep && v != 0 && v != kProductionSchemaVersion) {
            const Error gate = ProductionGate(v);
            if (gate != Error::Ok) return gate;
        }
        firstStep = false;
        if (v >= target) return t.Commit() ? Error::Ok : Error::Io;
        if (!Exec(db_, kMigrations[v])) return Error::Io;
        std::string bump = "PRAGMA user_version = " + std::to_string(v + 1);
        if (!Exec(db_, bump.c_str())) return Error::Io;
        if (!t.Commit()) return Error::Io;
    }
}

// ---------------- AccountRepo ----------------

Result<AccountId> AccountRepo::Create(const std::string& username, const std::string& password)
{
    if (!ValidIdent(username, 3, 31) || password.size() < 6 || password.size() > 63) return Error::InvalidInput;
    std::string hash;
    try { hash = crypto::HashPassword(password, iterations_); } catch (const crypto::CryptoError&) { return Error::Io; }
    Txn t(db_.Handle());  // v15 phase 3 C3a (S1): top-level guarded scope, never a bare autocommit write
    if (!t.begun()) return t.failure();
    AccountId id = 0;
    {
        Stmt s(db_.Handle(), "INSERT INTO accounts(username, password_hash) VALUES(?1, ?2)");
        if (!s.valid()) return Error::Io;
        s.Bind(1, username);
        s.Bind(2, hash);
        if (s.Step() != SQLITE_DONE) return MapConstraint(db_.Handle(), Error::UsernameTaken);
        id = AccountId(sqlite3_last_insert_rowid(db_.Handle()));
    }
    if (!t.Commit()) return Error::Io;
    return id;
}

Result<AccountId> AccountRepo::VerifyLogin(const std::string& username, const std::string& password)
{
    try {
        // Dummy verify keeps timing similar for unknown users (no username enumeration by timing).
        // Built lazily and cached per repo instance' work factor; only used on the failure paths.
        auto dummy = [this]() -> const std::string& {
            if (dummyHash_.empty()) dummyHash_ = crypto::HashPassword("dummy-password-for-timing", iterations_);
            return dummyHash_;
        };
        if (!ValidIdent(username, 3, 31) || password.size() > 63) {
            crypto::VerifyPassword(password, dummy());
            return Error::InvalidCredentials;
        }
        // v15 phase 3 C3a (S2): the lookup runs in a top-level guarded read scope. The scope ends before the
        // (slow) password KDF, so no read lock is held across it.
        AccountId id = 0;
        std::string stored;
        bool found = false;
        {
            Txn t(db_.Handle(), Txn::Mode::Read);
            if (!t.begun()) return t.failure();
            Stmt s(db_.Handle(), "SELECT id, password_hash FROM accounts WHERE username = ?1");
            if (!s.valid()) return Error::Io;
            s.Bind(1, username);
            int rc = s.Step();
            if (rc != SQLITE_DONE && rc != SQLITE_ROW) return Error::Io;
            if (rc == SQLITE_ROW) {
                found = true;
                id = s.Int(0);
                stored = s.Text(1);
            }
        }
        if (!found) {
            crypto::VerifyPassword(password, dummy());
            return Error::InvalidCredentials;
        }
        if (!crypto::VerifyPassword(password, stored)) return Error::InvalidCredentials;
        if (crypto::NeedsRehash(stored, iterations_)) {
            // S3: best effort (an Io failure does not fail the login), but OwnershipLost DOES fail it.
            // C3a.1: compare-and-set on the hash read above (the KDF ran outside the read Txn). 0 rows changed means a
            // concurrent password change won: benign no-op, the login still succeeds and the newer hash is kept.
            const std::string fresh = crypto::HashPassword(password, iterations_);
            if (beforeRehashForTest_) beforeRehashForTest_();
            Txn t(db_.Handle());
            if (!t.begun()) {
                if (t.failure() == Error::OwnershipLost) return Error::OwnershipLost;
            } else {
                bool done = false;
                {
                    Stmt u(db_.Handle(), "UPDATE accounts SET password_hash = ?2 WHERE id = ?1 AND password_hash = ?3");
                    if (u.valid()) {
                        u.Bind(1, id);
                        u.Bind(2, fresh);
                        u.Bind(3, stored);
                        done = u.Step() == SQLITE_DONE;
                    }
                }
                if (done) t.Commit();  // best effort; an uncommitted scope rolls back in the destructor
            }
        }
        return id;
    } catch (const crypto::CryptoError&) {
        return Error::Io;
    }
}

// ---- Split auth (lane loginpool, R-66): the DB-only halves of Create / VerifyLogin. The KDF runs on the caller's
// thread (PersistenceService hash pool). SQL, transactions and CAS rule are the ones of Create / VerifyLogin above.
Result<AccountRepo::Lookup> AccountRepo::LookupLogin(const std::string& username)
{
    Lookup out;
    if (!ValidIdent(username, 3, 31)) return out;  // not found: the caller runs the dummy verify
    Txn t(db_.Handle(), Txn::Mode::Read);
    if (!t.begun()) return t.failure();
    Stmt s(db_.Handle(), "SELECT id, password_hash FROM accounts WHERE username = ?1");
    if (!s.valid()) return Error::Io;
    s.Bind(1, username);
    int rc = s.Step();
    if (rc != SQLITE_DONE && rc != SQLITE_ROW) return Error::Io;
    if (rc == SQLITE_ROW) {
        out.found = true;
        out.id = s.Int(0);
        out.hash = s.Text(1);
    }
    return out;
}

Result<Unit> AccountRepo::ReplaceHash(AccountId id, const std::string& expected, const std::string& fresh)
{
    Txn t(db_.Handle());
    if (!t.begun()) {
        if (t.failure() == Error::OwnershipLost) return Error::OwnershipLost;
        return Error::Io;  // best effort: the caller ignores Io
    }
    bool done = false;
    {
        Stmt u(db_.Handle(), "UPDATE accounts SET password_hash = ?2 WHERE id = ?1 AND password_hash = ?3");
        if (u.valid()) {
            u.Bind(1, id);
            u.Bind(2, fresh);
            u.Bind(3, expected);
            done = u.Step() == SQLITE_DONE;
        }
    }
    if (!done) return Error::Io;
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

Result<AccountId> AccountRepo::CreateWithHash(const std::string& username, const std::string& hash)
{
    if (!ValidIdent(username, 3, 31) || hash.empty()) return Error::InvalidInput;
    Txn t(db_.Handle());
    if (!t.begun()) return t.failure();
    AccountId id = 0;
    {
        Stmt s(db_.Handle(), "INSERT INTO accounts(username, password_hash) VALUES(?1, ?2)");
        if (!s.valid()) return Error::Io;
        s.Bind(1, username);
        s.Bind(2, hash);
        if (s.Step() != SQLITE_DONE) return MapConstraint(db_.Handle(), Error::UsernameTaken);
        id = AccountId(sqlite3_last_insert_rowid(db_.Handle()));
    }
    if (!t.Commit()) return Error::Io;
    return id;
}

// ---------------- CharacterRepo ----------------

namespace {
constexpr const char* kCharCols =
    "id, account_id, name, class_id, level, exp, hp, mp, gold, map_id, x, y, str, dex, intel, vit, data_version";

CharacterRecord ReadCharRow(const Stmt& s)
{
    CharacterRecord r;
    r.id = s.Int(0); r.accountId = s.Int(1); r.name = s.Text(2); r.classId = int32_t(s.Int(3));
    r.level = int32_t(s.Int(4)); r.exp = s.Int(5); r.hp = int32_t(s.Int(6)); r.mp = int32_t(s.Int(7));
    r.gold = s.Int(8); r.mapId = int32_t(s.Int(9)); r.x = float(s.Real(10)); r.y = float(s.Real(11));
    r.str = int32_t(s.Int(12)); r.dex = int32_t(s.Int(13)); r.intel = int32_t(s.Int(14)); r.vit = int32_t(s.Int(15));
    r.dataVersion = s.Int(16);
    return r;
}

// Schema16 E3 (Exp16 only): the extra column read after kCharCols, and the checked row domain of curve 16.
constexpr const char* kCharColsExp16 =
    "id, account_id, name, class_id, level, exp, hp, mp, gold, map_id, x, y, str, dex, intel, vit, data_version, exp_curve_version";
bool Exp16RowInDomain(const Stmt& s)
{
    if (sqlite3_column_type(s.get(), 4) != SQLITE_INTEGER || sqlite3_column_type(s.get(), 5) != SQLITE_INTEGER ||
        sqlite3_column_type(s.get(), 17) != SQLITE_INTEGER)
        return false;
    const int64_t level = s.Int(4), exp = s.Int(5);
    return s.Int(17) == 16 && level >= 1 && level <= 1000 && exp >= 0;  // exp is an int64: <= INT64_MAX by type
}
} // namespace

Result<CharacterId> CharacterRepo::Create(AccountId account, const std::string& name, int32_t classId)
{
    if (!ValidIdent(name, 2, 15) || classId < 0 || classId > 15) return Error::InvalidInput;
    Txn t(db_.Handle());  // v15 phase 3 C3a (S4)
    if (!t.begun()) return t.failure();
    CharacterId id = 0;
    {
        Stmt s(db_.Handle(), "INSERT INTO characters(account_id, name, class_id) VALUES(?1, ?2, ?3)");
        if (!s.valid()) return Error::Io;
        s.Bind(1, account);
        s.Bind(2, name);
        s.Bind(3, int64_t(classId));
        if (s.Step() != SQLITE_DONE) return MapConstraint(db_.Handle(), Error::NameTaken);
        id = CharacterId(sqlite3_last_insert_rowid(db_.Handle()));
    }
    if (!t.Commit()) return Error::Io;
    return id;
}

Result<std::vector<CharacterRecord>> CharacterRepo::ListByAccount(AccountId account)
{
    Txn t(db_.Handle(), Txn::Mode::Read);  // v15 phase 3 C3a (S5): guarded read scope
    if (!t.begun()) return t.failure();
    std::vector<CharacterRecord> out;
    {
        std::string sql = std::string("SELECT ") + (exp16_ ? kCharColsExp16 : kCharCols) + " FROM characters WHERE account_id = ?1 ORDER BY id";
        Stmt s(db_.Handle(), sql.c_str());
        if (!s.valid()) return Error::Io;
        s.Bind(1, account);
        int rc;
        while ((rc = s.Step()) == SQLITE_ROW) {
            if (exp16_ && !Exp16RowInDomain(s)) return Error::Io;  // schema16 E3: never a coerced / out-of-curve row
            out.push_back(ReadCharRow(s));
        }
        if (rc != SQLITE_DONE) return Error::Io;
    }
    if (!t.Commit()) return Error::Io;
    return out;
}

Result<CharacterRecord> CharacterRepo::Load(CharacterId id)
{
    sqlite3* h = db_.Handle();
    Txn snapshot(h, Txn::Mode::Read);  // consistent snapshot across the three reads; nests inside a caller's txn
    if (!snapshot.begun()) return snapshot.failure();

    std::string sql = std::string("SELECT ") + (exp16_ ? kCharColsExp16 : kCharCols) + " FROM characters WHERE id = ?1";
    Stmt s(h, sql.c_str());
    if (!s.valid()) return Error::Io;
    s.Bind(1, id);
    int rc = s.Step();
    if (rc == SQLITE_DONE) return Error::NotFound;
    if (rc != SQLITE_ROW) return Error::Io;
    if (exp16_ && !Exp16RowInDomain(s)) return Error::Io;  // schema16 E3: never a coerced / out-of-curve row
    CharacterRecord r = ReadCharRow(s);

    Stmt inv(h, "SELECT slot, item_id, count FROM inventory WHERE character_id = ?1 ORDER BY slot");
    if (!inv.valid()) return Error::Io;
    inv.Bind(1, id);
    while ((rc = inv.Step()) == SQLITE_ROW) r.inventory.push_back({int32_t(inv.Int(0)), int32_t(inv.Int(1)), int32_t(inv.Int(2))});
    if (rc != SQLITE_DONE) return Error::Io;

    Stmt eq(h, "SELECT equip_slot, item_id FROM equipment WHERE character_id = ?1 ORDER BY equip_slot");
    if (!eq.valid()) return Error::Io;
    eq.Bind(1, id);
    while ((rc = eq.Step()) == SQLITE_ROW) r.equipment.push_back({int32_t(eq.Int(0)), int32_t(eq.Int(1))});
    if (rc != SQLITE_DONE) return Error::Io;
    return r;
}

Result<Unit> CharacterRepo::Save(const CharacterRecord& r)
{
    if (!ValidRecord(r)) return Error::InvalidInput;
    sqlite3* h = db_.Handle();
    Txn t(h);
    if (!t.begun()) return t.failure();

    {
        // Fencing against DB-side grants: a snapshot older than the stored data_version would erase them.
        Stmt v(h, "SELECT data_version FROM characters WHERE id=?1");
        if (!v.valid()) return Error::Io;
        v.Bind(1, r.id);
        int rc = v.Step();
        if (rc == SQLITE_DONE) return Error::NotFound;
        if (rc != SQLITE_ROW) return Error::Io;
        if (v.Int(0) > r.dataVersion) return Error::StaleSnapshot;
    }
    Stmt u(h, "UPDATE characters SET level=?2, exp=?3, hp=?4, mp=?5, gold=?6, map_id=?7, x=?8, y=?9,"
              " str=?10, dex=?11, intel=?12, vit=?13 WHERE id=?1");
    if (!u.valid()) return Error::Io;
    u.Bind(1, r.id); u.Bind(2, int64_t(r.level)); u.Bind(3, r.exp); u.Bind(4, int64_t(r.hp)); u.Bind(5, int64_t(r.mp));
    u.Bind(6, r.gold); u.Bind(7, int64_t(r.mapId)); u.Bind(8, double(r.x)); u.Bind(9, double(r.y));
    u.Bind(10, int64_t(r.str)); u.Bind(11, int64_t(r.dex)); u.Bind(12, int64_t(r.intel)); u.Bind(13, int64_t(r.vit));
    if (u.Step() != SQLITE_DONE) return MapConstraint(h, Error::InvalidInput);
    if (sqlite3_changes(h) != 1) return Error::NotFound;

    Stmt di(h, "DELETE FROM inventory WHERE character_id = ?1");
    Stmt de(h, "DELETE FROM equipment WHERE character_id = ?1");
    if (!di.valid() || !de.valid()) return Error::Io;
    di.Bind(1, r.id); de.Bind(1, r.id);
    if (di.Step() != SQLITE_DONE || de.Step() != SQLITE_DONE) return Error::Io;

    Stmt ii(h, "INSERT INTO inventory(character_id, slot, item_id, count) VALUES(?1, ?2, ?3, ?4)");
    if (!ii.valid()) return Error::Io;
    for (const auto& it : r.inventory) {
        sqlite3_reset(ii.get());
        ii.Bind(1, r.id); ii.Bind(2, int64_t(it.slot)); ii.Bind(3, int64_t(it.itemId)); ii.Bind(4, int64_t(it.count));
        if (ii.Step() != SQLITE_DONE) return MapConstraint(h, Error::InvalidInput);
    }
    Stmt ie(h, "INSERT INTO equipment(character_id, equip_slot, item_id) VALUES(?1, ?2, ?3)");
    if (!ie.valid()) return Error::Io;
    for (const auto& it : r.equipment) {
        sqlite3_reset(ie.get());
        ie.Bind(1, r.id); ie.Bind(2, int64_t(it.equipSlot)); ie.Bind(3, int64_t(it.itemId));
        if (ie.Step() != SQLITE_DONE) return MapConstraint(h, Error::InvalidInput);
    }
    // Lane outbox (R-64): the town deliveries this snapshot carries are marked in the same transaction.
    switch (mmo::persistence::town::MarkTownOutboxDeliveredIn(h, r.id, r.townDeliveredOps)) {
    case mmo::persistence::town::OutboxMarkResult::Ok: break;
    case mmo::persistence::town::OutboxMarkResult::Io: return Error::Io;
    default: return Error::InvalidInput;  // unknown op id / owner: nothing of this snapshot is written
    }
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

Result<Unit> CharacterRepo::AddGold(CharacterId id, int64_t delta)
{
    // DB-side grant/charge. Bumps data_version so an older in-memory snapshot cannot overwrite it (StaleSnapshot).
    // Bounded to the game's uint32 gold range; checked in SQL so SQLite integer overflow (-> REAL) cannot occur.
    constexpr int64_t kMaxGold = 0xffffffffLL;
    if (delta < -kMaxGold || delta > kMaxGold) return Error::InvalidInput;
    sqlite3* h = db_.Handle();
    Txn t(h);
    if (!t.begun()) return t.failure();
    Stmt s(h, "UPDATE characters SET gold = gold + ?2, data_version = data_version + 1"
              " WHERE id = ?1 AND gold + ?2 BETWEEN 0 AND ?3");
    if (!s.valid()) return Error::Io;
    s.Bind(1, id);
    s.Bind(2, delta);
    s.Bind(3, kMaxGold);
    if (s.Step() != SQLITE_DONE) return MapConstraint(h, Error::InvalidInput);
    if (sqlite3_changes(h) != 1) {
        bool exists = false;
        Stmt e(h, "SELECT 1 FROM characters WHERE id = ?1");
        if (!e.valid()) return Error::Io;
        e.Bind(1, id);
        const int rc = e.Step();
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) return Error::Io;
        exists = rc == SQLITE_ROW;
        return exists ? Error::InvalidInput : Error::NotFound;
    }
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

// ---------------- GuildRepo ----------------

namespace {
// Returns guild id of character, 0 if none, -1 on error.
int64_t GuildOf(sqlite3* h, CharacterId c)
{
    Stmt s(h, "SELECT guild_id FROM guild_members WHERE character_id = ?1");
    if (!s.valid()) return -1;
    s.Bind(1, c);
    int rc = s.Step();
    if (rc == SQLITE_ROW) return s.Int(0);
    return rc == SQLITE_DONE ? 0 : -1;
}

bool CharacterExists(sqlite3* h, CharacterId c, bool& exists)
{
    Stmt s(h, "SELECT 1 FROM characters WHERE id = ?1");
    if (!s.valid()) return false;
    s.Bind(1, c);
    int rc = s.Step();
    exists = rc == SQLITE_ROW;
    return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

// Rank of member in guild: -1 not a member, -2 error.
int RankIn(sqlite3* h, GuildId g, CharacterId c)
{
    Stmt s(h, "SELECT rank FROM guild_members WHERE guild_id = ?1 AND character_id = ?2");
    if (!s.valid()) return -2;
    s.Bind(1, g); s.Bind(2, c);
    int rc = s.Step();
    if (rc == SQLITE_ROW) return int(s.Int(0));
    return rc == SQLITE_DONE ? -1 : -2;
}

bool ExecBound(sqlite3* h, const char* sql, int64_t a, int64_t b = 0, int64_t c = 0)
{
    Stmt s(h, sql);
    if (!s.valid()) return false;
    s.Bind(1, a); s.Bind(2, b); s.Bind(3, c);
    return s.Step() == SQLITE_DONE;
}
} // namespace

Result<GuildId> GuildRepo::Create(CharacterId leader, const std::string& name)
{
    if (!ValidIdent(name, 2, 15)) return Error::InvalidInput;
    sqlite3* h = db_.Handle();
    Txn t(h);
    if (!t.begun()) return t.failure();
    bool exists = false;
    if (!CharacterExists(h, leader, exists)) return Error::Io;
    if (!exists) return Error::ForeignKey;
    int64_t cur = GuildOf(h, leader);
    if (cur < 0) return Error::Io;
    if (cur > 0) return Error::AlreadyInGuild;
    Stmt s(h, "INSERT INTO guilds(name, leader_id) VALUES(?1, ?2)");
    if (!s.valid()) return Error::Io;
    s.Bind(1, name); s.Bind(2, leader);
    if (s.Step() != SQLITE_DONE) return MapConstraint(h, Error::NameTaken);
    GuildId g = sqlite3_last_insert_rowid(h);
    if (!ExecBound(h, "INSERT INTO guild_members(guild_id, character_id, rank) VALUES(?1, ?2, ?3)", g, leader, int64_t(GuildRank::Leader)))
        return MapConstraint(h, Error::AlreadyInGuild);
    if (!t.Commit()) return Error::Io;
    return g;
}

static Result<Unit> AddMemberIn(sqlite3* h, GuildId g, CharacterId member, size_t maxMembers, CharacterId inviter);

Result<Unit> GuildRepo::AddMember(GuildId g, CharacterId member, size_t maxMembers)
{
    return AddMemberIn(db_.Handle(), g, member, maxMembers, 0);
}

Result<Unit> GuildRepo::AddMemberByInvite(GuildId g, CharacterId member, CharacterId inviter, size_t maxMembers)
{
    if (inviter <= 0 || member <= 0 || inviter == member) return Error::InvalidInput;
    return AddMemberIn(db_.Handle(), g, member, maxMembers, inviter);
}

// inviter == 0: plain join. Otherwise the inviter's durable rank is checked inside the same write transaction.
static Result<Unit> AddMemberIn(sqlite3* h, GuildId g, CharacterId member, size_t maxMembers, CharacterId inviter)
{
    Txn t(h, Txn::Mode::Write);  // BEGIN IMMEDIATE at top level (R-33): the checks below hold the write lock
    if (!t.begun()) return t.failure();
    bool exists = false;
    {
        Stmt s(h, "SELECT 1 FROM guilds WHERE id = ?1");
        if (!s.valid()) return Error::Io;
        s.Bind(1, g);
        int rc = s.Step();
        if (rc == SQLITE_DONE) return Error::NotFound;
        if (rc != SQLITE_ROW) return Error::Io;
    }
    if (inviter != 0) {
        const int ir = RankIn(h, g, inviter);
        if (ir == -2) return Error::Io;
#ifndef MMO_R31_MUTANT_NO_INVITER_MEMBER
        if (ir == -1) return Error::NotInGuild;  // the inviter left / was kicked
#endif
#ifndef MMO_R31_MUTANT_NO_INVITER_RANK
        if (ir != int(GuildRank::Leader) && ir != int(GuildRank::Officer)) return Error::NotAuthorized;  // demoted
#endif
    }
    if (!CharacterExists(h, member, exists)) return Error::Io;
    if (!exists) return Error::ForeignKey;
    int64_t cur = GuildOf(h, member);
    if (cur < 0) return Error::Io;
#ifndef MMO_R31_MUTANT_NO_TARGET_GUILDLESS
    if (cur > 0) return Error::AlreadyInGuild;
#endif
    {
        Stmt n(h, "SELECT COUNT(*) FROM guild_members WHERE guild_id = ?1");
        if (!n.valid()) return Error::Io;
        n.Bind(1, g);
        if (n.Step() != SQLITE_ROW) return Error::Io;
#ifndef MMO_R31_MUTANT_NO_GUILD_FULL
        if (size_t(n.Int(0)) >= maxMembers) return Error::GuildFull;
#endif
    }
    if (!ExecBound(h, "INSERT INTO guild_members(guild_id, character_id, rank) VALUES(?1, ?2, ?3)", g, member, int64_t(GuildRank::Member)))
        return MapConstraint(h, Error::AlreadyInGuild);
    if (!t.Commit()) return Error::Io;
    return Unit{};
}

Result<Unit> GuildRepo::RemoveMember(GuildId g, CharacterId member)
{
    sqlite3* h = db_.Handle();
    Txn t(h);
    if (!t.begun()) return t.failure();
    int rank = RankIn(h, g, member);
    if (rank == -2) return Error::Io;
    if (rank == -1) return Error::NotInGuild;
    bool ok = rank == int(GuildRank::Leader)
        ? ExecBound(h, "DELETE FROM guilds WHERE id = ?1", g)  // cascades to members
        : ExecBound(h, "DELETE FROM guild_members WHERE guild_id = ?1 AND character_id = ?2", g, member);
    if (!ok || !t.Commit()) return Error::Io;
    return Unit{};
}

Result<Unit> GuildRepo::SetRank(GuildId g, CharacterId member, GuildRank rank)
{
    if (rank != GuildRank::Member && rank != GuildRank::Officer) return Error::InvalidInput;
    sqlite3* h = db_.Handle();
    Txn t(h);
    if (!t.begun()) return t.failure();
    int cur = RankIn(h, g, member);
    if (cur == -2) return Error::Io;
    if (cur == -1) return Error::NotInGuild;
    if (cur == int(GuildRank::Leader)) return Error::InvalidInput;  // use TransferLeader
    if (!ExecBound(h, "UPDATE guild_members SET rank = ?3 WHERE guild_id = ?1 AND character_id = ?2", g, member, int64_t(rank)) || !t.Commit())
        return Error::Io;
    return Unit{};
}

Result<Unit> GuildRepo::TransferLeader(GuildId g, CharacterId newLeader)
{
    sqlite3* h = db_.Handle();
    Txn t(h);
    if (!t.begun()) return t.failure();
    int cur = RankIn(h, g, newLeader);
    if (cur == -2) return Error::Io;
    if (cur == -1) return Error::NotInGuild;
    if (cur == int(GuildRank::Leader)) return Unit{};
    if (!ExecBound(h, "UPDATE guild_members SET rank = ?2 WHERE guild_id = ?1 AND rank = ?3", g, int64_t(GuildRank::Officer), int64_t(GuildRank::Leader)) ||
        !ExecBound(h, "UPDATE guild_members SET rank = ?3 WHERE guild_id = ?1 AND character_id = ?2", g, newLeader, int64_t(GuildRank::Leader)) ||
        !ExecBound(h, "UPDATE guilds SET leader_id = ?2 WHERE id = ?1", g, newLeader) || !t.Commit())
        return Error::Io;
    return Unit{};
}

Result<GuildRecord> GuildRepo::Load(GuildId g)
{
    sqlite3* h = db_.Handle();
    Txn snapshot(h, Txn::Mode::Read);
    if (!snapshot.begun()) return snapshot.failure();
    Stmt s(h, "SELECT id, name, leader_id FROM guilds WHERE id = ?1");
    if (!s.valid()) return Error::Io;
    s.Bind(1, g);
    int rc = s.Step();
    if (rc == SQLITE_DONE) return Error::NotFound;
    if (rc != SQLITE_ROW) return Error::Io;
    GuildRecord r;
    r.id = s.Int(0); r.name = s.Text(1); r.leaderId = s.Int(2);
    Stmt m(h, "SELECT m.character_id, c.name, m.rank FROM guild_members m JOIN characters c ON c.id = m.character_id"
              " WHERE m.guild_id = ?1 ORDER BY m.rank DESC, m.character_id");
    if (!m.valid()) return Error::Io;
    m.Bind(1, g);
    while ((rc = m.Step()) == SQLITE_ROW) r.members.push_back({m.Int(0), m.Text(1), GuildRank(m.Int(2))});
    if (rc != SQLITE_DONE) return Error::Io;
    return r;
}

Result<GuildId> GuildRepo::FindByCharacter(CharacterId c)
{
    Txn t(db_.Handle(), Txn::Mode::Read);  // v15 phase 3 C3a (S6): guarded read scope around the GuildOf helper
    if (!t.begun()) return t.failure();
    int64_t g = GuildOf(db_.Handle(), c);
    if (g < 0) return Error::Io;
    if (!t.Commit()) return Error::Io;
    if (g == 0) return Error::NotInGuild;
    return GuildId(g);
}

} // namespace mmo::persist
