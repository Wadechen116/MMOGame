// SQLite v15 PartyAuthority DAL tests (R5.1): differential vs PartyAuthorityV15Model, acceptance scenarios, faults,
// lock order, migration v14 -> v15, lease epoch / expiry bounds. Usage: party_authority_v15_store_tests <scratch dir>
#include "PartyAuthorityStore.h"
#include "SqliteGameStore.h"
#include "CharacterLeaseRules.h"

#include <climits>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace mmo;
using namespace mmo::store;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

#include "party_authority_v15_cases.h"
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

struct World {
    std::unique_ptr<persist::Database> db;  // the store's connection; also used for the fixture SQL
    std::unique_ptr<PartyAuthorityStore> s;
};

static void RunCases(const std::string& dir)
{
    const std::string path = dir + "/party_authority_v15.db";
    std::unique_ptr<World> w;
    sqlite3* h = nullptr;
    pa15::Hooks hk;
    hk.fresh = [&]() -> IPartyAuthorityV15* {
        w.reset();
        Clean(path);
        auto db = persist::Database::Open(path);
        if (!db.ok()) { std::printf("FAIL: open\n"); std::abort(); }
        w = std::make_unique<World>();
        w->db = std::move(db.value());
        CHECK(w->db->SchemaVersion() == 15);
        h = w->db->Handle();
        CHECK(Exec(h, "INSERT INTO accounts(id, username, password_hash) VALUES(1, 'v15', 'x')"));
        w->s = std::make_unique<PartyAuthorityStore>(*w->db, partyauth::Config{});
        return w->s.get();
    };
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
    pa15::RunAll(hk, 1100);  // 3 seeds x 1100 = 3300 differential ops
    w.reset();
    Clean(path);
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
        auto st = persist::SqliteGameStore::Open(path, 1000);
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

// v14 -> v15 migration (M): high-bit and UINT64_MAX values survive bit-preserving; parties kept, members unbound,
// pending_election = 1.
static void RunMigration(const std::string& dir)
{
    const std::string path = dir + "/v15_migrate.db";
    Clean(path);
    {
        auto db = persist::Database::OpenAtVersionForTest(path, 14);
        CHECK(db.ok() && db.value()->SchemaVersion() == 14);
        sqlite3* h = db.value()->Handle();
        const std::string hi = std::to_string(INT64_MIN);  // 0x8000... bit pattern
        CHECK(Exec(h, "INSERT INTO accounts(id, username, password_hash) VALUES(1, 'm', 'x');"
                      "INSERT INTO characters(id, account_id, name, class_id) VALUES(1, 1, 'a', 0), (2, 1, 'b', 0), (3, 1, 'c', 0);"
                      "INSERT INTO party_auth_parties(party_id, generation) VALUES(5, -1);"
                      "INSERT INTO party_auth_members(party_id, character_id, epoch, pos) VALUES(5, 1, " + hi + ", 0), (5, 2, -1, 1);"
                      "INSERT INTO party_auth_presence(character_id, node, boot, session_gen) VALUES(1, 4294967295, " + hi + ", -1), (3, 7, 7, 7);"));
    }
    {
        auto db = persist::Database::Open(path);
        CHECK(db.ok() && db.value()->SchemaVersion() == 15);
        sqlite3* h = db.value()->Handle();
        CHECK(Scalar(h, "SELECT generation FROM party_auth_parties WHERE party_id = 5") == -1);  // UINT64_MAX kept
        CHECK(Scalar(h, "SELECT pending_election FROM party_auth_parties WHERE party_id = 5") == 1);
        CHECK(Scalar(h, "SELECT epoch FROM party_auth_members WHERE character_id = 1") == INT64_MIN);
        CHECK(Scalar(h, "SELECT state FROM party_auth_presence WHERE character_id = 1") == 3);
        CHECK(Scalar(h, "SELECT state FROM party_auth_presence WHERE character_id = 2") == 3);  // member without a row
        CHECK(Scalar(h, "SELECT presence_seq FROM party_auth_presence WHERE character_id = 1") == -1);
        CHECK(Scalar(h, "SELECT offline_since_db_ms > 0 FROM party_auth_presence WHERE character_id = 1") == 1);
        CHECK(Scalar(h, "SELECT state FROM party_auth_presence WHERE character_id = 3") == 0);  // non-member: tombstone
        CHECK(Scalar(h, "SELECT COUNT(*) FROM party_auth_presence WHERE state = 2") == 0);
    }
    Clean(path);
}

int main(int argc, char** argv)
{
    const std::string dir = argc > 1 ? argv[1] : ".";
    RunCases(dir);
    RunLeaseBounds(dir);
    RunMigration(dir);
    std::printf("party_authority_v15_store_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
