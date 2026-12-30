// lane dcount: DungeonCounterStore tests (round-trip, migration v0/v1 -> v2, idempotent upgrade, corrupt-row refusal,
// seq exhaustion / monotonic, overflow, bounded purge). argv[1] = scratch dir (created; DB files removed first).
#include "DungeonCounterStore.h"

#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

using namespace mmo::persistence::dungeon;
namespace fs = std::filesystem;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define EQ(a, b) CHECK((a) == (b))

static fs::path g_dir;
static std::string Fresh(const char* name) {
    fs::path p = g_dir / name;
    std::error_code ec;
    for (const char* suf : {"", "-wal", "-shm", "-journal"}) fs::remove(fs::path(p.string() + suf), ec);
    return p.string();
}
static bool Raw(const std::string& path, const char* sql) {
    sqlite3* db = nullptr;
    bool ok = sqlite3_open(path.c_str(), &db) == SQLITE_OK && sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
    if (!ok) std::printf("raw sql failed: %s\n", db ? sqlite3_errmsg(db) : "open");
    sqlite3_close(db);
    return ok;
}
// The store borrows a connection; in production it comes from OpenCapped (CappedOpen.h). Tests own a raw handle here
// (tests/ is outside the T-inv opener inventory) and attach the store to it. The handle outlives the attachment.
struct Store : DungeonCounterStore {
    sqlite3* h = nullptr;
    DcStatus Open(const std::string& path) {
        Close();
        if (sqlite3_open_v2(path.c_str(), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) !=
            SQLITE_OK) { sqlite3_close_v2(h); h = nullptr; return DcStatus::Io; }
        sqlite3_busy_timeout(h, 5000);
        return Attach(h);
    }
    void Close() { Detach(); sqlite3_close_v2(h); h = nullptr; }
    ~Store() { Close(); }
};
static long long RawInt(const std::string& path, const char* sql) {
    sqlite3* db = nullptr; sqlite3_stmt* s = nullptr; long long v = -999;
    if (sqlite3_open(path.c_str(), &db) == SQLITE_OK && sqlite3_prepare_v2(db, sql, -1, &s, nullptr) == SQLITE_OK &&
        sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s); sqlite3_close(db);
    return v;
}
static EntryCounterKey K(std::uint64_t c, std::uint32_t m, std::uint8_t d, std::uint32_t day) { return {c, m, d, day}; }

// The v1 schema exactly as a previous build would have left it.
static const char* kV1 =
    "CREATE TABLE characters(id INTEGER PRIMARY KEY, name TEXT);"  // unrelated pre-existing game table
    "INSERT INTO characters VALUES (7, 'keep');"
    "CREATE TABLE mmo_dungeon_counters_meta(k INTEGER PRIMARY KEY CHECK (k = 1),"
    " version INTEGER NOT NULL CHECK (version BETWEEN 1 AND 2));"
    "CREATE TABLE instance_counters(k INTEGER PRIMARY KEY CHECK (k = 1), next_seq INTEGER NOT NULL"
    " CHECK (typeof(next_seq) = 'integer' AND next_seq BETWEEN 1 AND 2147483648));"
    "INSERT INTO instance_counters VALUES (1, 42);"
    "INSERT INTO mmo_dungeon_counters_meta VALUES (1, 1);";

static void RoundTrip() {
    std::string p = Fresh("rt.db");
    {
        Store s;
        EQ(s.Open(p), DcStatus::Ok);
        EQ(s.SchemaVersion(), 2);
        std::uint32_t n = 0;
        EQ(s.LoadNextSeq(n), DcStatus::Ok); EQ(n, 1u);
        std::uint32_t a = 0, b = 0;
        EQ(s.AllocateSeq(a), DcStatus::Ok); EQ(s.AllocateSeq(b), DcStatus::Ok);
        EQ(a, 1u); EQ(b, 2u);
        EntryCounterRow r{K(5, 100, 1, 20000), 2, 1, 1234};
        EQ(s.SaveCounter(r), DcStatus::Ok);
        EntryCounterRow o;
        EQ(s.Increment(K(5, 100, 3, 20000), 1, 0, 99, o), DcStatus::Ok);
        EQ(s.Increment(K(5, 100, 3, 20000), 0, 1, 100, o), DcStatus::Ok);
        EQ(o.entries, 1u); EQ(o.clears, 1u); EQ(o.updatedMs, 100);
        EQ(s.Increment(K(5, 200, 0, 20001), 1, 0, 5, o), DcStatus::Ok);  // other day
    }
    Store s;  // reopen: everything survived
    EQ(s.Open(p), DcStatus::Ok);
    std::uint32_t n = 0;
    EQ(s.LoadNextSeq(n), DcStatus::Ok); EQ(n, 3u);
    EntryCounterRow o; bool found = false;
    EQ(s.LoadCounter(K(5, 100, 1, 20000), o, found), DcStatus::Ok);
    CHECK(found); EQ(o.entries, 2u); EQ(o.clears, 1u); EQ(o.updatedMs, 1234);
    std::vector<EntryCounterRow> rows;
    EQ(s.LoadCharacter(5, 20000, rows), DcStatus::Ok);
    EQ(rows.size(), 2u);
    if (rows.size() == 2) { EQ(rows[0].key.difficulty, 1); EQ(rows[1].key.difficulty, 3); EQ(rows[1].clears, 1u); }
    EQ(s.LoadCounter(K(6, 100, 1, 20000), o, found), DcStatus::Ok); CHECK(!found);
    // Monotonic save and input validation; refused writes leave the row unchanged.
    EQ(s.SaveCounter(EntryCounterRow{K(5, 100, 1, 20000), 1, 1, 9}), DcStatus::NotMonotonic);
    EQ(s.SaveCounter(EntryCounterRow{K(5, 100, 1, 20000), 2, 3, 9}), DcStatus::InvalidInput);
    EQ(s.SaveCounter(EntryCounterRow{K(5, 0, 1, 20000), 2, 0, 9}), DcStatus::InvalidInput);
    EQ(s.SaveCounter(EntryCounterRow{K(5, 1, 4, 20000), 2, 0, 9}), DcStatus::InvalidInput);
    EQ(s.SaveCounter(EntryCounterRow{K(0, 1, 0, 20000), 2, 0, 9}), DcStatus::InvalidInput);
    EQ(s.LoadCounter(K(5, 100, 1, 20000), o, found), DcStatus::Ok); EQ(o.entries, 2u); EQ(o.updatedMs, 1234);
    // Overflow never wraps.
    EQ(s.SaveCounter(EntryCounterRow{K(8, 1, 0, 1), kMaxCounterValue, 0, 0}), DcStatus::Ok);
    EQ(s.Increment(K(8, 1, 0, 1), 1, 0, 1, o), DcStatus::CounterOverflow);
    EQ(s.Increment(K(8, 1, 0, 2), 0, 1, 1, o), DcStatus::InvalidInput);  // clears > entries
    EQ(s.LoadCounter(K(8, 1, 0, 2), o, found), DcStatus::Ok); CHECK(!found);
    EQ(s.LoadCounter(K(8, 1, 0, 1), o, found), DcStatus::Ok); EQ(o.entries, kMaxCounterValue);
}

static void SeqRules() {
    std::string p = Fresh("seq.db");
    Store s;
    EQ(s.Open(p), DcStatus::Ok);
    EQ(s.SaveNextSeq(10), DcStatus::Ok);
    EQ(s.SaveNextSeq(9), DcStatus::NotMonotonic);
    EQ(s.SaveNextSeq(0), DcStatus::InvalidInput);
    EQ(s.SaveNextSeq(kMaxInstanceSeq), DcStatus::Ok);
    std::uint32_t a = 0;
    EQ(s.AllocateSeq(a), DcStatus::Ok); EQ(a, kMaxInstanceSeq);
    EQ(s.AllocateSeq(a), DcStatus::Exhausted);
    EQ(s.AllocateSeq(a), DcStatus::Exhausted);
    std::uint32_t n = 0;
    EQ(s.LoadNextSeq(n), DcStatus::Ok); EQ(n, kMaxInstanceSeq + 1u);
    s.Close();
    EQ(s.AllocateSeq(a), DcStatus::NotOpen);
}

static void MigrationAndIdempotent() {
    // v0: pre-existing game DB without our tables -> v2 in one step, unrelated data intact.
    std::string p0 = Fresh("v0.db");
    CHECK(Raw(p0, "CREATE TABLE characters(id INTEGER PRIMARY KEY); INSERT INTO characters VALUES (1);"));
    {
        Store s;
        EQ(s.Open(p0), DcStatus::Ok); EQ(s.SchemaVersion(), 2);
    }
    EQ(RawInt(p0, "SELECT count(*) FROM characters"), 1);
    EQ(RawInt(p0, "SELECT version FROM mmo_dungeon_counters_meta"), 2);

    // v1 -> v2 keeps next_seq and adds the entry table.
    std::string p1 = Fresh("v1.db");
    CHECK(Raw(p1, kV1));
    {
        Store s;
        EQ(s.Open(p1), DcStatus::Ok);
        EQ(s.SchemaVersion(), 2);
        std::uint32_t n = 0;
        EQ(s.LoadNextSeq(n), DcStatus::Ok); EQ(n, 42u);
        EntryCounterRow o;
        EQ(s.Increment(K(7, 3, 0, 9), 1, 0, 1, o), DcStatus::Ok);
    }
    EQ(RawInt(p1, "SELECT count(*) FROM characters"), 1);
    EQ(RawInt(p1, "SELECT entries FROM dungeon_entry_counters"), 1);

    // Idempotent: repeated Open changes nothing (schema text + data_version + rows stable).
    long long before = RawInt(p1, "SELECT count(*) FROM sqlite_master");
    for (int i = 0; i < 3; ++i) {
        Store s;
        EQ(s.Open(p1), DcStatus::Ok); EQ(s.SchemaVersion(), 2);
    }
    EQ(RawInt(p1, "SELECT count(*) FROM sqlite_master"), before);
    EQ(RawInt(p1, "SELECT next_seq FROM instance_counters"), 42);
    EQ(RawInt(p1, "SELECT count(*) FROM dungeon_entry_counters"), 1);

    // Newer marker -> SchemaTooNew, nothing touched.
    std::string pn = Fresh("newer.db");
    CHECK(Raw(pn, kV1));
    CHECK(Raw(pn, "PRAGMA ignore_check_constraints = 1; UPDATE mmo_dungeon_counters_meta SET version = 3;"));
    { Store s; EQ(s.Open(pn), DcStatus::SchemaTooNew); CHECK(!s.IsOpen()); }
    EQ(RawInt(pn, "SELECT count(*) FROM sqlite_master WHERE name = 'dungeon_entry_counters'"), 0);

    // Marker/table disagreement -> Corrupt.
    std::string pm = Fresh("mismatch.db");
    CHECK(Raw(pm, "CREATE TABLE instance_counters(k INTEGER PRIMARY KEY, next_seq INTEGER);"));
    { Store s; EQ(s.Open(pm), DcStatus::Corrupt); }
}

static void CorruptRows() {
    struct Case { const char* name; const char* sql; };
    const Case cases[] = {
        {"seq_zero", "UPDATE instance_counters SET next_seq = 0"},
        {"seq_text", "UPDATE instance_counters SET next_seq = 'abc'"},
        {"seq_big", "UPDATE instance_counters SET next_seq = 2147483649"},
        {"seq_missing", "DELETE FROM instance_counters"},
        {"clears_gt_entries", "INSERT INTO dungeon_entry_counters VALUES (1, 1, 0, 1, 1, 2, 0)"},
        {"bad_difficulty", "INSERT INTO dungeon_entry_counters VALUES (1, 1, 4, 1, 1, 0, 0)"},
        {"bad_map", "INSERT INTO dungeon_entry_counters VALUES (1, 70000, 0, 1, 1, 0, 0)"},
        {"neg_entries", "INSERT INTO dungeon_entry_counters VALUES (1, 1, 0, 1, -1, 0, 0)"},
        {"big_entries", "INSERT INTO dungeon_entry_counters VALUES (1, 1, 0, 1, 70000, 0, 0)"},
        {"real_entries", "INSERT INTO dungeon_entry_counters VALUES (1, 1, 0, 1, 1.5, 0, 0)"},
        {"neg_time", "INSERT INTO dungeon_entry_counters VALUES (1, 1, 0, 1, 1, 0, -5)"},
        {"zero_char", "INSERT INTO dungeon_entry_counters VALUES (0, 1, 0, 1, 1, 0, 0)"},
    };
    for (const Case& c : cases) {
        std::string p = Fresh((std::string("corrupt_") + c.name + ".db").c_str());
        { Store s; EQ(s.Open(p), DcStatus::Ok); }
        std::string sql = std::string("PRAGMA ignore_check_constraints = 1; ") + c.sql + ";";
        CHECK(Raw(p, sql.c_str()));
        Store s;
        DcStatus st = s.Open(p);
        if (st != DcStatus::Corrupt) std::printf("case %s -> %s\n", c.name, DcStatusText(st));
        EQ(st, DcStatus::Corrupt);
        CHECK(!s.IsOpen());
    }
    // A row corrupted after Open is refused by the per-row loaders too.
    std::string p = Fresh("corrupt_late.db");
    Store s;
    EQ(s.Open(p), DcStatus::Ok);
    EntryCounterRow o;
    EQ(s.Increment(K(3, 1, 0, 1), 1, 0, 0, o), DcStatus::Ok);
    CHECK(Raw(p, "PRAGMA ignore_check_constraints = 1; UPDATE dungeon_entry_counters SET clears = 9;"));
    bool found = true;
    EQ(s.LoadCounter(K(3, 1, 0, 1), o, found), DcStatus::Corrupt);
    std::vector<EntryCounterRow> rows;
    EQ(s.LoadCharacter(3, 1, rows), DcStatus::Corrupt); CHECK(rows.empty());
    EQ(s.Increment(K(3, 1, 0, 1), 1, 0, 0, o), DcStatus::Corrupt);
}

static void Purge() {
    std::string p = Fresh("purge.db");
    Store s;
    EQ(s.Open(p), DcStatus::Ok);
    EntryCounterRow o;
    for (std::uint32_t c = 1; c <= 7; ++c) EQ(s.Increment(K(c, 1, 0, 10), 1, 0, 0, o), DcStatus::Ok);
    EQ(s.Increment(K(1, 1, 0, 11), 1, 0, 0, o), DcStatus::Ok);
    std::size_t d = 0;
    EQ(s.PurgeBefore(11, 0, d), DcStatus::InvalidInput);
    EQ(s.PurgeBefore(11, kMaxPurgeBatch + 1, d), DcStatus::InvalidInput);
    EQ(s.PurgeBefore(11, 5, d), DcStatus::Ok); EQ(d, 5u);
    EQ(s.PurgeBefore(11, 5, d), DcStatus::Ok); EQ(d, 2u);
    EQ(s.PurgeBefore(11, 5, d), DcStatus::Ok); EQ(d, 0u);
    bool found = false;
    EQ(s.LoadCounter(K(1, 1, 0, 11), o, found), DcStatus::Ok); CHECK(found);
}


static void Borrowed() {
    std::string p = Fresh("borrow.db");
    { DungeonCounterStore s; EQ(s.Attach(nullptr), DcStatus::InvalidInput); CHECK(!s.IsOpen()); }
    sqlite3* h = nullptr;
    CHECK(sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK);
    {
        DungeonCounterStore s;
        EQ(s.Attach(h), DcStatus::Ok);
        std::uint32_t a = 0; EQ(s.AllocateSeq(a), DcStatus::Ok);
        s.Detach(); CHECK(!s.IsOpen());
    }  // store destroyed: the borrowed handle must still be open and usable
    sqlite3_stmt* st = nullptr; long long v = -1;
    if (sqlite3_prepare_v2(h, "SELECT next_seq FROM instance_counters", -1, &st, nullptr) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    EQ(v, 2);
    EQ(sqlite3_close(h), SQLITE_OK);
}

int main(int argc, char** argv) {
    g_dir = argc > 1 ? fs::path(argv[1]) : fs::path("dungeon_counter_store_db");
    std::error_code ec;
    fs::create_directories(g_dir, ec);
    RoundTrip();
    SeqRules();
    MigrationAndIdempotent();
    CorruptRows();
    Purge();
    Borrowed();
    std::printf("dungeon_counter_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
