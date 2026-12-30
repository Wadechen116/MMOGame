-- Town item model, PostgreSQL equivalent of TownItemStore.cpp (lane twpersist 2026-12-30).
-- NOT executed by any test in this lane (PG OFF). Idempotent: safe to run repeatedly; creates v1 in one transaction.
-- Own version marker mmo_town_items_meta; the main schema version is not touched. Refuses a newer marker.
-- Invariants as SQLite: balances 0..INT64_MAX, 17 active equip slots of a 20-slot store (17..19 reserved, empty),
-- enhance 0..30, sockets 0..4 with gems only in drilled sockets, expiry 0 = none/permanent, legacy slots 4/5 kept in
-- town_legacy_equip_overflow, op receipts make retries idempotent.
BEGIN;
SET LOCAL lock_timeout = '5s';
SET LOCAL statement_timeout = '30s';

CREATE TABLE IF NOT EXISTS mmo_town_items_meta (
    k        smallint PRIMARY KEY CHECK (k = 1),
    version  integer  NOT NULL CHECK (version >= 1)
);
LOCK TABLE mmo_town_items_meta IN EXCLUSIVE MODE;
DO $$ BEGIN
    IF EXISTS (SELECT 1 FROM mmo_town_items_meta WHERE version > 1) THEN
        RAISE EXCEPTION 'mmo_town_items_meta: schema too new';
    END IF;
END $$;

CREATE TABLE IF NOT EXISTS town_wallets (
    character_id  bigint PRIMARY KEY CHECK (character_id >= 1),
    gold          bigint NOT NULL CHECK (gold >= 0),
    points        bigint NOT NULL CHECK (points >= 0)
);
CREATE TABLE IF NOT EXISTS town_uid_counter (
    k         smallint PRIMARY KEY CHECK (k = 1),
    next_uid  bigint   NOT NULL CHECK (next_uid >= 1)
);
INSERT INTO town_uid_counter(k, next_uid) VALUES (1, 1) ON CONFLICT (k) DO NOTHING;
CREATE TABLE IF NOT EXISTS town_item_instances (
    uid            bigint   PRIMARY KEY CHECK (uid >= 1),
    character_id   bigint   NOT NULL CHECK (character_id >= 1),
    item_id        bigint   NOT NULL CHECK (item_id BETWEEN 1 AND 4294967295),
    category       smallint NOT NULL CHECK (category BETWEEN 0 AND 3),
    enhance_level  smallint NOT NULL CHECK (enhance_level BETWEEN 0 AND 30),
    broken         boolean  NOT NULL,
    socket_count   smallint NOT NULL CHECK (socket_count BETWEEN 0 AND 4),
    gem0 bigint NOT NULL CHECK (gem0 BETWEEN 0 AND 4294967295 AND (socket_count > 0 OR gem0 = 0)),
    gem1 bigint NOT NULL CHECK (gem1 BETWEEN 0 AND 4294967295 AND (socket_count > 1 OR gem1 = 0)),
    gem2 bigint NOT NULL CHECK (gem2 BETWEEN 0 AND 4294967295 AND (socket_count > 2 OR gem2 = 0)),
    gem3 bigint NOT NULL CHECK (gem3 BETWEEN 0 AND 4294967295 AND (socket_count > 3 OR gem3 = 0)),
    expires_at_ms  bigint   NOT NULL CHECK (expires_at_ms >= 0)
);
CREATE INDEX IF NOT EXISTS town_item_instances_owner ON town_item_instances(character_id);
CREATE TABLE IF NOT EXISTS town_equipment (
    character_id  bigint   NOT NULL CHECK (character_id >= 1),
    slot          smallint NOT NULL CHECK (slot BETWEEN 0 AND 19),
    item_id       bigint   NOT NULL CHECK (item_id BETWEEN 1 AND 4294967295),
    uid           bigint   NOT NULL CHECK (uid >= 0),
    PRIMARY KEY (character_id, slot)
);
CREATE UNIQUE INDEX IF NOT EXISTS town_equipment_uid ON town_equipment(uid) WHERE uid > 0;
CREATE TABLE IF NOT EXISTS town_mounts (
    character_id   bigint NOT NULL CHECK (character_id >= 1),
    mount_id       bigint NOT NULL CHECK (mount_id BETWEEN 1 AND 4294967295),
    expires_at_ms  bigint NOT NULL CHECK (expires_at_ms >= 0),
    PRIMARY KEY (character_id, mount_id)
);
CREATE TABLE IF NOT EXISTS town_legacy_migrated (
    character_id  bigint PRIMARY KEY CHECK (character_id >= 1),
    migrated_ms   bigint NOT NULL CHECK (migrated_ms >= 0)
);
CREATE TABLE IF NOT EXISTS town_legacy_equip_overflow (
    character_id  bigint  NOT NULL CHECK (character_id >= 1),
    legacy_slot   integer NOT NULL CHECK (legacy_slot >= 0),
    item_id       bigint  NOT NULL CHECK (item_id >= 1),
    migrated_ms   bigint  NOT NULL CHECK (migrated_ms >= 0),
    PRIMARY KEY (character_id, legacy_slot)
);
CREATE TABLE IF NOT EXISTS town_op_receipts (
    op_id         text     PRIMARY KEY CHECK (length(op_id) BETWEEN 1 AND 64),
    character_id  bigint   NOT NULL CHECK (character_id >= 1),
    kind          integer  NOT NULL CHECK (kind BETWEEN 0 AND 65535),
    result_code   integer  NOT NULL,
    gold_after    bigint   NOT NULL CHECK (gold_after >= 0),
    points_after  bigint   NOT NULL CHECK (points_after >= 0),
    payload       text     NOT NULL CHECK (octet_length(payload) <= 1024),
    created_ms    bigint   NOT NULL CHECK (created_ms >= 0)
);
INSERT INTO mmo_town_items_meta(k, version) VALUES (1, 1) ON CONFLICT (k) DO NOTHING;
COMMIT;

-- Idempotent op pattern (one transaction, per request):
--   BEGIN; INSERT INTO town_op_receipts(...) VALUES (...) ON CONFLICT (op_id) DO NOTHING RETURNING op_id;
--   no row returned -> SELECT the stored receipt, ROLLBACK, return it (nothing charged).
--   else: UPDATE town_wallets SET gold = gold + $d WHERE character_id = $c AND gold + $d BETWEEN 0 AND 9223372036854775807
--         (bigint overflow raises -> ROLLBACK), apply instance/mount rows, UPDATE the receipt's *_after, COMMIT.
