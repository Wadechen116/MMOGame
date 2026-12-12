// Durable SocialStore contract on SQLite (owner: Claude). Usage: social_store_tests <scratch dir>
#include "social_store_contract.h"

#include "Persistence.h"
#include "sqlite3.h"

#include <cstdio>
#include <string>

int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argc > 1 ? argv[1] : ".";
    const std::string path = dir + "/social_store_test.db";
    for (const char* suffix : {"", "-wal", "-shm"}) std::remove((path + suffix).c_str());
    {
        std::string err;
        auto game = mmo::store::OpenGameStore(path, 1000, err);
        sqlite3* raw = nullptr;
        if (!game || sqlite3_open(path.c_str(), &raw) != SQLITE_OK) {
            std::printf("FAIL: open: %s\n", err.c_str());
            sstest::g_fail++;
        } else {
            sqlite3_busy_timeout(raw, 5000);
            sstest::Env e;
            e.game = game.get();
            e.open = [&path](const mmo::store::social::SocialConfig& c, bool reg) {
                mmo::store::StoreOptions o;
                o.requireRegistration = reg;
                std::string error;
                return mmo::store::OpenSocialStore("sqlite:" + path, c, o, error);
            };
            e.exec = [raw](const std::string& q) { return sqlite3_exec(raw, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; };
            e.scalar = [raw](const std::string& q) -> int64_t {
                sqlite3_stmt* st = nullptr;
                int64_t v = -1;
                if (sqlite3_prepare_v2(raw, q.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW &&
                    sqlite3_column_type(st, 0) != SQLITE_NULL)
                    v = sqlite3_column_int64(st, 0);
                sqlite3_finalize(st);
                return v;
            };
            sstest::Run(e);
        }
        if (raw) sqlite3_close(raw);
    }
    for (const char* suffix : {"", "-wal", "-shm"}) std::remove((path + suffix).c_str());

    // v6 -> v7 upgrade of an existing database.
    const std::string up = dir + "/social_upgrade_test.db";
    for (const char* suffix : {"", "-wal", "-shm"}) std::remove((up + suffix).c_str());
    {
        auto v6 = mmo::persist::Database::OpenAtVersionForTest(up, 6);
        sqlite3* raw = nullptr;
        if (!v6 || v6.value()->SchemaVersion() != 6 || sqlite3_open(up.c_str(), &raw) != SQLITE_OK) {
            std::printf("FAIL: open v6 database\n");
            sstest::g_fail++;
        } else {
            v6.value().reset();
            sqlite3_busy_timeout(raw, 5000);
            sqlite3_exec(raw, "PRAGMA foreign_keys = ON", nullptr, nullptr, nullptr);
            sstest::UpgradeEnv u;
            u.exec = [raw](const std::string& q) { return sqlite3_exec(raw, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; };
            u.scalar = [raw](const std::string& q) -> int64_t {
                sqlite3_stmt* st = nullptr;
                int64_t v = -1;
                if (sqlite3_prepare_v2(raw, q.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW &&
                    sqlite3_column_type(st, 0) != SQLITE_NULL)
                    v = sqlite3_column_int64(st, 0);
                sqlite3_finalize(st);
                return v;
            };
            u.schemaVersionSql = "PRAGMA user_version";
            u.openGame = [&up] {
                { auto explicitUpgrade = mmo::persist::Database::OpenAtVersionForTest(up, 15); }  // C3f: explicit upgrade
                std::string err;
                return mmo::store::OpenGameStore(up, 1000, err);
            };
            u.openSocial = [&up] {
                std::string err;
                return mmo::store::OpenSocialStore("sqlite:" + up, sstest::Config(), mmo::store::StoreOptions{}, err);
            };
            sstest::RunUpgradeFromV6(u);
        }
        if (raw) sqlite3_close(raw);
    }
    for (const char* suffix : {"", "-wal", "-shm"}) std::remove((up + suffix).c_str());

    // v9 -> v10 upgrade of an existing database with social rows.
    const std::string up9 = dir + "/social_upgrade9_test.db";
    for (const char* suffix : {"", "-wal", "-shm"}) std::remove((up9 + suffix).c_str());
    {
        auto v9 = mmo::persist::Database::OpenAtVersionForTest(up9, 9);
        sqlite3* raw = nullptr;
        if (!v9 || v9.value()->SchemaVersion() != 9 || sqlite3_open(up9.c_str(), &raw) != SQLITE_OK) {
            std::printf("FAIL: open v9 database\n");
            sstest::g_fail++;
        } else {
            v9.value().reset();
            sqlite3_busy_timeout(raw, 5000);
            sstest::UpgradeEnv u;
            u.exec = [raw](const std::string& q) { return sqlite3_exec(raw, q.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; };
            u.scalar = [raw](const std::string& q) -> int64_t {
                sqlite3_stmt* st = nullptr;
                int64_t v = -1;
                if (sqlite3_prepare_v2(raw, q.c_str(), -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW &&
                    sqlite3_column_type(st, 0) != SQLITE_NULL)
                    v = sqlite3_column_int64(st, 0);
                sqlite3_finalize(st);
                return v;
            };
            u.schemaVersionSql = "PRAGMA user_version";
            u.blob = [](const std::string& b) { return "X'" + sstest::Hex(b) + "'"; };
            u.openGame = [&up9] {
                { auto explicitUpgrade = mmo::persist::Database::OpenAtVersionForTest(up9, 15); }  // C3f: explicit upgrade
                std::string err;
                return mmo::store::OpenGameStore(up9, 1000, err);
            };
            u.openSocial = [&up9] {
                std::string err;
                return mmo::store::OpenSocialStore("sqlite:" + up9, sstest::Config(), mmo::store::StoreOptions{}, err);
            };
            sstest::RunUpgradeFromV9(u);
        }
        if (raw) sqlite3_close(raw);
    }
    for (const char* suffix : {"", "-wal", "-shm"}) std::remove((up9 + suffix).c_str());
    std::printf("social_store_tests: %d passed, %d failed\n", sstest::g_pass, sstest::g_fail);
    return sstest::g_fail == 0 ? 0 : 1;
}
