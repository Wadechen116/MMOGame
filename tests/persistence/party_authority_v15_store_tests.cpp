// SQLite v15 PartyAuthority DAL tests (R5.1): differential vs PartyAuthorityV15Model, acceptance scenarios, faults,
// lock order, migration v14 -> v15, lease epoch / expiry bounds. Usage: party_authority_v15_store_tests <scratch dir>
#include "PartyAuthorityStore.h"
#include "SqliteGameStore.h"
#include "CharacterLeaseRules.h"
#include "RegistryStore.h"

#include <algorithm>
#include <climits>
#include <fstream>
#include <sstream>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace mmo;
using namespace mmo::store;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#include "party_authority_v15_acceptance_cases.h"
#include "party_authority_v15_leader_grace_cases.h"
#include "sqlite3.h"

static int64_t Scalar(sqlite3* h, const std::string& sql)
{
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) return INT64_MIN;
    const int64_t v = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : INT64_MIN;
    sqlite3_finalize(s);
    return v;
}
static bool Exec(sqlite3* h, const std::string& sql)
{
    char* err = nullptr;
    const bool ok = sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &err) == SQLITE_OK;
    if (!ok) { std::printf("  sql error: %s in %s\n", err ? err : "?", sql.substr(0, 160).c_str()); sqlite3_free(err); }
    return ok;
}
static void Clean(const std::string& path) { for (const char* s : {"", "-wal", "-shm"}) std::remove((path + s).c_str()); }

static int64_t g_faultHits = 0;  // non-transactional: survives the rollback of the faulted op

struct World {
    std::string path;
    std::unique_ptr<persist::Database> db;  // the store's connection; also used for the fixture SQL
    std::unique_ptr<PartyAuthorityStore> s;
    std::unique_ptr<persist::SqliteGameStore> game;  // the real GameStore on the same file (own connection)
    std::unique_ptr<persist::Database> regDb;        // the real Registry's connection
    std::unique_ptr<RegistryStore> reg;
};
static std::string Dump(sqlite3* h, const std::string& table);
static std::string ReadFile(const std::string& p);

static void RunCases(const std::string& dir)
{
    // one database file per world (several worlds can be alive at once, e.g. the G1 pairs)
    std::vector<std::unique_ptr<World>> worlds;
    std::vector<std::string> paths;
    sqlite3* h = nullptr;
    World* cur = nullptr;
    pa15::Hooks hk;
    hk.fresh = [&]() -> IPartyAuthorityV15* {
        if (worlds.size() >= 8) {  // keep the newest worlds only (no test holds more than 2 at once)
            worlds.erase(worlds.begin());
        }
        const std::string path = dir + "/party_authority_v15_" + std::to_string(paths.size()) + ".db";
        paths.push_back(path);
        Clean(path);
        auto db = persist::Database::Open(path);
        if (!db.ok()) { std::printf("FAIL: open\n"); std::abort(); }
        auto w = std::make_unique<World>();
        w->path = path;
        w->db = std::move(db.value());
        CHECK(w->db->SchemaVersion() == 15);
        h = w->db->Handle();
        CHECK(sqlite3_create_function(h, "v15_hit", 0, SQLITE_UTF8, nullptr,
                                      [](sqlite3_context* cx, int, sqlite3_value**) { ++g_faultHits; sqlite3_result_null(cx); },
                                      nullptr, nullptr) == SQLITE_OK);
        CHECK(Exec(h, "INSERT INTO accounts(id, username, password_hash) VALUES(1, 'v15', 'x')"));
        w->s = std::make_unique<PartyAuthorityStore>(*w->db, mmo::persist::kRawHandleForTest, partyauth::Config{});
        worlds.push_back(std::move(w));
        cur = worlds.back().get();
        return worlds.back()->s.get();
    };
    hk.select = [&](IPartyAuthorityV15* st) {
        for (auto& w : worlds) if (static_cast<IPartyAuthorityV15*>(w->s.get()) == st) { h = w->db->Handle(); cur = w.get(); }
    };
    hk.game = [&]() -> persist::IGameStore* {
        if (!cur) return nullptr;
        if (!cur->game) {
            auto g = persist::SqliteGameStore::OpenUncappedForTest(cur->path, 1000);
            if (!g.ok()) { std::printf("FAIL: game store open\n"); return nullptr; }
            cur->game = std::move(g.value());
        }
        return cur->game.get();
    };
    hk.registry = [&]() -> registry::RegistryEngine* {
        if (!cur) return nullptr;
        if (!cur->reg) {
            auto d = persist::Database::Open(cur->path);
            if (!d.ok()) return nullptr;
            cur->regDb = std::move(d.value());
            cur->reg = std::make_unique<RegistryStore>(*cur->regDb, mmo::persist::kRawHandleForTest);
        }
        return cur->reg.get();
    };
    hk.nowSql = "SELECT CAST(unixepoch('subsec') * 1000 AS INTEGER)";
    hk.dump = [&](const std::string& t) { return Dump(h, t); };
    // migration worlds: an own file per call; the fixture connection is the Database at that version
    hk.freshAt = [&](int version) {
        if (worlds.size() >= 8) worlds.erase(worlds.begin());
        const std::string path = dir + "/party_authority_v15_" + std::to_string(paths.size()) + ".db";
        paths.push_back(path);
        Clean(path);
        auto db = persist::Database::OpenAtVersionForTest(path, version);
        if (!db.ok()) return false;
        auto w = std::make_unique<World>();
        w->path = path;
        w->db = std::move(db.value());
        h = w->db->Handle();
        worlds.push_back(std::move(w));
        cur = worlds.back().get();
        return true;
    };
    hk.openV15 = [&]() -> IPartyAuthorityV15* {
        if (!cur) return nullptr;
        cur->s.reset();
        cur->db.reset();
        auto db = persist::Database::OpenAtVersionForTest(cur->path, 15);
        if (!db.ok()) return nullptr;
        cur->db = std::move(db.value());
        h = cur->db->Handle();
        CHECK(sqlite3_create_function(h, "v15_hit", 0, SQLITE_UTF8, nullptr,
                                      [](sqlite3_context* cx, int, sqlite3_value**) { ++g_faultHits; sqlite3_result_null(cx); },
                                      nullptr, nullptr) == SQLITE_OK);
        cur->s = std::make_unique<PartyAuthorityStore>(*cur->db, mmo::persist::kRawHandleForTest, partyauth::Config{});
        return cur->s.get();
    };
    hk.schemaVersion = [&]() -> int64_t { return Scalar(h, "PRAGMA user_version"); };
    hk.exec = [&](const std::string& sql) { return Exec(h, sql); };
    hk.scalar = [&](const std::string& sql) { return Scalar(h, sql); };
    hk.blobPrefix = "X'";
    hk.blobSuffix = "'";
    hk.failWrite = [&](const std::string& t, bool on) {
        bool ok = true;
        for (const char* ev : { "INSERT", "UPDATE", "DELETE" }) {
            const std::string n = "v15_fail_" + t + "_" + ev;
            ok = ok && (on ? Exec(h, "CREATE TRIGGER IF NOT EXISTS " + n + " BEFORE " + ev + " ON " + t +
                                         " BEGIN SELECT RAISE(ABORT, 'v15 fixture'); END")
                           : Exec(h, "DROP TRIGGER IF EXISTS " + n));
        }
        return ok;
    };
    hk.silentWrite = [&](const std::string& t, const std::string& ev, bool on) {
        const std::string n = "v15_skip_" + t + "_" + ev;
        return on ? Exec(h, "CREATE TRIGGER " + n + " BEFORE " + ev + " ON " + t + " BEGIN SELECT v15_hit(); SELECT RAISE(IGNORE); END")
                  : Exec(h, "DROP TRIGGER " + n);
    };
    hk.faultHits = [] { return g_faultHits; };
    hk.silentWhere = [&](const std::string& t, const std::string& ev, const std::string& when, bool on) {
        const std::string n = "v15_skipw_" + t + "_" + ev;
        return on ? Exec(h, "CREATE TRIGGER " + n + " BEFORE " + ev + " ON " + t + (when.empty() ? "" : " WHEN " + when) +
                                " BEGIN SELECT v15_hit(); SELECT RAISE(IGNORE); END")
                  : Exec(h, "DROP TRIGGER " + n);
    };
    pa15::RunAll(hk, 1100);  // 3 seeds x 1100 = 3300 differential ops
    pa15::RunAcceptance(hk);
    pa15::RunLeaderGrace(hk, 400);  // R-39 Phase 0 leader-grace policy: scenarios, 4 seeds x 400, 3 mutants
    worlds.clear();
    for (const std::string& p : paths) Clean(p);
}

// Lease epoch at MAX / MAX-1 and checked expiry arithmetic on the real GameStore writers (W1 sites).
static void RunLeaseBounds(const std::string& dir)
{
    int64_t out = 0;
    CHECK(!persist::lease::AddMs(INT64_MAX, 1, out));
    CHECK(!persist::lease::AddMs(INT64_MAX - 29999, 30000, out));
    CHECK(persist::lease::AddMs(INT64_MAX - 30000, 30000, out) && out == INT64_MAX);
    for (uint64_t ep : { persist::lease::kMaxEpoch - 1, persist::lease::kMaxEpoch }) {
        const std::string path = dir + "/v15_lease_bounds.db";
        Clean(path);
        auto st = persist::SqliteGameStore::OpenUncappedForTest(path, 1000);
        CHECK(st.ok());
        if (!st.ok()) continue;
        auto& g = *st.value();
        auto acc = g.CreateAccount("bound", "pw-pw-pw-1");
        CHECK(acc.ok());
        auto ch = g.CreateCharacter(acc.value(), "boundc", 0);
        CHECK(ch.ok());
        const NodeIdentity o1{ 1, 11 }, o2{ 2, 21 };
        auto l = g.AcquireCharacterLease(ch.value(), o1, 1000);
        CHECK(l.ok());
        sqlite3* raw = nullptr;
        CHECK(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
        CHECK(Exec(raw, "UPDATE character_leases SET epoch = " + std::to_string(int64_t(ep)) + ", expires_db_ms = 1,"
                        " party_epoch = " + std::to_string(int64_t(ep)) + " WHERE character_id = " + std::to_string(ch.value())));
        auto t = g.AcquireCharacterLease(ch.value(), o2, 1000);  // expired -> Takeover needs epoch + 1
        if (ep == persist::lease::kMaxEpoch) {
            CHECK(!t.ok());
            CHECK(Scalar(raw, "SELECT epoch FROM character_leases") == int64_t(ep));
            CHECK(Scalar(raw, "SELECT party_end_db_ms FROM character_leases") == 0);  // no write at all
        } else {
            CHECK(t.ok() && t.value().epoch == ep + 1);
            CHECK(Scalar(raw, "SELECT party_end_db_ms FROM character_leases") == 1);  // W1 = MIN(expires, now)
        }
        sqlite3_close(raw);
        st.value().reset();
        Clean(path);
    }
}

// Full dump of a table (every column as text, ordered by rowid) for exact unchanged-state comparisons.
static std::string Dump(sqlite3* h, const std::string& table)
{
    sqlite3_stmt* st = nullptr;
    std::string out;
    if (sqlite3_prepare_v2(h, ("SELECT * FROM " + table + " ORDER BY 1, 2").c_str(), -1, &st, nullptr) != SQLITE_OK) return "ERR";
    while (sqlite3_step(st) == SQLITE_ROW) {
        for (int i = 0; i < sqlite3_column_count(st); ++i) {
            const unsigned char* t = sqlite3_column_text(st, i);
            out += std::string(sqlite3_column_type(st, i) == SQLITE_NULL ? "NULL" : reinterpret_cast<const char*>(t)) + "|";
        }
        out += "\n";
    }
    sqlite3_finalize(st);
    return out;
}

// v14 -> v15 migration (M) on a populated database: parties, invites, receipts, counters, u64 bit patterns, the
// claimed_db_ms bounds (exact INTEGER, typeof checked: REAL would be clamped by sqlite3_column_int64), one durable M
// surviving a reopen; and a late migration failure rolls everything back (version stays 14, state unchanged).
static void SeedV14(sqlite3* h)
{
    CHECK(Exec(h, "INSERT INTO accounts(id, username, password_hash) VALUES(1, 'm', 'x');"
                  "INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'a', 0), (2, 1, 'b', 0), (3, 1, 'c', 0),"
                  " (4, 1, 'd', 0), (5, 1, 'e', 0);"));
    CHECK(Exec(h, pa15::V14PopulatedSql()));
    pa15::Hooks bh;
    bh.blobPrefix = "X'";
    bh.blobSuffix = "'";
    CHECK(Exec(h, pa15::V14ClaimedTicketsSql(bh)));
}
static void RunMigration(const std::string& dir)
{
    const std::string path = dir + "/v15_migrate.db";
    Clean(path);
    {
        auto db = persist::Database::OpenAtVersionForTest(path, 14);
        CHECK(db.ok() && db.value()->SchemaVersion() == 14);
        if (db.ok()) SeedV14(db.value()->Handle());
    }
    int64_t M = 0;
    {
        auto db = persist::Database::OpenAtVersionForTest(path, 15);
        CHECK(db.ok() && db.value()->SchemaVersion() == 15);
        if (!db.ok()) return;
        sqlite3* h = db.value()->Handle();
        M = pa15::CheckMigratedPopulated([h](const std::string& q) { return Scalar(h, q); });
        for (int i = 0; i < 4; ++i) {
            const std::string w = " FROM transfer_tickets WHERE op_id = " + std::to_string(i + 1);
            CHECK(Scalar(h, "SELECT typeof(finalize_by_db_ms) = 'integer'" + w) == 1);
            const int64_t fb = Scalar(h, "SELECT finalize_by_db_ms" + w);
            if (fb != pa15::ExpectedFinalizeBy(pa15::kClaimBounds[i]))
                std::printf("  migration finalize_by bound %d: got %lld\n", i, (long long)fb);
            CHECK(fb == pa15::ExpectedFinalizeBy(pa15::kClaimBounds[i]));
        }
    }
    {
        auto db = persist::Database::Open(path);  // reopen: no second migration, same M
        CHECK(db.ok() && db.value()->SchemaVersion() == 15);
        if (db.ok())
            CHECK(Scalar(db.value()->Handle(), "SELECT MIN(offline_since_db_ms) FROM party_auth_presence WHERE state = 3") == M &&
                  Scalar(db.value()->Handle(), "SELECT MAX(offline_since_db_ms) FROM party_auth_presence WHERE state = 3") == M);
    }
    Clean(path);
    // late failure: an object named like the ticket rebuild target exists, so the migration fails after the presence
    // copy (party_auth_presence_v15 is created first) -> nothing may survive.
    {
        auto db = persist::Database::OpenAtVersionForTest(path, 14);
        CHECK(db.ok());
        if (!db.ok()) return;
        sqlite3* h = db.value()->Handle();
        SeedV14(h);
        CHECK(Exec(h, "CREATE TABLE transfer_tickets_v15(x INTEGER)"));
    }
    std::vector<std::string> before;
    {
        sqlite3* h = nullptr;
        CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
        for (const char* t : pa15::kPaTables) before.push_back(Dump(h, t));
        sqlite3_close(h);
    }
    {
        auto db = persist::Database::OpenAtVersionForTest(path, 15);
        CHECK(!db.ok());
    }
    {
        sqlite3* h = nullptr;
        CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
        CHECK(Scalar(h, "PRAGMA user_version") == 14);
        bool same = true;
        for (std::size_t i = 0; i < before.size(); ++i) same = same && Dump(h, pa15::kPaTables[i]) == before[i];
        CHECK(same);
        CHECK(Scalar(h, "SELECT COUNT(*) FROM sqlite_master WHERE name = 'party_auth_presence_v15'") == 0);
        sqlite3_close(h);
    }
    Clean(path);
}

// Registry RevokeBoot (the real RegistryStore through SetPolicy(disable)): W1 on every lease of the retired boot with
// an exact row count. Selective silent skip of ONE of two matching leases -> Io and a FULL rollback (registry,
// policy, regions, ready proofs, leases unchanged). Controls: no skip -> Ok with both markers; empty matching set -> Ok.
static void RunRegistryRevokeSilentZero(const std::string& dir)
{
    const std::string path = dir + "/v15_registry_revoke.db";
    for (int mode = 0; mode < 3; ++mode) {  // 0 selective skip, 1 no fault, 2 empty set
        Clean(path);
        auto db = persist::Database::Open(path);
        CHECK(db.ok());
        if (!db.ok()) return;
        sqlite3* h = db.value()->Handle();
        const std::string boot = mode == 2 ? "12" : "11";  // mode 2: the leases belong to another boot
        CHECK(Exec(h, "INSERT INTO accounts(id, username, password_hash) VALUES(1, 'r', 'x');"
                      "INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'r1', 0), (2, 1, 'r2', 0), (3, 1, 'r3', 0);"
                      "INSERT INTO registry_nodes(node_id, active_boot, registration_epoch, role) VALUES(1, 11, 1, 3);"
                      "INSERT INTO registry_node_policy(node_id, authorized_role, enabled) VALUES(1, 3, 1);"
                      "INSERT INTO world_regions(world_id, map_id, region_id, owner_node, owner_boot, epoch, lease_expires_ms)"
                      " VALUES(1, 1, 1, 1, 11, 1, 9000000000000);"
                      "INSERT INTO region_ready_proof(world_id, map_id, region_id, owner_node, owner_boot, owner_epoch,"
                      " registration_epoch, replayed_through, expires_db_ms) VALUES(1, 1, 1, 1, 11, 1, 1, 0, 9000000000000);"
                      "INSERT INTO character_leases(character_id, owner_node, owner_boot, epoch, expires_db_ms, party_epoch,"
                      " party_end_db_ms) VALUES(1, 1, " + boot + ", 5, 9000000000000, 5, 0), (2, 1, " + boot + ", 7, 9000000000000, 7, 0),"
                      " (3, 1, 13, 9, 9000000000000, 9, 0);"));  // SQL-02: a third, NON-matching lease (other boot)
        const std::string third = Dump(h, "character_leases WHERE character_id = 3");
        if (mode == 0)
            CHECK(Exec(h, "CREATE TRIGGER v15_skip_one BEFORE UPDATE ON character_leases WHEN OLD.character_id = 2"
                          " BEGIN SELECT RAISE(IGNORE); END"));
        const char* tables[] = { "registry_nodes", "registry_node_policy", "world_regions", "region_ready_proof", "character_leases" };
        std::vector<std::string> before;
        for (const char* t : tables) before.push_back(Dump(h, t));
        {
            store::RegistryStore R(*db.value(), mmo::persist::kRawHandleForTest);
            const auto r = R.SetPolicy(1, services::ControlRole::Map, false);
            if (mode == 0) {
                CHECK(r == WErr::Io);
                for (std::size_t i = 0; i < 5; ++i) {
                    const bool same = Dump(h, tables[i]) == before[i];
                    if (!same) std::printf("  registry revoke rollback: %s changed\n", tables[i]);
                    CHECK(same);
                }
            } else if (mode == 1) {
                CHECK(r == WErr::Ok);
                CHECK(Scalar(h, "SELECT COUNT(*) FROM character_leases WHERE expires_db_ms = 0 AND party_end_db_ms > 0") == 2);
                CHECK(Scalar(h, "SELECT COUNT(*) FROM character_leases WHERE character_id IN (1, 2) AND expires_db_ms = 0"
                                " AND party_end_db_ms > 0") == 2);
                CHECK(Dump(h, "character_leases WHERE character_id = 3") == third);  // non-matching row untouched
            } else {
                CHECK(r == WErr::Ok);  // empty matching set: success, the other boot's leases untouched
                CHECK(Dump(h, "character_leases") == before[4]);
            }
        }
        db.value().reset();
        Clean(path);
    }
}

// Static lock-order check (source order): in every composite's lock routine of the v15 engine, the lock helper calls
// appear with non-decreasing levels L1 LockNode < L2 LockCharacter < L3 LockLease < L4 LockTickets < L6 LockCounters,
// and nothing locks after L6. Complements the runtime trace (party_authority_v15_cases.h LockOrder). Also checks the
// PG primitives: N-X (characters FOR SHARE by default) and no counters lock in the PgTx constructor.
// M17 (new-binary half): a database whose version is newer than this build (16) is refused without any change.
static void RunFutureVersionRefusal(const std::string& dir)
{
    const std::string path = dir + "/v15_future.db";
    Clean(path);
    { auto db = persist::Database::Open(path); CHECK(db.ok() && db.value()->SchemaVersion() == 15); }
    sqlite3* h = nullptr;
    CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
    CHECK(Exec(h, "PRAGMA user_version = 16"));
    const std::string before = Dump(h, "party_auth_presence") + Dump(h, "transfer_tickets");
    sqlite3_close(h);
    auto db = persist::Database::Open(path);
    const bool refused = !db.ok();
    db = persist::Database::Open(path);  // twice: still refused
    CHECK(refused && !db.ok());
    h = nullptr;
    CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
    const bool same = Scalar(h, "PRAGMA user_version") == 16 && Dump(h, "party_auth_presence") + Dump(h, "transfer_tickets") == before;
    CHECK(same);
    sqlite3_close(h);
    Clean(path);
    if (refused && same) std::printf("  PASS sqlite future version 16 refused, unchanged\n");
}

// Hooks bound to one raw handle (scalar / exec / dump), for the oracle helpers of the acceptance header.
static pa15::Hooks RawHooks(sqlite3*& h)
{
    pa15::Hooks k;
    k.exec = [&h](const std::string& sql) { return Exec(h, sql); };
    k.scalar = [&h](const std::string& sql) { return Scalar(h, sql); };
    k.dump = [&h](const std::string& t) { return Dump(h, t); };
    k.blobPrefix = "X'";
    k.blobSuffix = "'";
    return k;
}

// M01 (non-structural part on SQLite): fresh 0 and supported 13 -> Open -> 15, reopened twice; no party rows appear,
// a row written after the first open survives both reopens (no rerun / reset of the migration).
static void RunM01(const std::string& dir)
{
    pa15::Case("M01 (sqlite, non-structural)", "fresh 0 and 13 -> 15, reopen twice: no rows invented, no rerun/reset", [&] {
        for (int v : { 0, 13 }) {
            const std::string path = dir + "/v15_m01.db";
            Clean(path);
            { auto db = persist::Database::OpenAtVersionForTest(path, v); CHECK(db.ok() && db.value()->SchemaVersion() == v); }
            for (int open = 0; open < 3; ++open) {
                auto db = persist::Database::OpenAtVersionForTest(path, 15);
                CHECK(db.ok() && db.value()->SchemaVersion() == 15);
                if (!db.ok()) break;
                sqlite3* h = db.value()->Handle();
                for (const char* t : { "party_auth_parties", "party_auth_members", "party_auth_invites", "party_auth_sessions",
                                       "party_auth_requests", "transfer_tickets", "character_leases" })
                    CHECK(Scalar(h, std::string("SELECT COUNT(*) FROM ") + t) == 0);
                CHECK(Scalar(h, "SELECT next_party_id + next_invite_id + next_epoch FROM party_auth_counters") == 3);
                if (open == 0)
                    CHECK(Exec(h, "INSERT INTO party_auth_presence(character_id, state, node, boot, lease_epoch, session_gen,"
                                  " presence_seq, offline_since_db_ms, logout_intent) VALUES(9, 0, 0, 0, 0, 1, 1, 0, 0)"));
                CHECK(Scalar(h, "SELECT COUNT(*) FROM party_auth_presence") == 1);
            }
            Clean(path);
        }
    });
}

// M16: late migration failure on the SAME owned handle (Database::Migrate) with an authorizer fault: (1) after the
// presence copy (the pending_election UPDATE is denied), (2) after the ticket copy (the last ticket index is denied).
// The helper refuses, version stays 14, every old table and row is intact, no half-built table remains; then the
// fault is removed and the retry migrates once; a reopen keeps 15 and M.
static int g_denyPoint = 0;
static int DenyAt(void*, int action, const char* a1, const char* a2, const char*, const char*)
{
    if (g_denyPoint == 1 && action == SQLITE_UPDATE && a1 && a2 && std::string(a1) == "party_auth_parties" && std::string(a2) == "pending_election")
        return SQLITE_DENY;
    if (g_denyPoint == 2 && action == SQLITE_CREATE_INDEX && a1 && std::string(a1) == "ix_transfer_tickets_character") return SQLITE_DENY;
    return SQLITE_OK;
}
// The fault is installed on every NEW connection (sqlite3_auto_extension), so the PUBLIC Database::Open runs the
// migration under it; it is removed again before the retry.
static int AutoDeny(sqlite3* db, const char**, const struct sqlite3_api_routines*)
{
    sqlite3_set_authorizer(db, DenyAt, nullptr);
    return SQLITE_OK;
}
static void RunM16(const std::string& dir)
{
    const char* what[3] = { "", "after the presence copy", "after the ticket copy" };
    for (int pt = 1; pt <= 2; ++pt) {
        pa15::Case("M16 (sqlite)", std::string("late failure ") + what[pt] + ": public Open refused, v14 intact; retry migrates once; reopen keeps 15", [&] {
            const std::string path = dir + "/v15_m16.db";
            Clean(path);
            {
                auto db = persist::Database::OpenAtVersionForTest(path, 14);
                CHECK(db.ok());
                if (!db.ok()) return;
                sqlite3* h = db.value()->Handle();
                pa15::Hooks k = RawHooks(h);
                CHECK(Exec(h, pa15::V14RichSql(k)));
            }
            sqlite3* h = nullptr;
            CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
            std::vector<std::string> before;
            for (const char* t : pa15::kPaTables) before.push_back(Dump(h, t));
            const std::string schema0 = Dump(h, "sqlite_master");
            sqlite3_close(h);
            g_denyPoint = pt;
            CHECK(sqlite3_auto_extension(reinterpret_cast<void (*)(void)>(AutoDeny)) == SQLITE_OK);
            { auto db = persist::Database::OpenAtVersionForTest(path, 15); CHECK(!db.ok()); }
            sqlite3_cancel_auto_extension(reinterpret_cast<void (*)(void)>(AutoDeny));
            g_denyPoint = 0;
            h = nullptr;
            CHECK(sqlite3_open(path.c_str(), &h) == SQLITE_OK);
            CHECK(Scalar(h, "PRAGMA user_version") == 14);
            bool same = true;
            for (std::size_t i = 0; i < before.size(); ++i) same = same && Dump(h, pa15::kPaTables[i]) == before[i];
            CHECK(same);
            CHECK(Dump(h, "sqlite_master") == schema0);  // no half-renamed table, no stranded column or index
            sqlite3_close(h);
            int64_t M = 0;
            {
                auto db = persist::Database::OpenAtVersionForTest(path, 15);  // fault removed: migrates once
                CHECK(db.ok() && db.value()->SchemaVersion() == 15);
                if (!db.ok()) return;
                sqlite3* hh = db.value()->Handle();
                pa15::Hooks k = RawHooks(hh);
                M = pa15::CheckMigratedPopulated(k.scalar);
                pa15::CheckMigratedRich(k, M);
            }
            {
                auto re = persist::Database::Open(path);
                CHECK(re.ok() && re.value()->SchemaVersion() == 15);
                if (re.ok())
                    CHECK(Scalar(re.value()->Handle(), "SELECT MIN(offline_since_db_ms) = " + std::to_string(M) +
                                                       " AND MAX(offline_since_db_ms) = " + std::to_string(M) +
                                                       " FROM party_auth_presence WHERE state = 3") == 1);
            }
            Clean(path);
        });
    }
}

// NUM-02 source audit: every lease / ticket expiry of the real GameStore writers goes through lease::AddMs (checked,
// no signed overflow); no unchecked "now +" remains in either GameStore backend.
static void RunAddMsSourceAudit()
{
    pa15::Case("NUM-02 (source audit)", "GameStore lease/ticket/claim/finalize_by expiries use lease::AddMs on both backends", [&] {
        const std::string root = MMO_SOURCE_ROOT;
        for (const char* f : { "/Server/Persistence/SqliteGameStore.cpp", "/Server/Persistence/PgGameStore.cpp" }) {
            const std::string src = ReadFile(root + f);
            std::size_t n = 0;
            for (std::size_t p = src.find("AddMs("); p != std::string::npos; p = src.find("AddMs(", p + 1)) ++n;
            std::printf("  %s: %zu AddMs call sites, unchecked 'now +' %s\n", f, n, src.find("now +") == std::string::npos ? "none" : "PRESENT");
            CHECK(n >= 5 && src.find("now +") == std::string::npos && src.find("now+") == std::string::npos);
        }
    });
}

static std::string ReadFile(const std::string& p)
{
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}
static std::string Body(const std::string& src, const std::string& head)
{
    const std::size_t at = src.find(head);
    if (at == std::string::npos) return {};
    std::size_t i = src.find('{', at);
    int depth = 0;
    for (std::size_t j = i; j < src.size(); ++j) {
        if (src[j] == '{') ++depth;
        else if (src[j] == '}' && --depth == 0) return src.substr(i, j - i + 1);
    }
    return {};
}
static int CheckLockSequence(const std::string& body, const char* name)
{
    static const std::pair<const char*, int> kHelpers[] = { { "LockNode(", 1 }, { "LockCharacter(", 2 }, { "LockLease(", 3 },
                                                            { "LockTickets(", 4 }, { "LockCounters(", 6 } };
    std::vector<std::pair<std::size_t, int>> calls;
    for (auto& hl : kHelpers)
        for (std::size_t p = body.find(hl.first); p != std::string::npos; p = body.find(hl.first, p + 1)) calls.emplace_back(p, hl.second);
    std::sort(calls.begin(), calls.end());
    int last = 0;
    bool ok = !calls.empty();
    std::string seq;
    for (auto& c : calls) {
        seq += "L" + std::to_string(c.second) + " ";
        if (c.second < last) ok = false;
        last = c.second;
    }
    std::printf("  static lock order %-28s %s%s\n", name, seq.c_str(), ok ? "ok" : "VIOLATION");
    CHECK(ok);
    return int(calls.size());
}
static void RunStaticLockOrder()
{
    const std::string root = MMO_SOURCE_ROOT;
    const std::string common = ReadFile(root + "/Server/Persistence/PartyAuthorityStoreCommon.cpp");
    const std::string pg = ReadFile(root + "/Server/Persistence/PgPartyAuthorityStore.cpp");
    CHECK(!common.empty() && !pg.empty());
    // the composites: mutations / finalizes / intent / release / per-candidate sweep all lock through V15::Lock;
    // grant and delivery through RunGrant; the sweep scan locks one registry row only.
    CheckLockSequence(Body(common, "bool Lock(const Plan& pl, CharId actor, const LockOpts& o)"), "V15::Lock (all planned ops)");
    CheckLockSequence(Body(common, "static PaResult<T> RunGrant("), "RunGrant (grant/delivery)");
    const std::string sweep = Body(common, "PaResult<SweepReport> PartyAuthorityStoreBase::SweepExpiredBindings(");
    const std::string scan = sweep.substr(0, sweep.find("for (auto& c : cand)"));
    CheckLockSequence(scan, "Sweep scan");
    CHECK(scan.find("LockCharacter(") == std::string::npos && scan.find("LockLease(") == std::string::npos);
    // every op body reaches locks only via Lock / RunGrant / the sweep scan: no direct helper call elsewhere
    std::size_t direct = 0;
    for (const char* hname : { "->LockNode(", "->LockCharacter(", "->LockLease(", "->LockTickets(" })
        for (std::size_t p = common.find(hname); p != std::string::npos; p = common.find(hname, p + 1)) ++direct;
    const std::string lockBody = Body(common, "bool Lock(const Plan& pl, CharId actor, const LockOpts& o)");
    const std::string grantBody = Body(common, "static PaResult<T> RunGrant(");
    std::size_t inside = 0;
    for (const std::string* b : { &lockBody, &grantBody, &scan })
        for (const char* hname : { "->LockNode(", "->LockCharacter(", "->LockLease(", "->LockTickets(" })
            for (std::size_t p = b->find(hname); p != std::string::npos; p = b->find(hname, p + 1)) ++inside;
    std::printf("  static lock order: %zu direct L1-L4 helper calls, %zu inside the checked routines\n", direct, inside);
    CHECK(direct == inside);
    // PG primitives: N-X default and no counters lock in the constructor
    const std::string lc = Body(pg, "bool LockCharacter(CharId c, bool& exists) override");
    CHECK(lc.find(": \"SELECT 1 FROM characters WHERE id = $1 FOR SHARE\"") != std::string::npos);
    CHECK(pg.find("SELECT id FROM party_auth_counters WHERE id = 1 FOR UPDATE") == std::string::npos);
}

int main(int argc, char** argv)
{
    const std::string dir = argc > 1 ? argv[1] : ".";
    RunStaticLockOrder();
    RunCases(dir);
    RunLeaseBounds(dir);
    pa15::Case("SQL-02 (sqlite)", "registry RevokeBoot: selective 2->1 skip -> Io + full rollback; no fault -> exactly the 2 matching"
               " rows; third non-matching row untouched; empty set -> Ok", [&] { RunRegistryRevokeSilentZero(dir); });
    RunMigration(dir);
    RunFutureVersionRefusal(dir);
    RunM01(dir);
    RunM16(dir);
    RunAddMsSourceAudit();
    std::printf("party_authority_v15_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
