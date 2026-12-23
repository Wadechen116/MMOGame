#include "ExpiryClock.h"
#include "PgWorldStore.h"
#include "Exp16Profile.h"
#include "RegistrationRules.h"

#include "WorldStoreCommon.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace mmo::store {

using namespace detail;
using pg::Param;

namespace {

Param D(double v)
{
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%.17g", v);  // round-trips every float exactly
    return Param::T(buf);
}
float F(const pg::Result& r, int row, int col) { return float(std::strtod(r.Text(row, col).c_str(), nullptr)); }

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
    // v5: character leases (PgGameStore), same meaning as SQLite v5.
    "CREATE TABLE character_leases (character_id BIGINT NOT NULL PRIMARY KEY REFERENCES characters(id) ON DELETE CASCADE,"
    "  owner_node BIGINT NOT NULL, owner_boot BIGINT NOT NULL, epoch BIGINT NOT NULL CHECK (epoch >= 0),"
    "  expires_db_ms BIGINT NOT NULL);"
    "CREATE INDEX idx_character_leases_owner ON character_leases(owner_node, owner_boot);",
    // v6: ground item positions, same meaning as SQLite v6 (taken_by = -1 is the despawn tombstone).
    "ALTER TABLE world_ground_items ADD COLUMN x DOUBLE PRECISION NOT NULL DEFAULT 0;"
    "ALTER TABLE world_ground_items ADD COLUMN y DOUBLE PRECISION NOT NULL DEFAULT 0;",
    // v7: durable social chat + guild membership generation, same meaning as SQLite v7. The generation default
    // draws from a sequence on every insert (existing rows get distinct values), never reused after leave/rejoin.
    "CREATE SEQUENCE guild_member_generation_seq AS BIGINT MINVALUE 1 NO CYCLE;"
    "ALTER TABLE guild_members ADD COLUMN generation BIGINT NOT NULL DEFAULT nextval('guild_member_generation_seq')"
    "  CHECK (generation > 0);"
    "ALTER SEQUENCE guild_member_generation_seq OWNED BY guild_members.generation;"
    "CREATE TABLE social_messages (id BIGSERIAL PRIMARY KEY,"
    "  world_id BIGINT NOT NULL, sender_id BIGINT NOT NULL, client_hi BIGINT NOT NULL, client_lo BIGINT NOT NULL,"
    "  server_hi BIGINT NOT NULL CHECK (server_hi > 0), scope INTEGER NOT NULL CHECK (scope IN (1, 2)),"
    "  target_id BIGINT NOT NULL, body BYTEA NOT NULL CHECK (octet_length(body) BETWEEN 1 AND 512),"
    "  fingerprint BYTEA NOT NULL CHECK (octet_length(fingerprint) <= 1024),"
    "  recipient_count INTEGER NOT NULL CHECK (recipient_count BETWEEN 0 AND 4096),"
    "  created_db_ms BIGINT NOT NULL, expires_db_ms BIGINT NOT NULL, dedup_until_db_ms BIGINT NOT NULL,"
    "  CONSTRAINT ux_social_messages_client UNIQUE (world_id, sender_id, client_hi, client_lo));"
    "CREATE TABLE social_mailboxes (world_id BIGINT NOT NULL, recipient_id BIGINT NOT NULL,"
    "  last_seq BIGINT NOT NULL DEFAULT 0 CHECK (last_seq >= 0),"
    "  pending_count BIGINT NOT NULL DEFAULT 0 CHECK (pending_count >= 0),"
    "  pending_bytes BIGINT NOT NULL DEFAULT 0 CHECK (pending_bytes >= 0),"
    "  reclaimed_count BIGINT NOT NULL DEFAULT 0 CHECK (reclaimed_count >= 0),"
    "  PRIMARY KEY (world_id, recipient_id));"
    "CREATE TABLE social_outbox (world_id BIGINT NOT NULL, recipient_id BIGINT NOT NULL,"
    "  message_id BIGINT NOT NULL REFERENCES social_messages(id),"
    "  seq BIGINT NOT NULL CHECK (seq > 0), state INTEGER NOT NULL CHECK (state IN (0, 1, 2)),"
    "  guild_id BIGINT NOT NULL DEFAULT 0, member_generation BIGINT NOT NULL DEFAULT 0,"
    "  bytes INTEGER NOT NULL CHECK (bytes BETWEEN 1 AND 512), expires_db_ms BIGINT NOT NULL,"
    "  PRIMARY KEY (world_id, recipient_id, message_id), UNIQUE (world_id, recipient_id, seq));"
    "CREATE INDEX idx_social_outbox_pending ON social_outbox(world_id, recipient_id, state, seq);"
    "CREATE INDEX idx_social_outbox_expiry ON social_outbox(state, expires_db_ms);"
    "CREATE INDEX idx_social_messages_dedup ON social_messages(dedup_until_db_ms, id);"
    "CREATE INDEX idx_social_outbox_message ON social_outbox(message_id, state);"
    "CREATE TABLE social_inbox (world_id BIGINT NOT NULL, recipient_id BIGINT NOT NULL,"
    "  server_hi BIGINT NOT NULL, server_lo BIGINT NOT NULL, seq BIGINT NOT NULL CHECK (seq > 0),"
    "  fingerprint BYTEA NOT NULL CHECK (octet_length(fingerprint) <= 1024), accepted_db_ms BIGINT NOT NULL,"
    "  PRIMARY KEY (world_id, recipient_id, server_hi, server_lo));"
    "CREATE TABLE social_sender_limits (world_id BIGINT NOT NULL, sender_id BIGINT NOT NULL,"
    "  window_start_ms BIGINT NOT NULL, publishes BIGINT NOT NULL DEFAULT 0 CHECK (publishes >= 0),"
    "  bytes BIGINT NOT NULL DEFAULT 0 CHECK (bytes >= 0), PRIMARY KEY (world_id, sender_id, window_start_ms));",
    // v8: durable monster HP, same meaning as SQLite v8 (hp valid only while hp_generation = generation).
    "ALTER TABLE world_entities ADD COLUMN hp INTEGER NOT NULL DEFAULT 0 CHECK (hp >= 0),"
    "  ADD COLUMN hp_generation BIGINT NOT NULL DEFAULT 0;",
    // v9: durable operation ids of fenced character writes, same meaning as SQLite v9.
    "CREATE TABLE character_applied_ops (character_id BIGINT NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  op_id BIGINT NOT NULL, fingerprint BIGINT NOT NULL, result_data_version BIGINT NOT NULL,"
    "  result_value BIGINT NOT NULL DEFAULT 0, applied_seq BIGINT NOT NULL CHECK (applied_seq > 0),"
    "  applied_at_ms BIGINT NOT NULL, PRIMARY KEY (character_id, op_id));"
    "CREATE UNIQUE INDEX ux_character_applied_ops_seq ON character_applied_ops(character_id, applied_seq);",
    // v10: per-sender social dedup floor, same meaning as SQLite v10 (uint64 halves bit-cast into BIGINT).
    "CREATE TABLE social_sender_dedup_floor (world_id BIGINT NOT NULL, sender_id BIGINT NOT NULL,"
    "  floor_hi BIGINT NOT NULL DEFAULT 0, floor_lo BIGINT NOT NULL DEFAULT 0, PRIMARY KEY (world_id, sender_id));",
    // v11: monster position checkpoint, same meaning as SQLite v11 (valid only with the hp checkpoint of the same
    // hp_generation; NULL = none).
    "ALTER TABLE world_entities ADD COLUMN cx REAL, ADD COLUMN cy REAL;",
    // v12: map-transfer handoff tickets, same meaning as SQLite v12 (hash-only; uint64 values bit-cast into BIGINT).
    "CREATE TABLE transfer_tickets (transfer_id BYTEA PRIMARY KEY CHECK (octet_length(transfer_id) = 16),"
    "  character_id BIGINT NOT NULL REFERENCES characters(id) ON DELETE CASCADE,"
    "  account_id BIGINT NOT NULL, op_id BIGINT NOT NULL, fingerprint BIGINT NOT NULL,"
    "  source_node BIGINT NOT NULL, source_boot BIGINT NOT NULL, source_epoch BIGINT NOT NULL,"
    "  dest_world BIGINT NOT NULL, dest_map BIGINT NOT NULL, dest_region BIGINT NOT NULL,"
    "  result_data_version BIGINT NOT NULL,"
    "  ticket_hash BYTEA NOT NULL CHECK (octet_length(ticket_hash) = 32),"
    "  issued_db_ms BIGINT NOT NULL, expires_db_ms BIGINT NOT NULL,"
    "  state SMALLINT NOT NULL DEFAULT 0 CHECK (state BETWEEN 0 AND 3),"
    "  claim_attempt BYTEA CHECK (claim_attempt IS NULL OR octet_length(claim_attempt) = 16),"
    "  claim_node BIGINT NOT NULL DEFAULT 0, claim_boot BIGINT NOT NULL DEFAULT 0,"
    "  claim_epoch BIGINT NOT NULL DEFAULT 0, claimed_db_ms BIGINT NOT NULL DEFAULT 0,"
    "  ended_db_ms BIGINT NOT NULL DEFAULT 0);"
    "CREATE UNIQUE INDEX ux_transfer_tickets_hash ON transfer_tickets(ticket_hash);"
    "CREATE INDEX ix_transfer_tickets_expires ON transfer_tickets(expires_db_ms);"
    "CREATE INDEX ix_transfer_tickets_character ON transfer_tickets(character_id, state);",
    // v13: loot windows of ground items, same meaning as SQLite v13 (loot_owner 0 = public, every pre-v13 row;
    // absolute DB-clock deadlines; eligible set captured at kill time, immutable).
    "ALTER TABLE world_ground_items ADD COLUMN loot_owner BIGINT NOT NULL DEFAULT 0 CHECK (loot_owner >= 0),"
    "  ADD COLUMN loot_created_db_ms BIGINT NOT NULL DEFAULT 0,"
    "  ADD COLUMN loot_owner_until_db_ms BIGINT NOT NULL DEFAULT 0,"
    "  ADD COLUMN loot_public_at_db_ms BIGINT NOT NULL DEFAULT 0;"
    "CREATE TABLE world_ground_item_loot (world_id BIGINT NOT NULL, entity_id BIGINT NOT NULL, generation BIGINT NOT NULL,"
    "  character_id BIGINT NOT NULL CHECK (character_id > 0),"
    "  PRIMARY KEY (world_id, entity_id, generation, character_id));",
    // v14: cross-map party authority, same tables and meaning as SQLite v14 (IPartyAuthorityStore.h). u64 values
    // bit-cast in BIGINT. party_auth_counters row 1 = id counters (0 = exhausted) AND the authority writer lock
    // (every mutation starts with SELECT ... FOR UPDATE on it).
    "CREATE TABLE party_auth_counters (id INTEGER PRIMARY KEY CHECK (id = 1),"
    "  next_party_id BIGINT NOT NULL CHECK (next_party_id >= 0),"
    "  next_invite_id BIGINT NOT NULL, next_epoch BIGINT NOT NULL);"
    "INSERT INTO party_auth_counters(id, next_party_id, next_invite_id, next_epoch) VALUES (1, 1, 1, 1);"
    "CREATE TABLE party_auth_parties (party_id BIGINT PRIMARY KEY CHECK (party_id > 0),"
    "  generation BIGINT NOT NULL CHECK (generation <> 0));"
    "CREATE TABLE party_auth_members (character_id BIGINT PRIMARY KEY CHECK (character_id > 0),"
    "  party_id BIGINT NOT NULL REFERENCES party_auth_parties(party_id),"
    "  pos INTEGER NOT NULL CHECK (pos BETWEEN 0 AND 6),"
    "  epoch BIGINT NOT NULL UNIQUE CHECK (epoch <> 0),"
    "  UNIQUE (party_id, pos));"
    "CREATE TABLE party_auth_invites (target_id BIGINT PRIMARY KEY CHECK (target_id > 0),"
    "  invite_id BIGINT NOT NULL UNIQUE CHECK (invite_id <> 0),"
    "  inviter_id BIGINT NOT NULL CHECK (inviter_id > 0),"
    "  party_id BIGINT NOT NULL REFERENCES party_auth_parties(party_id) DEFERRABLE INITIALLY DEFERRED,"
    "  expires_ms BIGINT NOT NULL);"
    "CREATE INDEX ix_party_auth_invites_party ON party_auth_invites(party_id);"
    "CREATE INDEX ix_party_auth_invites_expires ON party_auth_invites(expires_ms);"
    "CREATE TABLE party_auth_presence (character_id BIGINT PRIMARY KEY CHECK (character_id > 0),"
    "  node BIGINT NOT NULL CHECK (node BETWEEN 0 AND 4294967295),"
    "  boot BIGINT NOT NULL, session_gen BIGINT NOT NULL CHECK (session_gen <> 0));"
    "CREATE TABLE party_auth_sessions (actor_id BIGINT NOT NULL CHECK (actor_id > 0),"
    "  session_gen BIGINT NOT NULL CHECK (session_gen <> 0), high_water BIGINT NOT NULL CHECK (high_water <> 0),"
    "  PRIMARY KEY (actor_id, session_gen));"
    "CREATE TABLE party_auth_requests (actor_id BIGINT NOT NULL, session_gen BIGINT NOT NULL,"
    "  request_id BIGINT NOT NULL CHECK (request_id <> 0),"
    "  op INTEGER NOT NULL CHECK (op BETWEEN 0 AND 6), target BIGINT NOT NULL, invite_id BIGINT NOT NULL,"
    "  expected_gen BIGINT NOT NULL, result INTEGER NOT NULL CHECK (result BETWEEN 0 AND 26),"
    "  party_id BIGINT NOT NULL, generation BIGINT NOT NULL, out_invite_id BIGINT NOT NULL, epoch BIGINT NOT NULL,"
    "  dropped TEXT NOT NULL,"
    "  PRIMARY KEY (actor_id, session_gen, request_id),"
    "  FOREIGN KEY (actor_id, session_gen) REFERENCES party_auth_sessions(actor_id, session_gen));",
    // v15: peer-authorized party authority (.claude/proposals/peer-auth-dal-v15-R5.1.md s7). Forward only, one
    // transaction. M = one DB clock read. Presence rebuilt (u64 node, state 0..3 with per-state CHECK, lease_epoch,
    // presence_seq := session_gen bit for bit, offline_since, logout_intent); party members become unbound (state 3,
    // offline_since = M), others tombstones; every party pending_election = 1; dedupe dropped and re-keyed by
    // presence_seq; lease party marker (party_epoch / party_end_db_ms = 0); tickets rebuilt with finalize_by_db_ms
    // (claimed_db_ms + kTransferFinalizeWindowMs for claimed rows). Same meaning as SQLite v15; M = now() (transaction start).
    "CREATE TABLE party_auth_presence_v15 (character_id BIGINT PRIMARY KEY CHECK (character_id > 0),"
    "  state SMALLINT NOT NULL CHECK (state IN (0, 1, 2, 3)),"
    "  node BIGINT NOT NULL, boot BIGINT NOT NULL, lease_epoch BIGINT NOT NULL DEFAULT 0,"
    "  session_gen BIGINT NOT NULL CHECK (session_gen <> 0),"
    "  presence_seq BIGINT NOT NULL CHECK (presence_seq <> 0),"
    "  offline_since_db_ms BIGINT NOT NULL DEFAULT 0,"
    "  logout_intent SMALLINT NOT NULL DEFAULT 0 CHECK (logout_intent IN (0, 1)),"
    "  CONSTRAINT party_auth_presence_state_fields CHECK (CASE state WHEN 0 THEN node = 0 AND boot = 0 AND lease_epoch = 0 AND offline_since_db_ms = 0 AND logout_intent = 0 WHEN 1 THEN node <> 0 AND boot <> 0 AND lease_epoch <> 0 AND offline_since_db_ms = 0 WHEN 2 THEN node <> 0 AND boot <> 0 AND lease_epoch <> 0 AND offline_since_db_ms > 0 AND logout_intent = 0 WHEN 3 THEN node = 0 AND boot = 0 AND lease_epoch = 0 AND offline_since_db_ms > 0 AND logout_intent = 0 ELSE FALSE END));"
    "INSERT INTO party_auth_presence_v15(character_id, state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent) SELECT p.character_id, CASE WHEN m.character_id IS NULL THEN 0 ELSE 3 END, 0, 0, 0, p.session_gen, p.session_gen, CASE WHEN m.character_id IS NULL THEN 0 ELSE (extract(epoch from now()) * 1000)::bigint END, 0 FROM party_auth_presence p LEFT JOIN party_auth_members m ON m.character_id = p.character_id;"
    "INSERT INTO party_auth_presence_v15(character_id, state, node, boot, lease_epoch, session_gen, presence_seq, offline_since_db_ms, logout_intent) SELECT m.character_id, 3, 0, 0, 0, 1, 1, (extract(epoch from now()) * 1000)::bigint, 0 FROM party_auth_members m WHERE NOT EXISTS (SELECT 1 FROM party_auth_presence p WHERE p.character_id = m.character_id);"
    "DROP TABLE party_auth_presence;"
    "ALTER TABLE party_auth_presence_v15 RENAME TO party_auth_presence;"
    "ALTER TABLE party_auth_parties ADD COLUMN pending_election SMALLINT NOT NULL DEFAULT 0 CHECK (pending_election IN (0, 1));"
    "UPDATE party_auth_parties SET pending_election = 1;"
    "DROP TABLE party_auth_requests;"
    "DROP TABLE party_auth_sessions;"
    "CREATE TABLE party_auth_sessions (actor_id BIGINT NOT NULL CHECK (actor_id > 0),"
    "  presence_seq BIGINT NOT NULL CHECK (presence_seq <> 0), high_water BIGINT NOT NULL CHECK (high_water <> 0),"
    "  PRIMARY KEY (actor_id, presence_seq));"
    "CREATE TABLE party_auth_requests (actor_id BIGINT NOT NULL, presence_seq BIGINT NOT NULL,"
    "  request_id BIGINT NOT NULL CHECK (request_id <> 0),"
    "  op INTEGER NOT NULL CHECK (op BETWEEN 0 AND 6), target BIGINT NOT NULL, invite_id BIGINT NOT NULL,"
    "  expected_gen BIGINT NOT NULL, result INTEGER NOT NULL CHECK (result BETWEEN 0 AND 26 OR result IN (34, 35)),"
    "  party_id BIGINT NOT NULL, generation BIGINT NOT NULL, out_invite_id BIGINT NOT NULL, epoch BIGINT NOT NULL,"
    "  dropped TEXT NOT NULL,"
    "  PRIMARY KEY (actor_id, presence_seq, request_id),"
    "  FOREIGN KEY (actor_id, presence_seq) REFERENCES party_auth_sessions(actor_id, presence_seq));"
    "ALTER TABLE character_leases ADD COLUMN party_epoch BIGINT NOT NULL DEFAULT 0,"
    "  ADD COLUMN party_end_db_ms BIGINT NOT NULL DEFAULT 0,"
    "  ADD CONSTRAINT character_leases_party_marker CHECK (party_end_db_ms >= 0 AND (party_end_db_ms = 0 OR party_epoch <> 0));"
    "ALTER TABLE transfer_tickets ADD COLUMN finalize_by_db_ms BIGINT NOT NULL DEFAULT 0;"
    "UPDATE transfer_tickets SET finalize_by_db_ms = CASE WHEN claimed_db_ms > 9223372036854775807 - 30000 THEN 9223372036854775807 ELSE claimed_db_ms + 30000 END WHERE state = 1 OR claimed_db_ms <> 0;"
    "ALTER TABLE transfer_tickets ADD CONSTRAINT transfer_tickets_finalize_by CHECK (state <> 1 OR finalize_by_db_ms <> 0);",
    // v16 (schema16 step C, build-reports/schema16-plan/plan.md Revision 1): EXP16 profile. NEVER reached by
    // ApplyPgSchemaUpTo / ApplyPgMigrationStepInTx: only UpgradePgSchemaExplicit(to = 16) (PgExp16Upgrade.cpp) runs
    // it, inside its SERIALIZABLE transaction, BEFORE rewriting every character row; kPgExp16Finalize then validates.
    // Every relation / function is schema-qualified: "@S." is replaced by the bound, validated schema name
    // (detail16::RunPgExp16DdlInTx); the text is never run unsubstituted.
    // mmo_exp_profile: the persisted curve identity (one row, immutable). mmo_exp16_migration: per-character audit
    // (immutable). characters.exp_curve_version: DEFAULT 15 while rows are rewritten one by one to 16, constraints
    // NOT VALID (they still check every rewritten row), VALIDATE in kPgExp16Finalize.
    // world_kills (same column contract as SQLite v16): legacy_v15 (1 = receipt written by v15, every after-column
    // NULL, never fabricated, never read as 0; 0 = every after-column NOT NULL and in range), level_after, exp_after,
    // exp_applied, exp_capped, gold_after (u32 cap), data_version_after (>= 0).
    "CREATE FUNCTION @S.mmo_exp16_immutable() RETURNS trigger LANGUAGE plpgsql AS $f$"
    " BEGIN RAISE EXCEPTION 'exp16: % is immutable', TG_TABLE_NAME USING ERRCODE = 'restrict_violation'; END $f$;"
    "CREATE TABLE @S.mmo_exp_profile (id SMALLINT PRIMARY KEY CHECK (id = 1),"
    "  curve_version INTEGER NOT NULL CHECK (curve_version = 16),"
    "  old_curve TEXT NOT NULL CHECK (old_curve = 'legacy-reference-capped-u32'),"
    "  old_max_level INTEGER NOT NULL CHECK (old_max_level = 100),"
    "  old_curve_fnv64 TEXT NOT NULL CHECK (old_curve_fnv64 = 'cd927b4a7a94a259'),"
    "  new_curve TEXT NOT NULL CHECK (new_curve = 'cubic-10L3'),"
    "  new_max_level INTEGER NOT NULL CHECK (new_max_level = 1000),"
    "  new_curve_fnv64 TEXT NOT NULL CHECK (new_curve_fnv64 = '2955800d4ccce413'),"
    "  from_schema INTEGER NOT NULL CHECK (from_schema = 15),"
    "  migrated_rows BIGINT NOT NULL CHECK (migrated_rows >= 0),"
    "  backup_evidence TEXT NOT NULL CHECK (backup_evidence = 'pg-operator-confirmed'),"
    "  migrated_db_ms BIGINT NOT NULL CHECK (migrated_db_ms > 0));"
    "CREATE TABLE @S.mmo_exp16_migration (character_id BIGINT PRIMARY KEY CHECK (character_id > 0),"
    "  level INTEGER NOT NULL CHECK (level BETWEEN 1 AND 100),"
    "  old_exp BIGINT NOT NULL CHECK (old_exp >= 0), new_exp BIGINT NOT NULL CHECK (new_exp >= 0),"
    "  old_threshold BIGINT NOT NULL CHECK (old_threshold > 0), new_threshold BIGINT NOT NULL CHECK (new_threshold > 0),"
    "  remainder BIGINT NOT NULL CHECK (remainder >= 0 AND remainder < old_threshold),"
    "  at_full SMALLINT NOT NULL CHECK (at_full IN (0, 1)),"
    "  old_data_version BIGINT NOT NULL CHECK (old_data_version >= 0), new_data_version BIGINT NOT NULL,"
    "  CHECK (old_exp <= old_threshold AND new_exp <= new_threshold AND new_data_version = old_data_version + 1),"
    "  CHECK ((at_full = 1) = (old_exp = old_threshold AND new_exp = new_threshold)));"
    "CREATE TRIGGER trg_mmo_exp_profile_immutable BEFORE UPDATE OR DELETE ON @S.mmo_exp_profile"
    "  FOR EACH ROW EXECUTE FUNCTION @S.mmo_exp16_immutable();"
    "CREATE TRIGGER trg_mmo_exp_profile_no_truncate BEFORE TRUNCATE ON @S.mmo_exp_profile"
    "  FOR EACH STATEMENT EXECUTE FUNCTION @S.mmo_exp16_immutable();"
    "CREATE TRIGGER trg_mmo_exp16_migration_immutable BEFORE UPDATE OR DELETE ON @S.mmo_exp16_migration"
    "  FOR EACH ROW EXECUTE FUNCTION @S.mmo_exp16_immutable();"
    "CREATE TRIGGER trg_mmo_exp16_migration_no_truncate BEFORE TRUNCATE ON @S.mmo_exp16_migration"
    "  FOR EACH STATEMENT EXECUTE FUNCTION @S.mmo_exp16_immutable();"
    "ALTER TABLE @S.characters ADD COLUMN exp_curve_version INTEGER NOT NULL DEFAULT 15;"
    "ALTER TABLE @S.characters ADD CONSTRAINT characters_exp_curve_v16 CHECK (exp_curve_version = 16) NOT VALID;"
    "ALTER TABLE @S.characters ADD CONSTRAINT characters_level_v16 CHECK (level BETWEEN 1 AND 1000) NOT VALID;"
    "ALTER TABLE @S.world_kills ADD COLUMN legacy_v15 INTEGER NOT NULL DEFAULT 1,"
    "  ADD COLUMN level_after INTEGER, ADD COLUMN exp_after BIGINT, ADD COLUMN exp_applied BIGINT,"
    "  ADD COLUMN exp_capped INTEGER, ADD COLUMN gold_after BIGINT, ADD COLUMN data_version_after BIGINT;"
    "ALTER TABLE @S.world_kills ADD CONSTRAINT world_kills_after_v16 CHECK (CASE legacy_v15"
    "  WHEN 1 THEN level_after IS NULL AND exp_after IS NULL AND exp_applied IS NULL AND exp_capped IS NULL"
    "    AND gold_after IS NULL AND data_version_after IS NULL"
    "  WHEN 0 THEN level_after IS NOT NULL AND exp_after IS NOT NULL AND exp_applied IS NOT NULL AND exp_capped IS NOT NULL"
    "    AND gold_after IS NOT NULL AND data_version_after IS NOT NULL"
    "    AND level_after BETWEEN 1 AND 1000 AND exp_after >= 0 AND exp_applied >= 0 AND exp_capped IN (0, 1)"
    "    AND gold_after BETWEEN 0 AND 4294967295 AND data_version_after >= 0"
    "  ELSE FALSE END) NOT VALID;",
};

// v16 finalize (same transaction, after every character row was rewritten): new rows default to curve 16, every
// NOT VALID constraint is validated against all rows, and new kill receipts must state legacy_v15 explicitly.
const char kPgExp16Finalize[] =
    "ALTER TABLE @S.characters ALTER COLUMN exp_curve_version SET DEFAULT 16;"
    "ALTER TABLE @S.characters VALIDATE CONSTRAINT characters_exp_curve_v16;"
    "ALTER TABLE @S.characters VALIDATE CONSTRAINT characters_level_v16;"
    "ALTER TABLE @S.world_kills ALTER COLUMN legacy_v15 DROP DEFAULT;"
    "ALTER TABLE @S.world_kills VALIDATE CONSTRAINT world_kills_after_v16;";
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
    out.now = persist::expiry::ObserveDbClock(now.I(0, 0));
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
    if (res.Affected() != 1) return WErr::ExpiredLease;
    // UPDATE predicates precede row triggers. The final statement itself can
    // cross the lease deadline, so validate again after all its work finishes.
    RegionRow finalRow;
    return CheckFence(c, f, seq, finalRow);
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

// Distributed enforcement (RegistrationRules.h): node row FOR SHARE, then policy in a fresh statement.
WErr CheckRegistration(pg::Conn& c, const NodeIdentity& who)
{
    switch (registration::CheckPg(c, who)) {
    case registration::Check::Ok: return WErr::Ok;
    case registration::Check::Refused: return WErr::NotOwner;
    case registration::Check::Io: break;
    }
    return WErr::Io;
}

// Actor fence: locks the character's lease row (FOR UPDATE) AFTER the caller locked its characters row, then reads
// the DB clock in a separate statement (after any lock wait). Empty fence (fixture mode) -> Ok.
WErr CheckActorIn(pg::Conn& c, const ActorFence& a)
{
    if (a.Empty()) return WErr::Ok;
    auto r = c.Exec("SELECT owner_node, owner_boot, epoch, expires_db_ms FROM character_leases WHERE character_id=$1 FOR UPDATE",
                    {Param::I(a.characterId)});
    if (!r.Ok()) return WErr::Io;
    persist::lease::Row row;
    if (r.Rows() == 1) {
        row.exists = true;
        row.node = U(r.I(0, 0)); row.boot = U(r.I(0, 1)); row.epoch = U(r.I(0, 2)); row.expiresDbMs = r.I(0, 3);
    }
    auto now = c.Exec(std::string("SELECT ") + kNow);
    if (!now.Ok() || now.Rows() != 1) return WErr::Io;
    return CheckActorLease(a, row, now.I(0, 0));
}

WErr CheckActorAndVersion(pg::Conn& c, const ActorFence& a, int64_t version)
{
    if (WErr e = CheckActorIn(c, a); e != WErr::Ok) return e;
    if (!a.Empty() && version != a.expectedDataVersion) return WErr::ActorVersionMismatch;
    return WErr::Ok;
}

} // namespace

registration::Check registration::CheckPg(pg::Conn& c, const NodeIdentity& who)
{
    // Step 1: take the node row lock (Register/SetPolicy hold it exclusively while they change node or policy).
    auto node = c.Exec("SELECT active_boot, role, registration_epoch FROM registry_nodes WHERE node_id=$1 FOR SHARE",
                       {Param::I(S(who.node))});
    if (!node.Ok()) return Check::Io;
    if (node.Rows() != 1) return Check::Refused;
    // Step 2: read the policy in a NEW statement, after the lock wait, so a policy change committed while we
    // waited is visible (a policy column read in the locking SELECT could predate the wait).
    auto pol = c.Exec("SELECT enabled, authorized_role FROM registry_node_policy WHERE node_id=$1", {Param::I(S(who.node))});
    if (!pol.Ok()) return Check::Io;
    if (pol.Rows() != 1) return Check::Refused;
    Snapshot snap;
    snap.node = snap.policy = true;
    snap.activeBoot = U(node.I(0, 0));
    snap.role = node.I(0, 1);
    snap.registrationEpoch = node.I(0, 2);
    snap.enabled = pol.Text(0, 0) == "t";
    snap.authorizedRole = pol.I(0, 1);
    return Allowed(snap, who) ? Check::Ok : Check::Refused;
}

static_assert(kPgProductionSchemaVersion >= 0 && kPgProductionSchemaVersion <= kPgLatest, "production pin out of range");
static_assert(kPgLatest == kPgExp16SchemaVersion && kPgProductionSchemaVersion == kPgExp16SchemaVersion - 1,
              "v16 is reachable only through the explicit EXP16 upgrade");

namespace detail16 {
namespace {
// Substitutes "@S." with "<schema>." (schema validated by the caller: ^[a-z_][a-z0-9_]{0,62}$). Refuses a text
// with no placeholder or a schema outside the identifier charset (defence in depth).
bool Qualify(const char* sql, const std::string& schema, std::string& out)
{
    if (schema.empty() || schema.size() > 63) return false;
    for (char ch : schema)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) return false;
    if (schema[0] >= '0' && schema[0] <= '9') return false;
    out = sql;
    std::size_t n = 0;
    for (std::size_t at = out.find("@S."); at != std::string::npos; at = out.find("@S.", at + schema.size() + 1), ++n)
        out.replace(at, 2, schema);
    return n > 0;
}
bool RunQualified(pg::Conn& c, const char* sql, const std::string& schema, std::string& error)
{
    if (c.Idle() || !c.Healthy() || c.InFailedTx()) { error = "exp16 DDL requires the caller's open transaction"; return false; }
    std::string q;
    if (!Qualify(sql, schema, q)) { error = "exp16 DDL: invalid schema"; return false; }
    if (!c.Run(q)) { error = c.LastError(); return false; }
    return true;
}
}  // namespace
bool RunPgExp16DdlInTx(pg::Conn& c, const std::string& schema, std::string& error)
{
    return RunQualified(c, kPgMigrations[kPgExp16SchemaVersion - 1], schema, error);
}
bool RunPgExp16FinalizeInTx(pg::Conn& c, const std::string& schema, std::string& error)
{
    return RunQualified(c, kPgExp16Finalize, schema, error);
}
}  // namespace detail16

namespace {
const char kSchemaTooNew[] = "SchemaTooNew: database schema is newer than the production schema of this server build";
const char kUpgradeRequired[] =
    "SchemaUpgradeRequired: database schema is older than the production schema; take a backup, then run "
    "MMOGameServer --upgrade-schema postgres:<conninfo> --confirm-pg-backup-taken";
bool ApplyPgSchemaImpl(pg::Conn& c, int target, bool pinned, std::string& error);
// Read-only: -1 = no mmo_schema_version table (fresh), else the stored version. false on query error.
bool ProbePgVersion(pg::Conn& c, int64_t& out, std::string& error)
{
    out = -1;
    auto reg = c.Exec("SELECT to_regclass('mmo_schema_version') IS NOT NULL");
    if (!reg.Ok() || reg.Rows() != 1) { error = c.LastError(); return false; }
    if (reg.Text(0, 0) != "t") return true;
    auto v = c.Exec("SELECT max(version) FROM mmo_schema_version");
    if (!v.Ok()) { error = c.LastError(); return false; }
    out = (v.Rows() == 1 && !v.IsNull(0, 0)) ? v.I(0, 0) : 0;
    return true;
}
// Production gate on a version (-1 / 0 = fresh: allowed).
bool GateOk(int64_t v, std::string& error)
{
    if (v > kPgProductionSchemaVersion) { error = kSchemaTooNew; return false; }
    if (v > 0 && v < kPgProductionSchemaVersion) { error = kUpgradeRequired; return false; }
    return true;
}
}

bool ApplyPgSchema(pg::Conn& c, std::string& error)
{
    // C3f (R-09) refusal point: read-only probe (two SELECTs, autocommit, no lock, no DDL) before any write.
    int64_t v = -1;
    if (!ProbePgVersion(c, v, error) || !GateOk(v, error)) return false;
    return ApplyPgSchemaImpl(c, kPgProductionSchemaVersion, true, error);
}

bool UpgradePgSchemaExplicit(pg::Conn& c, bool confirmedBackup, int& fromVersion, std::string& error)
{
    fromVersion = -1;
    if (!confirmedBackup) {
        error = "refused: --confirm-pg-backup-taken is required (take a PostgreSQL backup first; nothing was changed)";
        return false;
    }
    int64_t v = -1;
    if (!ProbePgVersion(c, v, error)) return false;
    fromVersion = int(v < 0 ? 0 : v);
    if (v > kPgProductionSchemaVersion) { error = kSchemaTooNew; return false; }
    return ApplyPgSchemaUpTo(c, kPgProductionSchemaVersion, error);
}

bool ApplyPgSchemaUpTo(pg::Conn& c, int target, std::string& error) { return ApplyPgSchemaImpl(c, target, false, error); }

namespace {
bool ApplyPgSchemaImpl(pg::Conn& c, int target, bool pinned, std::string& error)
{
    if (target < 0 || target > kPgLatest) { error = "invalid target schema version"; return false; }
    // v16 (EXP16) changes character data: only UpgradePgSchemaExplicit(to = 16) may reach it.
    if (target > kPgProductionSchemaVersion) { error = "v16 requires the explicit EXP16 upgrade"; return false; }
    pg::Tx t(c);
    if (!t.begun()) { error = c.LastError(); return false; }
    // Serialize concurrent first starts of several nodes against the same database.
    if (!c.Run("SELECT pg_advisory_xact_lock(7469382910)")) {
        // R-34: lock_timeout on the schema serializer (SQLSTATE 55P03 lock_not_available) is LockBusy, not Io.
        error = c.LastFailure().rfind("55P03", 0) == 0 ? "LockBusy: schema serializer busy (" + c.LastError() + ")"
                                                         : c.LastError();
        return false;
    }
    if (!c.Run("CREATE TABLE IF NOT EXISTS mmo_schema_version (version INTEGER NOT NULL)")) {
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
    // Race defence after the probe: the Tx rolls back, so nothing from this attempt is kept.
    if (pinned && !GateOk(version, error)) return false;
    for (; version < target; ++version)
        if (!ApplyPgMigrationStepInTx(c, version, error)) return false;
    if (!t.Commit()) { error = c.LastError(); return false; }
    return true;
}
}  // namespace

bool ApplyPgMigrationStepInTx(pg::Conn& c, int from, std::string& error)
{
    // The caller owns the transaction boundary (ApplyPgSchemaUpTo's Tx, or OpenCappedPg's MigrationTx).
    if (c.Idle() || !c.Healthy() || c.InFailedTx()) { error = "migration step requires the caller's open transaction"; return false; }
    if (from < 0 || from >= kPgLatest) { error = "invalid migration step"; return false; }
    if (from >= kPgProductionSchemaVersion) { error = "v16 requires the explicit EXP16 upgrade"; return false; }
    if (!c.Run(kPgMigrations[from])) { error = c.LastError(); return false; }
    auto u = c.Exec("UPDATE mmo_schema_version SET version=$1 WHERE version=$2", {Param::I(from + 1), Param::I(from)});
    if (!u.Ok() || u.Affected() != 1) { error = u.Ok() ? "schema version row changed" : c.LastError(); return false; }
    return true;
}

int PgLatestSchemaVersion() { return kPgLatest; }

std::unique_ptr<PgWorldStore> PgWorldStore::AdoptCapped(std::unique_ptr<pg::Conn> c, const pg::CapExpect* expected)
{
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why) || c->Fence()->maxVersion > kPgProductionSchemaVersion) return nullptr;
    return std::unique_ptr<PgWorldStore>(new PgWorldStore(std::move(c)));
}

std::unique_ptr<PgWorldStore> PgWorldStore::Open(const std::string& conninfo, std::string& error)
{
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ApplyPgSchema(*c, error)) return nullptr;
    return std::unique_ptr<PgWorldStore>(new PgWorldStore(std::move(c)));
}

// The read-only v16 contract checks, inside the caller's open transaction (unqualified names: the caller guarantees
// search_path resolves to the target schema). Never writes, never ends the transaction.
namespace {
bool ValidateExp16ContractInTx(pg::Conn& c, int expectedVersion, std::string& error);
}
// Public v16 check: unchanged contract (exactly version 16).
bool ValidatePgExp16SchemaInTx(pg::Conn& c, std::string& error) { return ValidateExp16ContractInTx(c, kPgExp16SchemaVersion, error); }

namespace {
// The v16 contract at `expectedVersion` (16 for Exp16; 17 for the additive party17 schema, whose v16 objects are
// untouched). Only the version predicate differs.
bool ValidateExp16ContractInTx(pg::Conn& c, int expectedVersion, std::string& error)
{
    if (!c.Healthy() || c.Idle()) { error = "Exp16 validation requires an active transaction"; return false; }
    auto fail = [&](const std::string& why) {
        error = "Exp16 profile refused: " + why;
        return false;
    };
    auto reg = c.Exec("SELECT to_regclass('mmo_schema_version') IS NOT NULL, to_regclass('mmo_exp_profile') IS NOT NULL,"
                      " to_regclass('mmo_exp16_migration') IS NOT NULL");
    if (!reg.Ok() || reg.Rows() != 1) return fail("catalog probe failed");
    if (reg.Text(0, 0) != "t") return fail("no schema (fresh database): Exp16 requires an upgraded schema 16");
    auto v = c.Exec("SELECT version FROM mmo_schema_version");
    if (!v.Ok()) return fail("version read failed");
    if (v.Rows() != 1 || v.IsNull(0, 0) || v.I(0, 0) != expectedVersion)
        return fail("schema version is not exactly " + std::to_string(expectedVersion) + " (" + (v.Rows() == 1 && !v.IsNull(0, 0) ? std::to_string(v.I(0, 0)) : std::string("?")) + ")");
    if (reg.Text(0, 1) != "t" || reg.Text(0, 2) != "t") return fail("profile / audit table missing");
    auto p = c.Exec("SELECT id, curve_version, old_curve, old_max_level, old_curve_fnv64, new_curve, new_max_level, new_curve_fnv64,"
                    " from_schema, migrated_rows, backup_evidence, migrated_db_ms FROM mmo_exp_profile");
    if (!p.Ok()) return fail("profile read failed");
    if (p.Rows() != 1) return fail("profile must hold exactly one row");
    for (int col = 0; col < 12; ++col)
        if (p.IsNull(0, col)) return fail("profile has NULL columns");
    Exp16ProfileRow row;
    row.id = p.I(0, 0); row.curveVersion = p.I(0, 1); row.oldCurve = p.Text(0, 2); row.oldMaxLevel = p.I(0, 3);
    row.oldCurveFnv64 = p.Text(0, 4); row.newCurve = p.Text(0, 5); row.newMaxLevel = p.I(0, 6); row.newCurveFnv64 = p.Text(0, 7);
    row.fromSchema = p.I(0, 8); row.migratedRows = p.I(0, 9); row.backupEvidence = p.Text(0, 10); row.migratedDbMs = p.I(0, 11);
    std::string why;
    if (!Exp16ProfileRowApproved(row, why)) return fail("profile not the approved profile (" + why + ")");
    auto k = c.Exec("SELECT count(*) FROM pg_constraint WHERE convalidated AND ((conrelid = to_regclass('characters') AND conname IN"
                    " ('characters_exp_curve_v16', 'characters_level_v16')) OR (conrelid = to_regclass('world_kills') AND"
                    " conname = 'world_kills_after_v16'))");
    if (!k.Ok() || k.Rows() != 1) return fail("constraint probe failed");
    if (k.I(0, 0) != 3) return fail("v16 constraints missing or not validated");
    auto t = c.Exec("SELECT count(*) FROM pg_trigger WHERE NOT tgisinternal AND tgenabled = 'O' AND tgrelid IN"
                    " (to_regclass('mmo_exp_profile'), to_regclass('mmo_exp16_migration'))");
    if (!t.Ok() || t.Rows() != 1) return fail("trigger probe failed");
    if (t.I(0, 0) != 4) return fail("immutability triggers missing or disabled");
    auto d = c.Exec("SELECT count(*) FROM pg_attribute a LEFT JOIN pg_attrdef x ON x.adrelid = a.attrelid AND x.adnum = a.attnum"
                    " WHERE a.attrelid = to_regclass('world_kills') AND a.attname = 'legacy_v15' AND a.attnotnull AND x.oid IS NULL");
    if (!d.Ok() || d.Rows() != 1) return fail("column probe failed");
    if (d.I(0, 0) != 1) return fail("world_kills.legacy_v15 must be NOT NULL without a default");
    auto ck = c.Exec("SELECT count(*) FROM pg_attribute a JOIN pg_attrdef x ON x.adrelid = a.attrelid AND x.adnum = a.attnum"
                     " WHERE a.attrelid = to_regclass('characters') AND a.attname = 'exp_curve_version' AND a.attnotnull"
                     " AND pg_get_expr(x.adbin, x.adrelid) = '16'");
    if (!ck.Ok() || ck.Rows() != 1) return fail("column probe failed");
    if (ck.I(0, 0) != 1) return fail("characters.exp_curve_version must default to 16");
    return true;
}
}  // namespace

// ---------------------------------------------------------------- schema17 (party award)
namespace {
// Additive: three new tables + one trigger function + immutability triggers; nothing existing changes.
const char kPgParty17Ddl[] =
    "CREATE FUNCTION @S.mmo_party17_immutable() RETURNS trigger LANGUAGE plpgsql AS $f$"
    " BEGIN RAISE EXCEPTION 'party17: % is immutable', TG_TABLE_NAME USING ERRCODE = 'restrict_violation'; END $f$;"
    "CREATE TABLE @S.mmo_party17 (k SMALLINT PRIMARY KEY CHECK (k = 1),"
    "  schema_version INTEGER NOT NULL CHECK (schema_version = 17),"
    "  backup_evidence TEXT NOT NULL CHECK (backup_evidence = 'pg-operator-confirmed'),"
    "  migrated_by TEXT NOT NULL CHECK (length(migrated_by) BETWEEN 1 AND 200),"
    "  migrated_db_ms BIGINT NOT NULL CHECK (migrated_db_ms > 0));"
    "CREATE TABLE @S.world_kill_party (world_id BIGINT NOT NULL, entity_id BIGINT NOT NULL, generation BIGINT NOT NULL,"
    "  award_mode SMALLINT NOT NULL CHECK (award_mode = 1),"
    "  party_id BIGINT NOT NULL CHECK (party_id = 0),"
    "  party_generation BIGINT NOT NULL CHECK (party_generation = 0),"
    "  eligible_n SMALLINT NOT NULL CHECK (eligible_n BETWEEN 0 AND 7),"
    "  monster_level INTEGER NOT NULL CHECK (monster_level BETWEEN 1 AND 65535),"
    "  base_exp BIGINT NOT NULL CHECK (base_exp >= 0),"
    "  base_gold BIGINT NOT NULL CHECK (base_gold BETWEEN 0 AND 4294967295),"
    "  participants SMALLINT NOT NULL CHECK (participants BETWEEN 1 AND 8),"
    "  PRIMARY KEY (world_id, entity_id, generation));"
    "CREATE TABLE @S.world_kill_awards (world_id BIGINT NOT NULL, entity_id BIGINT NOT NULL, generation BIGINT NOT NULL,"
    "  character_id BIGINT NOT NULL CHECK (character_id > 0),"
    "  role SMALLINT NOT NULL CHECK (role IN (1, 2, 3)),"
    "  exp_intended BIGINT NOT NULL CHECK (exp_intended >= 0),"
    "  exp_applied BIGINT NOT NULL CHECK (exp_applied >= 0 AND exp_applied <= exp_intended),"
    "  gold_intended BIGINT NOT NULL CHECK (gold_intended BETWEEN 0 AND 4294967295),"
    "  gold_applied BIGINT NOT NULL CHECK (gold_applied >= 0 AND gold_applied <= gold_intended),"
    "  level_after INTEGER NOT NULL CHECK (level_after BETWEEN 1 AND 1000),"
    "  exp_after BIGINT NOT NULL CHECK (exp_after >= 0),"
    "  gold_after BIGINT NOT NULL CHECK (gold_after BETWEEN 0 AND 4294967295),"
    "  data_version_after BIGINT NOT NULL CHECK (data_version_after > 0),"
    "  CONSTRAINT world_kill_awards_role_exp CHECK (role = 1 OR exp_intended = 0),"
    "  CONSTRAINT world_kill_awards_role_gold CHECK (role <> 2 OR gold_intended = 0),"
    "  PRIMARY KEY (world_id, entity_id, generation, character_id));"
    "CREATE TRIGGER trg_mmo_party17_immutable BEFORE UPDATE OR DELETE ON @S.mmo_party17"
    "  FOR EACH ROW EXECUTE FUNCTION @S.mmo_party17_immutable();"
    "CREATE TRIGGER trg_world_kill_party_immutable BEFORE UPDATE OR DELETE ON @S.world_kill_party"
    "  FOR EACH ROW EXECUTE FUNCTION @S.mmo_party17_immutable();"
    "CREATE TRIGGER trg_world_kill_awards_immutable BEFORE UPDATE OR DELETE ON @S.world_kill_awards"
    "  FOR EACH ROW EXECUTE FUNCTION @S.mmo_party17_immutable();";
constexpr int kPgParty17Checks = 5 + 8 + 12;  // validated CHECK constraints on the three tables
}  // namespace

bool ValidatePgParty17SchemaInTx(pg::Conn& c, std::string& error)
{
    if (!ValidateExp16ContractInTx(c, kPgParty17SchemaVersion, error)) return false;
    auto fail = [&](const std::string& why) {
        error = "Party17 refused: " + why;
        return false;
    };
    auto reg = c.Exec("SELECT to_regclass('mmo_party17') IS NOT NULL AND to_regclass('world_kill_party') IS NOT NULL"
                      " AND to_regclass('world_kill_awards') IS NOT NULL");
    if (!reg.Ok() || reg.Rows() != 1) return fail("catalog probe failed");
    if (reg.Text(0, 0) != "t") return fail("party17 tables missing");
    auto m = c.Exec("SELECT k, schema_version, backup_evidence FROM mmo_party17");
    if (!m.Ok()) return fail("marker read failed");
    if (m.Rows() != 1 || m.I(0, 0) != 1 || m.I(0, 1) != kPgParty17SchemaVersion || m.Text(0, 2) != "pg-operator-confirmed")
        return fail("mmo_party17 must hold exactly the approved marker row");
    auto k = c.Exec("SELECT count(*) FROM pg_constraint WHERE contype = 'c' AND convalidated AND conrelid IN"
                    " (to_regclass('mmo_party17'), to_regclass('world_kill_party'), to_regclass('world_kill_awards'))");
    if (!k.Ok() || k.Rows() != 1) return fail("constraint probe failed");
    if (k.I(0, 0) != kPgParty17Checks) return fail("party17 CHECK constraints differ (" + std::to_string(k.I(0, 0)) + ")");
    auto t = c.Exec("SELECT count(*) FROM pg_trigger WHERE NOT tgisinternal AND tgenabled = 'O' AND tgrelid IN"
                    " (to_regclass('mmo_party17'), to_regclass('world_kill_party'), to_regclass('world_kill_awards'))");
    if (!t.Ok() || t.Rows() != 1) return fail("trigger probe failed");
    if (t.I(0, 0) != 3) return fail("party17 immutability triggers missing or disabled");
    return true;
}

bool ValidatePgParty17Schema(pg::Conn& c, std::string& error)
{
    if (!c.Healthy() || !c.Idle()) { error = "Party17 validation requires an idle connection"; return false; }
    if (!c.Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { error = "Party17 validation: BEGIN failed"; return false; }
    auto rollback = [&] { if (c.Healthy() && !c.Idle()) c.Run("ROLLBACK"); return false; };
    if (!ValidatePgParty17SchemaInTx(c, error)) return rollback();
    auto e = c.Exec("COMMIT");
    if (!e.Ok() || !c.Idle()) { error = "Party17 refused: validation COMMIT failed"; return rollback(); }
    return true;
}

namespace detail17 {
bool RunPgParty17DdlInTx(pg::Conn& c, const std::string& schema, std::string& error)
{
    if (c.Idle() || !c.Healthy() || c.InFailedTx()) { error = "party17 DDL requires the caller's open transaction"; return false; }
    if (schema.empty() || schema.size() > 63 || (schema[0] >= '0' && schema[0] <= '9')) { error = "party17 DDL: invalid schema"; return false; }
    for (char ch : schema)
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) { error = "party17 DDL: invalid schema"; return false; }
    std::string q = kPgParty17Ddl;
    for (std::size_t at = q.find("@S."); at != std::string::npos; at = q.find("@S.", at + schema.size() + 1))
        q.replace(at, 2, schema);
    if (!c.Run(q)) { error = c.LastError(); return false; }
    return true;
}
}  // namespace detail17

std::unique_ptr<PgWorldStore> PgWorldStore::OpenParty17(const std::string& conninfo, std::string& error)
{
    if (!pg::testing::UncappedProfileOpenAllowed()) { error = pg::kUncappedProfileOpenRefused; return nullptr; }
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ValidatePgParty17Schema(*c, error)) return nullptr;  // read-only; never any schema work
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgParty17Schema(reopened, why); });
    std::unique_ptr<PgWorldStore> s(new PgWorldStore(std::move(c), ExperienceProfile::Exp16));
    s->party17_ = true;
    return s;
}

std::unique_ptr<PgWorldStore> PgWorldStore::AdoptCappedParty17(std::unique_ptr<pg::Conn> c, std::string& error,
                                                              const pg::CapExpect* expected)
{
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why)) { error = "AdoptCappedParty17: " + (c ? why : std::string("no connection")); return nullptr; }
    if (c->Fence()->minVersion != kPgParty17SchemaVersion || c->Fence()->maxVersion != kPgParty17SchemaVersion) {
        error = "Party17 refused: the capped connection's fence does not admit exactly schema 17";
        return nullptr;
    }
    if (!ValidatePgParty17Schema(*c, error)) return nullptr;  // read-only; never any schema work
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgParty17Schema(reopened, why); });
    std::unique_ptr<PgWorldStore> s(new PgWorldStore(std::move(c), ExperienceProfile::Exp16));
    s->party17_ = true;
    return s;
}

bool ValidatePgExp16Schema(pg::Conn& c, std::string& error)
{
    if (!c.Healthy() || !c.Idle()) { error = "Exp16 validation requires an idle connection"; return false; }
    if (!c.Run("BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY")) { error = "Exp16 validation: BEGIN failed"; return false; }
    auto rollback = [&] { if (c.Healthy() && !c.Idle()) c.Run("ROLLBACK"); return false; };
    if (!ValidatePgExp16SchemaInTx(c, error)) return rollback();
    auto e = c.Exec("COMMIT");
    if (!e.Ok() || !c.Idle()) { error = "Exp16 profile refused: validation COMMIT failed"; return rollback(); }
    return true;
}

std::unique_ptr<PgWorldStore> PgWorldStore::Open(const std::string& conninfo, ExperienceProfile profile, std::string& error)
{
    if (profile == ExperienceProfile::Legacy) return Open(conninfo, error);
    if (profile != ExperienceProfile::Exp16) { error = "unknown profile"; return nullptr; }
    if (!pg::testing::UncappedProfileOpenAllowed()) { error = pg::kUncappedProfileOpenRefused; return nullptr; }
    auto c = pg::Conn::Open(conninfo, error);
    if (!c) return nullptr;
    if (!ValidatePgExp16Schema(*c, error)) return nullptr;  // read-only; no schema work in Exp16 mode
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgExp16Schema(reopened, why); });
    return std::unique_ptr<PgWorldStore>(new PgWorldStore(std::move(c), ExperienceProfile::Exp16));
}

std::unique_ptr<PgWorldStore> PgWorldStore::AdoptCapped(std::unique_ptr<pg::Conn> c, ExperienceProfile profile, std::string& error,
                                                       const pg::CapExpect* expected)
{
    if (profile == ExperienceProfile::Legacy) {
        auto s = AdoptCapped(std::move(c), expected);
        if (!s) error = "AdoptCapped: connection without a matching cap fence";
        return s;
    }
    if (profile != ExperienceProfile::Exp16) { error = "unknown profile"; return nullptr; }
    std::string why;
    if (!c || !pg::FenceAdmits(c->Fence(), expected, 1, kPgParty17SchemaVersion, why)) { error = "AdoptCapped: " + (c ? why : std::string("no connection")); return nullptr; }
    if (c->Fence()->minVersion != kPgExp16SchemaVersion || c->Fence()->maxVersion != kPgExp16SchemaVersion) {
        error = "Exp16 profile refused: the capped connection's fence does not admit schema 16";
        return nullptr;
    }
    if (!ValidatePgExp16Schema(*c, error)) return nullptr;
    c->ChainOnConnect([](pg::Conn& reopened, std::string& why) { return ValidatePgExp16Schema(reopened, why); });
    return std::unique_ptr<PgWorldStore>(new PgWorldStore(std::move(c), ExperienceProfile::Exp16));
}

WResult<Lease> PgWorldStore::Acquire(const RegionKey& r, const NodeIdentity& who, uint32_t ttlMs)
{
    if (who.node == 0 || who.boot == 0 || ttlMs == 0 || ttlMs > kMaxTtlMs) return WErr::InvalidInput;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    if (requireRegistration_)
        if (WErr e = CheckRegistration(c, who); e != WErr::Ok) return e;
    // Make sure the row exists so FOR UPDATE can serialize competing acquirers.
    if (!c.Exec("INSERT INTO world_regions(world_id, map_id, region_id) VALUES($1,$2,$3) ON CONFLICT DO NOTHING",
                RegionParams(r)).Ok())
        return WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, r, row); e != WErr::Ok) return e;
    int64_t expires = 0;  // fail closed before any lease write: valid clock, no overflow, never saturated
    if (!persist::expiry::CheckedExpiry(row.now, ttlMs, kMaxTtlMs, expires)) return WErr::Io;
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
    l.expiresAtMs = expires;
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
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    if (requireRegistration_)
        if (WErr e = CheckRegistration(c, f.owner); e != WErr::Ok) return e;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    int64_t expires = 0;  // fail closed before any lease write: valid clock, no overflow, never saturated
    if (!persist::expiry::CheckedExpiry(row.now, ttlMs, kMaxTtlMs, expires)) return WErr::Io;
    if (!row.exists || row.node != f.owner.node || row.boot != f.owner.boot) return WErr::NotOwner;
    if (row.epoch != f.epoch) return WErr::StaleEpoch;
    if (row.expires <= row.now) return WErr::ExpiredLease;
    auto p = RegionParams(f.region);
    p.push_back(Param::I(expires));
    if (!c.Exec("UPDATE world_regions SET lease_expires_ms=$4 WHERE world_id=$1 AND map_id=$2 AND region_id=$3", p).Ok() ||
        !t.Commit())
        return WErr::Io;
    Lease l;
    l.region = f.region;
    l.owner = f.owner;
    l.epoch = f.epoch;
    l.dbNowMs = row.now;
    l.expiresAtMs = expires;
    l.committedSeq = row.seq;
    return l;
}

WResult<persist::Unit> PgWorldStore::Release(const Fence& f)
{
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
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
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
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
    if (profile_ == ExperienceProfile::Exp16) return CommitKill16(f, expectedSeq, k);  // Legacy path below unchanged
    std::string fpb;
    if (WErr e = KillFp(f, k, fpb); e != WErr::Ok) return e;
    if (WErr e = ValidateActor(k.actor, k.killerCharacterId, allowUnfencedActors_); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(c, k.request, kReqKill, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Ok) return KillOutcome{true, prevSeq, 0};
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;
    // Loot windows (v13): created = the DB clock read by this transaction's fence (or the fixture clock). Checked
    // here, before any write of the kill: valid clock, no overflow of created + window.
    const bool owned = !k.lootEligible.empty();
    const int64_t created = owned ? LootNow(row.now) : 0;
    if (owned && !detail::LootWindowsFit(created, k.lootPublicMs)) return WErr::Io;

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

    // Lock order: region -> entity -> characters -> character_leases (actor fence), all before any write.
    auto cur = c.Exec("SELECT exp, gold, data_version FROM characters WHERE id=$1 FOR UPDATE", {Param::I(k.killerCharacterId)});
    if (!cur.Ok()) return WErr::Io;
    if (cur.Rows() == 0) return WErr::NotFound;
    const int64_t curExp = cur.I(0, 0), curGold = cur.I(0, 1), dataVersion = cur.I(0, 2);
    if (WErr e = CheckActorAndVersion(c, k.actor, dataVersion); e != WErr::Ok) return e;
    // v15 cap (uint32 game fields), bound-before-add (CheckedCappedRewardSum); out-of-profile rows refuse.
    int64_t exp = 0, gold = 0;
    if (!CheckedCappedRewardSum(curExp, k.expReward, exp) || !CheckedCappedRewardSum(curGold, k.goldReward, gold))
        return WErr::Io;

    auto kill = c.Exec("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq)"
                       " VALUES($1,$2,$3,$4,$5,$6,$7)",
                       {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation)),
                        Param::I(k.killerCharacterId), Param::I(S(k.request.hi)), Param::I(S(k.request.lo)), Param::I(S(seq))});
    if (!kill.Ok()) return Fail(kill);
    if (!c.Exec("UPDATE world_entities SET alive=false, version=$3, state=$4 WHERE world_id=$1 AND entity_id=$2",
                {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(version)), Param::B(k.finalState)}).Ok())
        return WErr::Io;

    if (!c.Exec("UPDATE characters SET exp=$2, gold=$3, data_version = data_version + 1 WHERE id=$1",
                {Param::I(k.killerCharacterId), Param::I(exp), Param::I(gold)}).Ok())
        return WErr::Io;

    // Loot windows: the absolute deadlines (created, checked above) are stored once and never recomputed.
    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(c, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        auto ins = c.Exec("INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y,"
                          " loot_owner, loot_created_db_ms, loot_owner_until_db_ms, loot_public_at_db_ms)"
                          " VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
                          {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)),
                           Param::I(S(f.region.map)), Param::I(S(f.region.region)), Param::I(d.itemId), Param::I(d.count),
                           D(double(d.x)), D(double(d.y)), Param::I(owned ? k.killerCharacterId : 0), Param::I(created),
                           Param::I(owned ? created + k.lootOwnerMs : 0), Param::I(owned ? created + k.lootPublicMs : 0)});
        if (!ins.Ok()) return Fail(ins);
        for (const int64_t ch : k.lootEligible) {
            auto el = c.Exec("INSERT INTO world_ground_item_loot(world_id, entity_id, generation, character_id) VALUES($1,$2,$3,$4)",
                             {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)), Param::I(ch)});
            if (!el.Ok()) return Fail(el);
        }
    }
    if (!InsertEvent(c, f.region, seq, f.epoch, kEventKill, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(c, k.request, kReqKill, k.entityId, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (WErr e = CheckActorIn(c, k.actor); e != WErr::Ok) return e;  // final actor check right before COMMIT
    if (!t.Commit()) return WErr::Io;
    return KillOutcome{false, seq, dataVersion + 1};
}

// Schema16 V16 kill (Exp16 profile only; Codex 041). Same transaction shape, locks, fences, drops, event and request
// record as the Legacy CommitKill above; differences:
//   - the killer row is read with its level; Exp16KillReceipt::Compute (curve 16 Normalize, INT64_MAX exp cap,
//     u32 gold cap, data_version + 1) yields the after-values BEFORE any write; a request-side refusal (negative
//     award / gold reward) is InvalidInput, a stored-state refusal (level / exp / gold / data_version outside the
//     domain) is Conflict; nothing is written in either case;
//   - world_kills gets legacy_v15 = 0 and the six after-values; characters gets level/exp/gold and data_version + 1
//     (compare-and-set on the read data_version) and its RETURNING row must equal the receipt (else Io, rollback);
//   - replay: the idempotent result (original seq) with mustReload = true; the stored after-values are returned for
//     diagnostics only when the receipt is a v16 one and satisfies the CHECK; a legacy_v15 = 1 receipt has
//     after = nullopt (never fabricated, never read as 0).
WResult<KillOutcome> PgWorldStore::CommitKill16(const Fence& f, uint64_t expectedSeq, const KillRequest& k)
{
    namespace KR = Exp16KillReceipt;
    std::string fpb;
    // V16 EXP domain 0..INT64_MAX (profile_ is the store's immutable validated profile); gold stays 0..UINT32_MAX.
    if (WErr e = KillFp(f, k, fpb, KR::kI64Max); e != WErr::Ok) return e;
    if (WErr e = ValidateActor(k.actor, k.killerCharacterId, allowUnfencedActors_); e != WErr::Ok) return e;
    if (!curve16_) return WErr::Io;  // unreachable: an Exp16 store always holds curve 16
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(c, k.request, kReqKill, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Ok) {
        KillOutcome out{true, prevSeq, 0};
        out.mustReload = true;
        auto rc = c.Exec("SELECT legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after"
                         " FROM world_kills WHERE world_id=$1 AND entity_id=$2 AND request_hi=$3 AND request_lo=$4",
                         {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.request.hi)), Param::I(S(k.request.lo))});
        if (!rc.Ok()) return WErr::Io;
        if (rc.Rows() == 1 && !rc.IsNull(0, 0) && rc.I(0, 0) == 0) {
            KR::StoredRow sr;
            sr.legacyV15 = 0;
            std::optional<int64_t>* cols[] = {&sr.levelAfter, &sr.expAfter, &sr.expApplied, &sr.expCapped, &sr.goldAfter, &sr.dataVersionAfter};
            for (int i = 0; i < 6; ++i)
                if (!rc.IsNull(0, i + 1)) *cols[i] = rc.I(0, i + 1);
            if (KR::SatisfiesCheck(sr))
                out.after = KillAfter{*sr.levelAfter, *sr.expAfter, *sr.expApplied, *sr.expCapped, *sr.goldAfter, *sr.dataVersionAfter};
        }
        return out;  // mustReload takes precedence: the caller applies nothing and reloads
    }
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;
    const bool owned = !k.lootEligible.empty();
    const int64_t created = owned ? LootNow(row.now) : 0;
    if (owned && !detail::LootWindowsFit(created, k.lootPublicMs)) return WErr::Io;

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

    // Lock order: region -> entity -> characters -> character_leases (actor fence), all before any write.
    auto cur = c.Exec("SELECT level, exp, gold, data_version FROM characters WHERE id=$1 FOR UPDATE", {Param::I(k.killerCharacterId)});
    if (!cur.Ok()) return WErr::Io;
    if (cur.Rows() == 0) return WErr::NotFound;
    const KR::PreKill pre{cur.I(0, 0), cur.I(0, 1), cur.I(0, 2), cur.I(0, 3)};
    if (WErr e = CheckActorAndVersion(c, k.actor, pre.dataVersion); e != WErr::Ok) return e;
    const KR::Result rec = KR::Compute(*curve16_, pre, k.expReward, k.goldReward);
    if (!rec) return (rec.status == KR::Status::InvalidAward || rec.status == KR::Status::InvalidGoldReward) ? WErr::InvalidInput : WErr::Conflict;
    const KR::After& a = rec.after;
    if (!KR::SatisfiesCheck(KR::ToStoredRow(a))) return WErr::Io;  // defensive; the DB CHECK enforces it too

    auto kill = c.Exec("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq,"
                       " legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after)"
                       " VALUES($1,$2,$3,$4,$5,$6,$7,0,$8,$9,$10,$11,$12,$13)",
                       {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation)),
                        Param::I(k.killerCharacterId), Param::I(S(k.request.hi)), Param::I(S(k.request.lo)), Param::I(S(seq)),
                        Param::I(a.levelAfter), Param::I(a.expAfter), Param::I(a.expApplied), Param::I(a.expCapped),
                        Param::I(a.goldAfter), Param::I(a.dataVersionAfter)});
    if (!kill.Ok()) return Fail(kill);
    if (!c.Exec("UPDATE world_entities SET alive=false, version=$3, state=$4 WHERE world_id=$1 AND entity_id=$2",
                {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(version)), Param::B(k.finalState)}).Ok())
        return WErr::Io;
    auto up = c.Exec("UPDATE characters SET level=$2, exp=$3, gold=$4, data_version = data_version + 1"
                     " WHERE id=$1 AND data_version=$5 RETURNING level, exp, gold, data_version",
                     {Param::I(k.killerCharacterId), Param::I(a.levelAfter), Param::I(a.expAfter), Param::I(a.goldAfter),
                      Param::I(pre.dataVersion)});
    if (!up.Ok()) return Fail(up);
    // The receipt must equal the committed characters row of this same transaction.
    if (up.Rows() != 1 || up.I(0, 0) != a.levelAfter || up.I(0, 1) != a.expAfter || up.I(0, 2) != a.goldAfter ||
        up.I(0, 3) != a.dataVersionAfter)
        return WErr::Io;

    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(c, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        auto ins = c.Exec("INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y,"
                          " loot_owner, loot_created_db_ms, loot_owner_until_db_ms, loot_public_at_db_ms)"
                          " VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
                          {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)),
                           Param::I(S(f.region.map)), Param::I(S(f.region.region)), Param::I(d.itemId), Param::I(d.count),
                           D(double(d.x)), D(double(d.y)), Param::I(owned ? k.killerCharacterId : 0), Param::I(created),
                           Param::I(owned ? created + k.lootOwnerMs : 0), Param::I(owned ? created + k.lootPublicMs : 0)});
        if (!ins.Ok()) return Fail(ins);
        for (const int64_t ch : k.lootEligible) {
            auto el = c.Exec("INSERT INTO world_ground_item_loot(world_id, entity_id, generation, character_id) VALUES($1,$2,$3,$4)",
                             {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)), Param::I(ch)});
            if (!el.Ok()) return Fail(el);
        }
    }
    if (!InsertEvent(c, f.region, seq, f.epoch, kEventKill, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(c, k.request, kReqKill, k.entityId, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (WErr e = CheckActorIn(c, k.actor); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    KillOutcome out{false, seq, a.dataVersionAfter};
    out.after = KillAfter{a.levelAfter, a.expAfter, a.expApplied, a.expCapped, a.goldAfter, a.dataVersionAfter};
    out.mustReload = false;
    return out;
}

// ---------------------------------------------------------------- schema17 party kill (PG)
namespace {
KillPartyOutcome PgPartyStatus(PartyKillStatus st)
{
    KillPartyOutcome o;
    o.status = st;
    return o;
}
KillPartyOutcome PgPartyFenceFailed(int64_t id, WErr why)
{
    KillPartyOutcome o;
    o.status = PartyKillStatus::FenceFailed;
    o.failedCharacterId = id;
    o.failure = why;
    return o;
}
std::string IdArray(const std::vector<PartyParticipant>& parts)
{
    std::string a = "{";
    for (size_t i = 0; i < parts.size(); ++i) a += (i ? "," : "") + std::to_string(parts[i].characterId);
    return a + "}";
}
}  // namespace

WResult<KillPartyOutcome> PgWorldStore::CommitKillParty16(const Fence& f, uint64_t expectedSeq, const KillPartyRequest& p)
{
    namespace KR = Exp16KillReceipt;
    if (p.mode == uint8_t(PartyAwardMode::Durable)) return PgPartyStatus(PartyKillStatus::Unsupported);  // fail closed
    if (!party17_ || !curve16_) return PgPartyStatus(PartyKillStatus::Unsupported);
    std::string fpb;
    std::vector<PartyParticipant> parts;
    if (WErr e = KillPartyFp(f, p, allowUnfencedActors_, fpb, parts); e != WErr::Ok) return e;
    const KillRequest& k = p.base;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;

    // 1. Replay by the ORIGINAL RequestId (own kind). Conflict is final: never re-keyed.
    uint64_t prevSeq = 0;
    int unusedSlot = 0;
    WErr r = LookupRequest(c, k.request, kReqKillParty, k.entityId, fpb, prevSeq, unusedSlot);
    if (r == WErr::Conflict) return PgPartyStatus(PartyKillStatus::Conflict);
    if (r == WErr::Ok) {
        KillPartyOutcome out = PgPartyStatus(PartyKillStatus::Replayed);
        out.seq = prevSeq;
        out.mustReload = true;
        auto rc = c.Exec("SELECT character_id, role, exp_intended, exp_applied, gold_intended, gold_applied, level_after, exp_after,"
                         " gold_after, data_version_after FROM world_kill_awards WHERE world_id=$1 AND entity_id=$2 AND generation=$3"
                         " ORDER BY character_id",
                         {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation))});
        if (!rc.Ok()) return WErr::Io;
        for (int i = 0; i < rc.Rows(); ++i) {
            PartyAwardApplied a;
            a.characterId = rc.I(i, 0); a.role = uint8_t(rc.I(i, 1)); a.expIntended = rc.I(i, 2); a.expApplied = rc.I(i, 3);
            a.goldIntended = rc.I(i, 4); a.goldApplied = rc.I(i, 5);
            a.after = KillAfter{rc.I(i, 6), rc.I(i, 7), rc.I(i, 3), rc.I(i, 3) != rc.I(i, 2) ? 1 : 0, rc.I(i, 8), rc.I(i, 9)};
            out.historical.push_back(a);
        }
        return out;  // the transaction rolls back; the caller reloads every participant
    }
    if (r != WErr::NotFound) return r;

    // 2. Region fence + entity.
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;
    const bool owned = !k.lootEligible.empty();
    const int64_t created = owned ? LootNow(row.now) : 0;
    if (owned && !detail::LootWindowsFit(created, k.lootPublicMs)) return WErr::Io;
    auto ent = c.Exec("SELECT generation, alive, version, map_id, region_id, kind FROM world_entities"
                      " WHERE world_id=$1 AND entity_id=$2 FOR UPDATE",
                      {Param::I(S(f.region.world)), Param::I(S(k.entityId))});
    if (!ent.Ok()) return WErr::Io;
    if (ent.Rows() == 0) return WErr::NotFound;
    if (ent.I(0, 5) != 2) return WErr::InvalidInput;
    if (U(ent.I(0, 3)) != f.region.map || U(ent.I(0, 4)) != f.region.region) return WErr::NotOwner;
    if (U(ent.I(0, 0)) != k.generation || ent.Text(0, 1) == "f") return WErr::Conflict;
    const uint64_t version = U(ent.I(0, 2)) + 1;

    // 3. All characters rows in ONE ordered locking statement, then all leases in ONE ordered locking statement
    //    (grouped; ascending CharId; never interleaved), then a fresh DB clock after every lock wait.
    const std::string ids = IdArray(parts);
    auto ch = c.Exec("SELECT id, level, exp, gold, data_version FROM characters WHERE id = ANY($1::bigint[]) ORDER BY id FOR UPDATE",
                     {Param::T(ids)});
    if (!ch.Ok()) return WErr::Io;
    if (lockTrace_) for (const auto& pp : parts) lockTrace_('c', pp.characterId);
    std::vector<KR::PreKill> pre(parts.size());
    {
        int row2 = 0;
        for (size_t i = 0; i < parts.size(); ++i) {
            if (row2 >= ch.Rows() || ch.I(row2, 0) != parts[i].characterId) return PgPartyFenceFailed(parts[i].characterId, WErr::NotFound);
            pre[i] = KR::PreKill{ch.I(row2, 1), ch.I(row2, 2), ch.I(row2, 3), ch.I(row2, 4)};
            ++row2;
        }
    }
    auto ls = c.Exec("SELECT character_id, owner_node, owner_boot, epoch, expires_db_ms FROM character_leases"
                     " WHERE character_id = ANY($1::bigint[]) ORDER BY character_id FOR UPDATE",
                     {Param::T(ids)});
    if (!ls.Ok()) return WErr::Io;
    if (lockTrace_) for (const auto& pp : parts) lockTrace_('l', pp.characterId);
    auto now = c.Exec(std::string("SELECT ") + kNow);
    if (!now.Ok() || now.Rows() != 1) return WErr::Io;
    const int64_t nowMs = now.I(0, 0);
    for (size_t i = 0; i < parts.size(); ++i) {
        const ActorFence& af = parts[i].fence;
        if (!af.Empty()) {
            persist::lease::Row lr;
            for (int j = 0; j < ls.Rows(); ++j)
                if (ls.I(j, 0) == parts[i].characterId) {
                    lr.exists = true;
                    lr.node = U(ls.I(j, 1)); lr.boot = U(ls.I(j, 2)); lr.epoch = U(ls.I(j, 3)); lr.expiresDbMs = ls.I(j, 4);
                }
            if (WErr e = CheckActorLease(af, lr, nowMs); e != WErr::Ok) return PgPartyFenceFailed(parts[i].characterId, e);
            if (pre[i].dataVersion != af.expectedDataVersion) return PgPartyFenceFailed(parts[i].characterId, WErr::ActorVersionMismatch);
        }
        if (parts[i].role == uint8_t(PartyAwardRole::Recipient) && pre[i].level != parts[i].level)
            return PgPartyFenceFailed(parts[i].characterId, WErr::ActorVersionMismatch);
    }

    // 4. After-values (curve 16, gold capped at UINT32_MAX) before any write.
    KillPartyOutcome out = PgPartyStatus(PartyKillStatus::Committed);
    size_t killerIdx = parts.size();
    for (size_t i = 0; i < parts.size(); ++i) {
        const KR::Result rec = KR::Compute(*curve16_, pre[i], parts[i].expIntended, parts[i].goldIntended);
        if (!rec) return PgPartyFenceFailed(parts[i].characterId, WErr::Conflict);
        if (!KR::SatisfiesCheck(KR::ToStoredRow(rec.after))) return WErr::Io;
        PartyAwardApplied a;
        a.characterId = parts[i].characterId;
        a.role = parts[i].role;
        a.expIntended = parts[i].expIntended;
        a.expApplied = rec.after.expApplied;
        a.goldIntended = parts[i].goldIntended;
        a.goldApplied = rec.after.goldAfter - pre[i].gold;
        a.after = KillAfter{rec.after.levelAfter, rec.after.expAfter, rec.after.expApplied, rec.after.expCapped,
                            rec.after.goldAfter, rec.after.dataVersionAfter};
        if (parts[i].characterId == k.killerCharacterId) killerIdx = i;
        out.lines.push_back(a);
    }
    if (killerIdx == parts.size()) return WErr::Io;
    const KillAfter& ka = out.lines[killerIdx].after;
    const uint64_t seq = expectedSeq + 1;

    // 5. Writes.
    auto kill = c.Exec("INSERT INTO world_kills(world_id, entity_id, generation, killer_character_id, request_hi, request_lo, seq,"
                       " legacy_v15, level_after, exp_after, exp_applied, exp_capped, gold_after, data_version_after)"
                       " VALUES($1,$2,$3,$4,$5,$6,$7,0,$8,$9,$10,$11,$12,$13)",
                       {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation)),
                        Param::I(k.killerCharacterId), Param::I(S(k.request.hi)), Param::I(S(k.request.lo)), Param::I(S(seq)),
                        Param::I(ka.levelAfter), Param::I(ka.expAfter), Param::I(ka.expApplied), Param::I(ka.expCapped),
                        Param::I(ka.goldAfter), Param::I(ka.dataVersionAfter)});
    if (!kill.Ok()) return Fail(kill);
    auto hdr = c.Exec("INSERT INTO world_kill_party(world_id, entity_id, generation, award_mode, party_id, party_generation, eligible_n,"
                      " monster_level, base_exp, base_gold, participants) VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)",
                      {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation)), Param::I(p.mode),
                       Param::I(p.partyId), Param::I(S(p.expectedPartyGeneration)), Param::I(p.eligibleN), Param::I(p.monsterLevel),
                       Param::I(k.expReward), Param::I(k.goldReward), Param::I(int64_t(parts.size()))});
    if (!hdr.Ok()) return Fail(hdr);
    for (size_t i = 0; i < parts.size(); ++i) {
        const PartyAwardApplied& a = out.lines[i];
        auto aw = c.Exec("INSERT INTO world_kill_awards(world_id, entity_id, generation, character_id, role, exp_intended, exp_applied,"
                         " gold_intended, gold_applied, level_after, exp_after, gold_after, data_version_after)"
                         " VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
                         {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation)), Param::I(a.characterId),
                          Param::I(a.role), Param::I(a.expIntended), Param::I(a.expApplied), Param::I(a.goldIntended),
                          Param::I(a.goldApplied), Param::I(a.after.levelAfter), Param::I(a.after.expAfter),
                          Param::I(a.after.goldAfter), Param::I(a.after.dataVersionAfter)});
        if (!aw.Ok()) return Fail(aw);
        auto up = c.Exec("UPDATE characters SET level=$2, exp=$3, gold=$4, data_version = data_version + 1"
                         " WHERE id=$1 AND data_version=$5 RETURNING level, exp, gold, data_version",
                         {Param::I(a.characterId), Param::I(a.after.levelAfter), Param::I(a.after.expAfter),
                          Param::I(a.after.goldAfter), Param::I(pre[i].dataVersion)});
        if (!up.Ok()) return Fail(up);
        if (up.Rows() != 1) return PgPartyFenceFailed(a.characterId, WErr::ActorVersionMismatch);
        if (up.I(0, 0) != a.after.levelAfter || up.I(0, 1) != a.after.expAfter || up.I(0, 2) != a.after.goldAfter ||
            up.I(0, 3) != a.after.dataVersionAfter)
            return WErr::Io;
    }
    if (!c.Exec("UPDATE world_entities SET alive=false, version=$3, state=$4 WHERE world_id=$1 AND entity_id=$2",
                {Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(version)), Param::B(k.finalState)}).Ok())
        return WErr::Io;
    for (const auto& d : k.drops) {
        bool used = false;
        if (WErr e = IdInUse(c, f.region.world, d.entityId, used); e != WErr::Ok) return e;
        if (used) return WErr::Conflict;
        auto ins = c.Exec("INSERT INTO world_ground_items(world_id, entity_id, generation, map_id, region_id, item_id, count, x, y,"
                          " loot_owner, loot_created_db_ms, loot_owner_until_db_ms, loot_public_at_db_ms)"
                          " VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13)",
                          {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)),
                           Param::I(S(f.region.map)), Param::I(S(f.region.region)), Param::I(d.itemId), Param::I(d.count),
                           D(double(d.x)), D(double(d.y)), Param::I(owned ? k.killerCharacterId : 0), Param::I(created),
                           Param::I(owned ? created + k.lootOwnerMs : 0), Param::I(owned ? created + k.lootPublicMs : 0)});
        if (!ins.Ok()) return Fail(ins);
        for (const int64_t cid : k.lootEligible) {
            auto el = c.Exec("INSERT INTO world_ground_item_loot(world_id, entity_id, generation, character_id) VALUES($1,$2,$3,$4)",
                             {Param::I(S(f.region.world)), Param::I(S(d.entityId)), Param::I(S(d.generation)), Param::I(cid)});
            if (!el.Ok()) return Fail(el);
        }
    }
    if (!InsertEvent(c, f.region, seq, f.epoch, kEventKill, k.eventPayload)) return WErr::Io;
    if (!RecordRequest(c, k.request, kReqKillParty, k.entityId, fpb, seq, -1)) return WErr::Io;

    // 6. Fresh DB clock before COMMIT: region (AdvanceSeq) and every participant's lease (CheckActorIn reads a new clock).
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    for (const auto& pp : parts)
        if (WErr e = CheckActorIn(c, pp.fence); e != WErr::Ok) return PgPartyFenceFailed(pp.characterId, e);
    if (!t.Commit()) return WErr::Io;
    out.seq = seq;
    return out;
}

WResult<PickupOutcome> PgWorldStore::CommitPickup(const Fence& f, uint64_t expectedSeq, const PickupRequest& p)
{
    std::string fpb;
    if (WErr e = PickupFp(f, p, fpb); e != WErr::Ok) return e;
    if (WErr e = ValidateActor(p.actor, p.characterId, allowUnfencedActors_); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    uint64_t prevSeq = 0;
    int prevSlot = -1;
    WErr r = LookupRequest(c, p.request, kReqPickup, p.entityId, fpb, prevSeq, prevSlot);
    if (r == WErr::Ok) return PickupOutcome{true, prevSeq, prevSlot, 0};
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;

    auto item = c.Exec("SELECT item_id, count, taken_by, map_id, region_id, loot_owner, loot_owner_until_db_ms,"
                       " loot_public_at_db_ms FROM world_ground_items"
                       " WHERE world_id=$1 AND entity_id=$2 AND generation=$3 FOR UPDATE",
                       {Param::I(S(f.region.world)), Param::I(S(p.entityId)), Param::I(S(p.generation))});
    if (!item.Ok()) return WErr::Io;
    if (item.Rows() == 0) return WErr::NotFound;
    if (U(item.I(0, 3)) != f.region.map || U(item.I(0, 4)) != f.region.region) return WErr::NotOwner;
    if (item.I(0, 2) != 0) return WErr::AlreadyTaken;
    const int64_t itemId = item.I(0, 0), count = item.I(0, 1);
    // Loot windows (v13), decided under the item row lock with the DB clock read after the region lock, before any
    // write; the CAS below repeats the predicate in SQL. Refused -> nothing written (the transaction rolls back).
    const int64_t lootNow = LootNow(row.now);
    {
        auto el = c.Exec("SELECT 1 FROM world_ground_item_loot WHERE world_id=$1 AND entity_id=$2 AND generation=$3 AND character_id=$4",
                         {Param::I(S(f.region.world)), Param::I(S(p.entityId)), Param::I(S(p.generation)), Param::I(p.characterId)});
        if (!el.Ok()) return WErr::Io;
        if (!LootAllows(item.I(0, 5), item.I(0, 6), item.I(0, 7), el.Rows() > 0, p.characterId, lootNow))
            return WErr::NotLootEligible;
    }

    // Lock the character row: serializes inventory changes for this character across all writers.
    auto ch = c.Exec("SELECT data_version FROM characters WHERE id=$1 FOR UPDATE", {Param::I(p.characterId)});
    if (!ch.Ok()) return WErr::Io;
    if (ch.Rows() == 0) return WErr::NotFound;
    const int64_t dataVersion = ch.I(0, 0);
    if (WErr e = CheckActorAndVersion(c, p.actor, dataVersion); e != WErr::Ok) return e;  // -> character_leases
    if (count > kMaxStack) return WErr::InventoryFull;  // legacy row above the shared stack bound: never grant it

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
    // CAS with the loot window predicate (v13) in the same statement.
    auto take = c.Exec("UPDATE world_ground_items SET taken_by=$4 WHERE world_id=$1 AND entity_id=$2 AND generation=$3 AND taken_by=0"
                       " AND (loot_owner=0 OR loot_owner=$4 OR $5 >= loot_public_at_db_ms OR ($5 >= loot_owner_until_db_ms AND EXISTS"
                       " (SELECT 1 FROM world_ground_item_loot l WHERE l.world_id=$1 AND l.entity_id=$2 AND l.generation=$3"
                       " AND l.character_id=$4)))",
                       {Param::I(S(f.region.world)), Param::I(S(p.entityId)), Param::I(S(p.generation)), Param::I(p.characterId),
                        Param::I(lootNow)});
    if (!take.Ok()) return WErr::Io;
    if (take.Affected() != 1) return WErr::AlreadyTaken;

    const uint64_t seq = expectedSeq + 1;
    if (!InsertEvent(c, f.region, seq, f.epoch, kEventPickup, p.eventPayload)) return WErr::Io;
    if (!RecordRequest(c, p.request, kReqPickup, p.entityId, fpb, seq, slot)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (WErr e = CheckActorIn(c, p.actor); e != WErr::Ok) return e;  // final actor check right before COMMIT
    if (!t.Commit()) return WErr::Io;
    return PickupOutcome{false, seq, slot, dataVersion + 1};
}

WResult<uint64_t> PgWorldStore::ExpireGroundItems(const Fence& f, const RequestId& request, uint64_t expectedSeq,
                                                  const std::vector<ItemKey>& items)
{
    std::vector<ItemKey> sorted;
    std::string fpb;
    if (WErr e = ExpireFp(f, items, sorted, fpb); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    // Region row FOR UPDATE first (serializes with every other writer of the region), then the request lookup.
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    uint64_t prevSeq = 0;
    int unused = 0;
    WErr r = LookupRequest(c, request, kReqExpire, f.region.region, fpb, prevSeq, unused);
    if (r == WErr::Ok) return prevSeq;
    if (r != WErr::NotFound) return r;
    if (WErr e = CheckFence(c, f, expectedSeq, row); e != WErr::Ok) return e;

    std::vector<uint8_t> outcomes(sorted.size(), 0);
    for (size_t i = 0; i < sorted.size(); i++) {
        const ItemKey& k = sorted[i];
        const std::vector<Param> key{Param::I(S(f.region.world)), Param::I(S(k.entityId)), Param::I(S(k.generation))};
        auto get = c.Exec("SELECT taken_by, map_id, region_id FROM world_ground_items"
                          " WHERE world_id=$1 AND entity_id=$2 AND generation=$3 FOR UPDATE", key);
        if (!get.Ok()) return WErr::Io;
        if (get.Rows() == 0) return WErr::NotFound;
        if (U(get.I(0, 1)) != f.region.map || U(get.I(0, 2)) != f.region.region) return WErr::NotOwner;
        const int64_t takenBy = get.I(0, 0);
        if (takenBy != 0) {
            outcomes[i] = takenBy == kTakenByExpired ? 2 : 1;
            continue;
        }
        auto p = key;
        p.push_back(Param::I(kTakenByExpired));
        auto tomb = c.Exec("UPDATE world_ground_items SET taken_by=$4 WHERE world_id=$1 AND entity_id=$2 AND generation=$3"
                           " AND taken_by=0", p);
        if (!tomb.Ok() || tomb.Affected() != 1) return WErr::Io;
    }
    const uint64_t seq = expectedSeq + 1;
    if (!InsertEvent(c, f.region, seq, f.epoch, kEventExpire, ExpirePayload(sorted, outcomes))) return WErr::Io;
    if (!RecordRequest(c, request, kReqExpire, f.region.region, fpb, seq, -1)) return WErr::Io;
    if (WErr e = AdvanceSeq(c, f, expectedSeq, seq); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return seq;
}

WResult<uint32_t> PgWorldStore::CheckpointMonsterHp(const Fence& f, const std::vector<MonsterHp>& batch)
{
    if (WErr e = ValidateHpBatch(batch); e != WErr::Ok) return e;
    pg::Conn& c = *conn_;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    // Region row FOR UPDATE first (same lock order as every other world write), lease fence without a sequence
    // precondition (a checkpoint neither reads nor advances the event sequence).
    RegionRow row;
    if (WErr e = LockRegion(c, f.region, row); e != WErr::Ok) return e;
    if (WErr e = CheckFence(c, f, row.seq, row); e != WErr::Ok) return e;
    // One statement for the whole batch: numeric array literals (no user text), bounded by kMaxHpBatch.
    // Coordinates: validated finite, printed with 9 significant digits (exact float round trip into REAL).
    std::string ids = "{", gens = "{", hps = "{", xs = "{", ys = "{";
    char buf[48];
    for (size_t i = 0; i < batch.size(); i++) {
        const char* sep = i ? "," : "";
        ids += sep + std::to_string(S(batch[i].entityId));
        gens += sep + std::to_string(S(batch[i].generation));
        hps += sep + std::to_string(batch[i].hp);
        std::snprintf(buf, sizeof buf, "%s%.9g", sep, double(batch[i].x));
        xs += buf;
        std::snprintf(buf, sizeof buf, "%s%.9g", sep, double(batch[i].y));
        ys += buf;
    }
    ids += "}"; gens += "}"; hps += "}"; xs += "}"; ys += "}";
    auto p = RegionParams(f.region);
    p.push_back(Param::T(ids));
    p.push_back(Param::T(gens));
    p.push_back(Param::T(hps));
    p.push_back(Param::T(xs));
    p.push_back(Param::T(ys));
    auto up = c.Exec("UPDATE world_entities w SET hp = v.hp, hp_generation = v.gen, cx = v.x, cy = v.y"
                     " FROM unnest($4::bigint[], $5::bigint[], $6::integer[], $7::real[], $8::real[]) AS v(id, gen, hp, x, y)"
                     " WHERE w.world_id=$1 AND w.entity_id=v.id AND w.generation=v.gen AND w.alive AND w.kind=2"
                     " AND w.map_id=$2 AND w.region_id=$3", p);
    if (!up.Ok()) return Fail(up);
    const uint32_t updated = uint32_t(up.Affected());
    // Final fence with a fresh DB clock (the region row stays locked: the sequence cannot have moved).
    RegionRow finalRow;
    if (WErr e = CheckFence(c, f, row.seq, finalRow); e != WErr::Ok) return e;
    if (!t.Commit()) return WErr::Io;
    return updated;
}

WResult<RegionSnapshot> PgWorldStore::LoadRegion(const RegionKey& r)
{
    pg::Conn& c = *conn_;
    // REPEATABLE READ: lease, entities and items form one consistent cut.
    // pg::Tx RR: plain BEGIN RR READ ONLY unfenced; the RR fence protocol (S + K before BEGIN) on a capped conn.
    pg::Tx t(c, pg::Iso::RepeatableReadReadOnly);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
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
    auto e = c.Exec("SELECT entity_id, kind, generation, version, alive, state, hp, hp_generation, cx, cy FROM world_entities"
                    " WHERE world_id=$1 AND map_id=$2 AND region_id=$3 ORDER BY entity_id",
                    RegionParams(r));
    if (!e.Ok()) return WErr::Io;
    for (int i = 0; i < e.Rows(); i++) {
        EntityState st{U(e.I(i, 0)), uint32_t(e.I(i, 1)), U(e.I(i, 2)), U(e.I(i, 3)), e.Text(i, 4) == "t", e.Bytea(i, 5)};
        st.checkpointHp = CheckpointHpOf(st, e.I(i, 6), U(e.I(i, 7)));
        const bool hasPos = !e.IsNull(i, 8) && !e.IsNull(i, 9);
        CheckpointPosOf(st, hasPos, hasPos ? double(F(e, i, 8)) : 0.0, hasPos ? double(F(e, i, 9)) : 0.0);
        snap.entities.push_back(std::move(st));
    }
    // taken_by = 0 only: picked-up (> 0) and expired (kTakenByExpired) items are tombstones.
    auto g = c.Exec("SELECT entity_id, generation, item_id, count, x, y, loot_owner, loot_owner_until_db_ms, loot_public_at_db_ms"
                    " FROM world_ground_items WHERE world_id=$1 AND map_id=$2 AND region_id=$3 AND taken_by=0 ORDER BY entity_id",
                    RegionParams(r));
    if (!g.Ok()) return WErr::Io;
    for (int i = 0; i < g.Rows(); i++)
        snap.items.push_back({U(g.I(i, 0)), U(g.I(i, 1)), int32_t(g.I(i, 2)), int32_t(g.I(i, 3)), F(g, i, 4), F(g, i, 5),
                              g.I(i, 6), g.I(i, 7), g.I(i, 8)});
    return snap;
}

WResult<std::vector<Event>> PgWorldStore::ReadEvents(const RegionKey& r, uint64_t afterSeq, uint32_t max)
{
    if (max == 0 || max > 4096) return WErr::InvalidInput;
    auto p = RegionParams(r);
    p.push_back(Param::I(S(afterSeq)));
    p.push_back(Param::I(max));
    pg::Conn& c = *conn_;
    pg::Tx t(c);  // C3b P13: guarded RC, one statement (RR adds nothing to a single-statement snapshot)
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    auto res = c.Exec("SELECT seq, epoch, type, payload FROM world_events WHERE world_id=$1 AND map_id=$2 AND region_id=$3"
                           " AND seq > $4 ORDER BY seq LIMIT $5",
                           p);
    if (!res.Ok() || !t.Commit()) return WErr::Io;
    std::vector<Event> out;
    for (int i = 0; i < res.Rows(); i++) out.push_back({U(res.I(i, 0)), U(res.I(i, 1)), uint32_t(res.I(i, 2)), res.Bytea(i, 3)});
    return out;
}

WResult<RegionHead> PgWorldStore::ReadRegionHead(const RegionKey& r)
{
    // C3b P14: guarded RC Tx (no FOR UPDATE/SHARE: never waits on a writer). RC, not RR: the region row and the
    // fallback clock read need no common snapshot (dbNowMs is a clock, not table state).
    pg::Conn& c = *conn_;
    if (!c.Idle()) return WErr::Io;
    pg::Tx t(c);
    if (!t.begun()) return c.OwnershipLost() ? WErr::OwnershipLost : WErr::Io;
    auto reg = c.Exec(std::string("SELECT owner_node, owner_boot, epoch, lease_expires_ms, committed_seq, ") + kNow +
                          " FROM world_regions WHERE world_id=$1 AND map_id=$2 AND region_id=$3",
                      RegionParams(r));
    if (!reg.Ok()) return WErr::Io;
    RegionHead h;
    if (reg.Rows() == 1) {
        h.exists = true;
        h.owner = {U(reg.I(0, 0)), U(reg.I(0, 1))};
        h.epoch = U(reg.I(0, 2));
        h.leaseExpiresDbMs = reg.I(0, 3);
        h.committedSeq = U(reg.I(0, 4));
        h.dbNowMs = reg.I(0, 5);
        if (!t.Commit()) return WErr::Io;
        return h;
    }
    auto n = c.Exec(std::string("SELECT ") + kNow, {});
    if (!n.Ok() || n.Rows() != 1 || !t.Commit()) return WErr::Io;
    h.dbNowMs = n.I(0, 0);
    return h;
}

} // namespace mmo::store
