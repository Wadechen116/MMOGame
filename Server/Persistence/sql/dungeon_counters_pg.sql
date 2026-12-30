-- Dungeon instance counters, PostgreSQL equivalent of DungeonCounterStore.cpp (lane dcount 2026-12-30).
-- Not executed by any test in this lane (PG OFF). Idempotent: safe to run repeatedly; upgrades v1 -> v2 in one txn.
-- Same invariants as SQLite: one instance_counters row, next_seq 1..2^31 (2^31 = exhausted, never reused),
-- counters 0..65535, clears <= entries, nothing wraps.
BEGIN;
SET LOCAL lock_timeout = '5s';
SET LOCAL statement_timeout = '30s';

CREATE TABLE IF NOT EXISTS mmo_dungeon_counters_meta (
    k        smallint PRIMARY KEY CHECK (k = 1),
    version  integer  NOT NULL CHECK (version BETWEEN 1 AND 2)
);
LOCK TABLE mmo_dungeon_counters_meta IN EXCLUSIVE MODE;

-- v1
CREATE TABLE IF NOT EXISTS instance_counters (
    k         smallint PRIMARY KEY CHECK (k = 1),
    next_seq  bigint   NOT NULL CHECK (next_seq BETWEEN 1 AND 2147483648)
);
INSERT INTO instance_counters(k, next_seq) VALUES (1, 1) ON CONFLICT (k) DO NOTHING;
INSERT INTO mmo_dungeon_counters_meta(k, version) VALUES (1, 1) ON CONFLICT (k) DO NOTHING;

-- v2
CREATE TABLE IF NOT EXISTS dungeon_entry_counters (
    character_id  bigint   NOT NULL CHECK (character_id >= 1),
    template_map  integer  NOT NULL CHECK (template_map BETWEEN 1 AND 65535),
    difficulty    smallint NOT NULL CHECK (difficulty BETWEEN 0 AND 3),
    day_index     integer  NOT NULL CHECK (day_index BETWEEN 0 AND 106751991),
    entries       integer  NOT NULL CHECK (entries BETWEEN 0 AND 65535),
    clears        integer  NOT NULL CHECK (clears BETWEEN 0 AND 65535 AND clears <= entries),
    updated_ms    bigint   NOT NULL CHECK (updated_ms >= 0),
    PRIMARY KEY (character_id, template_map, difficulty, day_index)
);
CREATE INDEX IF NOT EXISTS dungeon_entry_counters_day ON dungeon_entry_counters(day_index);
UPDATE mmo_dungeon_counters_meta SET version = 2 WHERE k = 1 AND version = 1;
COMMIT;

-- Repository statements (bind order matches the SQLite store):
-- AllocateSeq:  UPDATE instance_counters SET next_seq = next_seq + 1
--               WHERE k = 1 AND next_seq <= 2147483647 RETURNING next_seq - 1;   -- 0 rows => Exhausted
-- Increment:    INSERT INTO dungeon_entry_counters AS d VALUES ($1,$2,$3,$4,$5,$6,$7)
--               ON CONFLICT (character_id, template_map, difficulty, day_index) DO UPDATE
--               SET entries = d.entries + excluded.entries, clears = d.clears + excluded.clears,
--                   updated_ms = excluded.updated_ms;                             -- CHECK violation => CounterOverflow
-- PurgeBefore:  DELETE FROM dungeon_entry_counters WHERE ctid IN (SELECT ctid FROM dungeon_entry_counters
--               WHERE day_index < $1 ORDER BY day_index LIMIT $2);               -- $2 <= 500
