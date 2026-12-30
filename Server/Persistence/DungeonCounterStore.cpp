// Dungeon instance counters persistence (owner: Claude). Lane dcount 2026-12-30. See DungeonCounterStore.h.
// Test-only mutants (never set in production): DCOUNT_MUTANT_DROP_SAVE (SaveCounter/Increment report Ok but write
// nothing), DCOUNT_MUTANT_NO_ROW_CHECK (rows are not validated on read), DCOUNT_MUTANT_NO_V1_UPGRADE (v1 DBs are
// left at v1).
#include "DungeonCounterStore.h"

#include "sqlite3.h"

#include <limits>

namespace mmo::persistence::dungeon {
namespace {

constexpr const char* kMetaDdl =
    "CREATE TABLE IF NOT EXISTS mmo_dungeon_counters_meta("
    " k INTEGER PRIMARY KEY CHECK (k = 1),"
    " version INTEGER NOT NULL CHECK (version BETWEEN 1 AND 2))";
constexpr const char* kSeqDdl =
    "CREATE TABLE IF NOT EXISTS instance_counters("
    " k INTEGER PRIMARY KEY CHECK (k = 1),"
    " next_seq INTEGER NOT NULL CHECK (typeof(next_seq) = 'integer' AND next_seq BETWEEN 1 AND 2147483648))";
constexpr const char* kEntryDdl =
    "CREATE TABLE IF NOT EXISTS dungeon_entry_counters("
    " character_id INTEGER NOT NULL CHECK (typeof(character_id) = 'integer' AND character_id >= 1),"
    " template_map INTEGER NOT NULL CHECK (typeof(template_map) = 'integer' AND template_map BETWEEN 1 AND 65535),"
    " difficulty INTEGER NOT NULL CHECK (typeof(difficulty) = 'integer' AND difficulty BETWEEN 0 AND 3),"
    " day_index INTEGER NOT NULL CHECK (typeof(day_index) = 'integer' AND day_index BETWEEN 0 AND 106751991),"
    " entries INTEGER NOT NULL CHECK (typeof(entries) = 'integer' AND entries BETWEEN 0 AND 65535),"
    " clears INTEGER NOT NULL CHECK (typeof(clears) = 'integer' AND clears BETWEEN 0 AND entries),"
    " updated_ms INTEGER NOT NULL CHECK (typeof(updated_ms) = 'integer' AND updated_ms >= 0),"
    " PRIMARY KEY (character_id, template_map, difficulty, day_index)) WITHOUT ROWID";
constexpr const char* kEntryDayIdx =
    "CREATE INDEX IF NOT EXISTS dungeon_entry_counters_day ON dungeon_entry_counters(day_index)";

struct Stmt {
    sqlite3_stmt* s = nullptr;
    int prep = SQLITE_ERROR;
    Stmt(sqlite3* db, const char* sql) { prep = sqlite3_prepare_v2(db, sql, -1, &s, nullptr); }
    ~Stmt() { sqlite3_finalize(s); }
    bool ok() const { return prep == SQLITE_OK && s; }
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
};

bool Exec(sqlite3* db, const char* sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

struct Txn {
    sqlite3* db;
    bool done = false;
    bool began;
    explicit Txn(sqlite3* d) : db(d) { began = Exec(db, "BEGIN IMMEDIATE"); }
    bool Commit() { done = true; return Exec(db, "COMMIT"); }
    ~Txn() { if (began && !done) Exec(db, "ROLLBACK"); }
};

bool TableExists(sqlite3* db, const char* name, bool& exists) {
    Stmt s(db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = ?1");
    if (!s.ok()) return false;
    sqlite3_bind_text(s.s, 1, name, -1, SQLITE_STATIC);
    if (sqlite3_step(s.s) != SQLITE_ROW) return false;
    exists = sqlite3_column_int64(s.s, 0) == 1;
    return true;
}

bool IntCol(sqlite3_stmt* s, int i, std::int64_t& v) {
    if (sqlite3_column_type(s, i) != SQLITE_INTEGER) return false;
    v = sqlite3_column_int64(s, i);
    return true;
}

// Reads one dungeon_entry_counters row (column order of kRowCols). false = Corrupt.
constexpr const char* kRowCols = "character_id, template_map, difficulty, day_index, entries, clears, updated_ms";
bool ReadRow(sqlite3_stmt* s, EntryCounterRow& r) {
    std::int64_t v[7];
    for (int i = 0; i < 7; ++i)
        if (!IntCol(s, i, v[i])) return false;
#ifndef DCOUNT_MUTANT_NO_ROW_CHECK
    if (v[0] < 1 || v[1] < 1 || v[1] > kMaxTemplateMap || v[2] < 0 || v[2] >= kDifficultyCount || v[3] < 0 ||
        v[3] > kMaxDayIndex || v[4] < 0 || v[4] > kMaxCounterValue || v[5] < 0 || v[5] > v[4] || v[6] < 0)
        return false;
#endif
    r.key.characterId = static_cast<std::uint64_t>(v[0]);
    r.key.templateMap = static_cast<std::uint32_t>(v[1]);
    r.key.difficulty = static_cast<std::uint8_t>(v[2]);
    r.key.dayIndex = static_cast<std::uint32_t>(v[3]);
    r.entries = static_cast<std::uint32_t>(v[4]);
    r.clears = static_cast<std::uint32_t>(v[5]);
    r.updatedMs = v[6];
    return true;
}

void BindKey(sqlite3_stmt* s, const EntryCounterKey& k) {
    sqlite3_bind_int64(s, 1, static_cast<sqlite3_int64>(k.characterId));
    sqlite3_bind_int64(s, 2, k.templateMap);
    sqlite3_bind_int64(s, 3, k.difficulty);
    sqlite3_bind_int64(s, 4, k.dayIndex);
}

bool ValidSeqValue(std::int64_t v) { return v >= 1 && v <= static_cast<std::int64_t>(kMaxInstanceSeq) + 1; }

DcStatus ReadNextSeq(sqlite3* db, std::uint32_t& next) {
    Stmt s(db, "SELECT next_seq, (SELECT count(*) FROM instance_counters) FROM instance_counters WHERE k = 1");
    if (!s.ok()) return DcStatus::Io;
    int rc = sqlite3_step(s.s);
    if (rc != SQLITE_ROW) return rc == SQLITE_DONE ? DcStatus::Corrupt : DcStatus::Io;
    std::int64_t v = 0, n = 0;
    if (!IntCol(s.s, 0, v) || !IntCol(s.s, 1, n) || n != 1) return DcStatus::Corrupt;
#ifndef DCOUNT_MUTANT_NO_ROW_CHECK
    if (!ValidSeqValue(v)) return DcStatus::Corrupt;
#endif
    next = static_cast<std::uint32_t>(v);
    return DcStatus::Ok;
}

DcStatus WriteNextSeq(sqlite3* db, std::uint32_t next) {
    Stmt u(db, "UPDATE instance_counters SET next_seq = ?1 WHERE k = 1");
    if (!u.ok()) return DcStatus::Io;
    sqlite3_bind_int64(u.s, 1, next);
    if (sqlite3_step(u.s) != SQLITE_DONE || sqlite3_changes(db) != 1) return DcStatus::Io;
    return DcStatus::Ok;
}

DcStatus ReadCounter(sqlite3* db, const EntryCounterKey& k, EntryCounterRow& out, bool& found) {
    std::string sql = std::string("SELECT ") + kRowCols +
                      " FROM dungeon_entry_counters WHERE character_id = ?1 AND template_map = ?2 AND difficulty = ?3"
                      " AND day_index = ?4";
    Stmt s(db, sql.c_str());
    if (!s.ok()) return DcStatus::Io;
    BindKey(s.s, k);
    int rc = sqlite3_step(s.s);
    found = false;
    if (rc == SQLITE_DONE) return DcStatus::Ok;
    if (rc != SQLITE_ROW) return DcStatus::Io;
    if (!ReadRow(s.s, out)) return DcStatus::Corrupt;
    found = true;
    return DcStatus::Ok;
}

DcStatus WriteCounter(sqlite3* db, const EntryCounterRow& r) {
#ifdef DCOUNT_MUTANT_DROP_SAVE
    (void)db; (void)r;
    return DcStatus::Ok;
#else
    std::string sql = std::string("INSERT INTO dungeon_entry_counters(") + kRowCols +
                      ") VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7) ON CONFLICT(character_id, template_map, difficulty,"
                      " day_index) DO UPDATE SET entries = excluded.entries, clears = excluded.clears,"
                      " updated_ms = excluded.updated_ms";
    Stmt s(db, sql.c_str());
    if (!s.ok()) return DcStatus::Io;
    BindKey(s.s, r.key);
    sqlite3_bind_int64(s.s, 5, r.entries);
    sqlite3_bind_int64(s.s, 6, r.clears);
    sqlite3_bind_int64(s.s, 7, r.updatedMs);
    return sqlite3_step(s.s) == SQLITE_DONE ? DcStatus::Ok : DcStatus::Io;
#endif
}

}  // namespace

const char* DcStatusText(DcStatus s) {
    switch (s) {
    case DcStatus::Ok: return "Ok";
    case DcStatus::NotOpen: return "NotOpen";
    case DcStatus::Io: return "Io";
    case DcStatus::Corrupt: return "Corrupt";
    case DcStatus::SchemaTooNew: return "SchemaTooNew";
    case DcStatus::InvalidInput: return "InvalidInput";
    case DcStatus::Exhausted: return "Exhausted";
    case DcStatus::CounterOverflow: return "CounterOverflow";
    case DcStatus::NotMonotonic: return "NotMonotonic";
    case DcStatus::TooManyRows: return "TooManyRows";
    }
    return "?";
}

bool ValidKey(const EntryCounterKey& k) {
    return k.characterId >= 1 && k.characterId <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) &&
           k.templateMap >= 1 && k.templateMap <= kMaxTemplateMap && k.difficulty < kDifficultyCount &&
           k.dayIndex <= kMaxDayIndex;
}

bool ValidRow(const EntryCounterRow& r) {
    return ValidKey(r.key) && r.entries <= kMaxCounterValue && r.clears <= r.entries && r.updatedMs >= 0;
}

DungeonCounterStore::~DungeonCounterStore() { Close(); }

void DungeonCounterStore::Close() {
    if (db_) sqlite3_close_v2(db_);
    db_ = nullptr;
}

DcStatus DungeonCounterStore::Open(const std::string& path) {
    Close();
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) !=
        SQLITE_OK) {
        sqlite3_close_v2(db);
        return DcStatus::Io;
    }
    sqlite3_busy_timeout(db, 5000);  // bounded wait
    db_ = db;
    DcStatus st = Upgrade_();
    if (st == DcStatus::Ok) st = VerifyAll_();
    if (st != DcStatus::Ok) Close();
    return st;
}

int DungeonCounterStore::SchemaVersion(DcStatus* st) const {
    auto set = [&](DcStatus s) { if (st) *st = s; };
    if (!db_) { set(DcStatus::NotOpen); return -1; }
    bool has = false;
    if (!TableExists(db_, "mmo_dungeon_counters_meta", has)) { set(DcStatus::Io); return -1; }
    if (!has) { set(DcStatus::Ok); return 0; }
    Stmt s(db_, "SELECT version, (SELECT count(*) FROM mmo_dungeon_counters_meta) FROM mmo_dungeon_counters_meta"
                " WHERE k = 1");
    if (!s.ok()) { set(DcStatus::Io); return -1; }
    std::int64_t v = 0, n = 0;
    if (sqlite3_step(s.s) != SQLITE_ROW || !IntCol(s.s, 0, v) || !IntCol(s.s, 1, n) || n != 1 || v < 1) {
        set(DcStatus::Corrupt);
        return -1;
    }
    if (v > kDungeonCounterSchemaVersion) { set(DcStatus::SchemaTooNew); return static_cast<int>(v > 1000 ? 1000 : v); }
    set(DcStatus::Ok);
    return static_cast<int>(v);
}

DcStatus DungeonCounterStore::Upgrade_() {
    Txn t(db_);
    if (!t.began) return DcStatus::Io;
    DcStatus st = DcStatus::Ok;
    int v = SchemaVersion(&st);
    if (st != DcStatus::Ok) return st;
    bool hasSeq = false, hasEntry = false;
    if (!TableExists(db_, "instance_counters", hasSeq) || !TableExists(db_, "dungeon_entry_counters", hasEntry))
        return DcStatus::Io;
    // A marker must agree with the tables it claims; tables without a marker are not ours -> Corrupt.
    if (v == 0 && (hasSeq || hasEntry)) return DcStatus::Corrupt;
    if (v >= 1 && !hasSeq) return DcStatus::Corrupt;
    if (v == 1 && hasEntry) return DcStatus::Corrupt;
    if (v == 2 && !hasEntry) return DcStatus::Corrupt;
    if (v == kDungeonCounterSchemaVersion) return DcStatus::Ok;  // idempotent: no write, ROLLBACK of empty txn
    if (v == 0) {
        if (!Exec(db_, kMetaDdl) || !Exec(db_, kSeqDdl) ||
            !Exec(db_, "INSERT INTO instance_counters(k, next_seq) VALUES (1, 1)") ||
            !Exec(db_, "INSERT INTO mmo_dungeon_counters_meta(k, version) VALUES (1, 1)"))
            return DcStatus::Io;
        v = 1;
    }
#ifdef DCOUNT_MUTANT_NO_V1_UPGRADE
    if (v == -1) {  // mutant: the v1 -> v2 step never runs
#else
    if (v == 1) {
#endif
        if (!Exec(db_, kEntryDdl) || !Exec(db_, kEntryDayIdx) ||
            !Exec(db_, "UPDATE mmo_dungeon_counters_meta SET version = 2 WHERE k = 1"))
            return DcStatus::Io;
    }
    return t.Commit() ? DcStatus::Ok : DcStatus::Io;
}

DcStatus DungeonCounterStore::VerifyAll_() const {
    std::uint32_t next = 0;
    DcStatus st = ReadNextSeq(db_, next);
    if (st != DcStatus::Ok) return st;
    if (SchemaVersion() < 2) return DcStatus::Ok;  // only reachable in the NO_V1_UPGRADE mutant
    std::string sql = std::string("SELECT ") + kRowCols + " FROM dungeon_entry_counters";
    Stmt s(db_, sql.c_str());
    if (!s.ok()) return DcStatus::Io;
    for (;;) {  // bounded by the table size; each step is one row
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) return DcStatus::Ok;
        if (rc != SQLITE_ROW) return DcStatus::Io;
        EntryCounterRow r;
        if (!ReadRow(s.s, r)) return DcStatus::Corrupt;
    }
}

DcStatus DungeonCounterStore::LoadNextSeq(std::uint32_t& next) const {
    if (!db_) return DcStatus::NotOpen;
    return ReadNextSeq(db_, next);
}

DcStatus DungeonCounterStore::AllocateSeq(std::uint32_t& seq) {
    if (!db_) return DcStatus::NotOpen;
    Txn t(db_);
    if (!t.began) return DcStatus::Io;
    std::uint32_t next = 0;
    DcStatus st = ReadNextSeq(db_, next);
    if (st != DcStatus::Ok) return st;
    if (next > kMaxInstanceSeq) return DcStatus::Exhausted;
    if ((st = WriteNextSeq(db_, next + 1)) != DcStatus::Ok) return st;
    if (!t.Commit()) return DcStatus::Io;
    seq = next;
    return DcStatus::Ok;
}

DcStatus DungeonCounterStore::SaveNextSeq(std::uint32_t next) {
    if (!db_) return DcStatus::NotOpen;
    if (!ValidSeqValue(next)) return DcStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return DcStatus::Io;
    std::uint32_t cur = 0;
    DcStatus st = ReadNextSeq(db_, cur);
    if (st != DcStatus::Ok) return st;
    if (next < cur) return DcStatus::NotMonotonic;  // never hand out a seq twice
    if (next == cur) return DcStatus::Ok;
    if ((st = WriteNextSeq(db_, next)) != DcStatus::Ok) return st;
    return t.Commit() ? DcStatus::Ok : DcStatus::Io;
}

DcStatus DungeonCounterStore::LoadCounter(const EntryCounterKey& k, EntryCounterRow& out, bool& found) const {
    found = false;
    if (!db_) return DcStatus::NotOpen;
    if (!ValidKey(k)) return DcStatus::InvalidInput;
    return ReadCounter(db_, k, out, found);
}

DcStatus DungeonCounterStore::LoadCharacter(std::uint64_t characterId, std::uint32_t dayIndex,
                                            std::vector<EntryCounterRow>& out) const {
    out.clear();
    if (!db_) return DcStatus::NotOpen;
    if (!ValidKey(EntryCounterKey{characterId, 1, 0, dayIndex})) return DcStatus::InvalidInput;
    std::string sql = std::string("SELECT ") + kRowCols +
                      " FROM dungeon_entry_counters WHERE character_id = ?1 AND day_index = ?2"
                      " ORDER BY template_map, difficulty LIMIT ?3";
    Stmt s(db_, sql.c_str());
    if (!s.ok()) return DcStatus::Io;
    sqlite3_bind_int64(s.s, 1, static_cast<sqlite3_int64>(characterId));
    sqlite3_bind_int64(s.s, 2, dayIndex);
    sqlite3_bind_int64(s.s, 3, static_cast<sqlite3_int64>(kMaxRowsPerCharacter) + 1);
    std::vector<EntryCounterRow> rows;
    for (;;) {
        int rc = sqlite3_step(s.s);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) return DcStatus::Io;
        if (rows.size() >= kMaxRowsPerCharacter) return DcStatus::TooManyRows;
        EntryCounterRow r;
        if (!ReadRow(s.s, r)) return DcStatus::Corrupt;
        rows.push_back(r);
    }
    out.swap(rows);
    return DcStatus::Ok;
}

DcStatus DungeonCounterStore::SaveCounter(const EntryCounterRow& r) {
    if (!db_) return DcStatus::NotOpen;
    if (!ValidRow(r)) return DcStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return DcStatus::Io;
    EntryCounterRow cur;
    bool found = false;
    DcStatus st = ReadCounter(db_, r.key, cur, found);
    if (st != DcStatus::Ok) return st;
    if (found && (r.entries < cur.entries || r.clears < cur.clears)) return DcStatus::NotMonotonic;
    if ((st = WriteCounter(db_, r)) != DcStatus::Ok) return st;
    return t.Commit() ? DcStatus::Ok : DcStatus::Io;
}

DcStatus DungeonCounterStore::Increment(const EntryCounterKey& k, std::uint32_t addEntries, std::uint32_t addClears,
                                        std::int64_t nowMs, EntryCounterRow& out) {
    if (!db_) return DcStatus::NotOpen;
    if (!ValidKey(k) || nowMs < 0) return DcStatus::InvalidInput;
    Txn t(db_);
    if (!t.began) return DcStatus::Io;
    EntryCounterRow cur;
    bool found = false;
    DcStatus st = ReadCounter(db_, k, cur, found);
    if (st != DcStatus::Ok) return st;
    if (!found) { cur = EntryCounterRow{}; cur.key = k; }
    std::uint64_t e = static_cast<std::uint64_t>(cur.entries) + addEntries;
    std::uint64_t c = static_cast<std::uint64_t>(cur.clears) + addClears;
    if (e > kMaxCounterValue || c > kMaxCounterValue) return DcStatus::CounterOverflow;
    if (c > e) return DcStatus::InvalidInput;
    EntryCounterRow next = cur;
    next.entries = static_cast<std::uint32_t>(e);
    next.clears = static_cast<std::uint32_t>(c);
    next.updatedMs = nowMs;
    if ((st = WriteCounter(db_, next)) != DcStatus::Ok) return st;
    if (!t.Commit()) return DcStatus::Io;
    out = next;
    return DcStatus::Ok;
}

DcStatus DungeonCounterStore::PurgeBefore(std::uint32_t beforeDay, std::size_t maxRows, std::size_t& deleted) {
    deleted = 0;
    if (!db_) return DcStatus::NotOpen;
    if (maxRows == 0 || maxRows > kMaxPurgeBatch || beforeDay > kMaxDayIndex + 1) return DcStatus::InvalidInput;
    Stmt s(db_, "DELETE FROM dungeon_entry_counters WHERE (character_id, template_map, difficulty, day_index) IN"
                " (SELECT character_id, template_map, difficulty, day_index FROM dungeon_entry_counters"
                "  WHERE day_index < ?1 ORDER BY day_index LIMIT ?2)");
    if (!s.ok()) return DcStatus::Io;
    sqlite3_bind_int64(s.s, 1, beforeDay);
    sqlite3_bind_int64(s.s, 2, static_cast<sqlite3_int64>(maxRows));
    if (sqlite3_step(s.s) != SQLITE_DONE) return DcStatus::Io;
    deleted = static_cast<std::size_t>(sqlite3_changes(db_));
    return DcStatus::Ok;
}

}  // namespace mmo::persistence::dungeon
