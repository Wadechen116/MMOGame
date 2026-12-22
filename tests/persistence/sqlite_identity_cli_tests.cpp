#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#include <process.h>
#define OWN_PID _getpid
#else
#include <unistd.h>
#define OWN_PID getpid
#endif
#include "SqliteIdentityCli.h"
#include "Exp16UpgradeCli.h"
#include "CappedOpen.h"
#include "sqlite3.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace mmo;
using namespace persist;
namespace cli = tools::identitycli;
namespace backupcli = tools::exp16cli;
using offline::OfflineStatus;
static int passed = 0, failed = 0, sequence = 0;
static std::string directory;
static const std::string trusted = "identity_test_20261215";
static void Check(bool ok, const std::string& name, const std::string& details = {})
{
    std::printf("%s: %s %s\n", ok ? "PASS" : "FAIL", name.c_str(), ok ? "" : details.c_str());
    if (ok) ++passed; else ++failed;
    std::fflush(stdout);
}
static bool Exists(const std::string& p) { return fs::exists(fs::u8path(p)); }
static std::string Hash(const std::string& p)
{
    if (!Exists(p)) return "absent";
    std::string value, error;
    if (!backupcli::Sha256File(p, value, error)) throw std::runtime_error(error);
    return value;
}
static std::map<std::string, std::string> Committed(const std::string& p)
{
    return {{"db", Hash(p)}, {"wal", Hash(p + "-wal")}, {"journal", Hash(p + "-journal")}};
}
struct Raw {
    sqlite3* h = nullptr;
    explicit Raw(const std::string& p, bool readOnly = false)
    {
        if (sqlite3_open_v2(p.c_str(), &h, readOnly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            throw std::runtime_error("test raw open failed");
    }
    ~Raw() { sqlite3_close_v2(h); }
    void Exec(const std::string& sql)
    {
        char* error = nullptr;
        if (sqlite3_exec(h, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error ? error : "SQL failed";
            sqlite3_free(error);
            throw std::runtime_error(message);
        }
    }
    std::string Text(const std::string& sql)
    {
        sqlite3_stmt* statement = nullptr;
        std::string value;
        if (sqlite3_prepare_v2(h, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK || sqlite3_step(statement) != SQLITE_ROW) {
            sqlite3_finalize(statement);
            throw std::runtime_error("test scalar failed");
        }
        const auto* text = sqlite3_column_text(statement, 0);
        value = text ? reinterpret_cast<const char*>(text) : "NULL";
        sqlite3_finalize(statement);
        return value;
    }
    void PreserveWal()
    {
        if (sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) != SQLITE_OK)
            throw std::runtime_error("test NO_CKPT_ON_CLOSE unsupported");
        Exec("PRAGMA wal_autocheckpoint=0");
    }
};
static std::unique_ptr<deploy::FileDeployLock> Exclusive(const std::string& path)
{
    deploy::LockStatus status;
    std::string error;
    auto lock = deploy::FileDeployLock::Acquire(path, deploy::LockMode::Exclusive, status, error);
    if (!lock) throw std::runtime_error("test requires supported local filesystem: " + error);
    return lock;
}
static std::string Fresh(const std::string& tag, bool seed = true)
{
    const std::string path = directory + "/" + tag + "_" + std::to_string(++sequence) + ".db";
    auto lock = Exclusive(path);
    auto opened = Database::Open(path);  // the normal production bootstrap path, not edited schema tags
    if (!opened) throw std::runtime_error("normal database bootstrap failed");
    auto db = std::move(opened.value());
    db.reset();
    { Raw raw(path);
      if (raw.Text("PRAGMA user_version") != "15" || raw.Text("SELECT count(*) FROM mmo_db_identity") != "0")
          throw std::runtime_error("normal bootstrap did not create genuine15 without identity");
      if (seed) raw.Exec("BEGIN; INSERT INTO accounts(id,username,password_hash) VALUES(1,'ownedacct','x');"
                        "INSERT INTO characters(id,account_id,name,class_id,level,exp,gold,data_version) VALUES(1,1,'OwnedChar',0,1,7,11,3); COMMIT;"); }
    return path;
}
struct CliResult { int code; std::string text; };
static CliResult Run(std::vector<std::string> args)
{
    std::ostringstream out, error;
    const auto code = cli::RunSqliteIdentityCli(args, out, error);
    return {code, out.str() + error.str()};
}
static std::vector<std::string> Args(const std::string& p, const std::string& backup, const std::string& id = trusted)
{
    return {"--db", p, "--db-instance-id", id, "--backup-out", backup, "--i-have-stopped-all-servers"};
}
static std::string Id(const std::string& p)
{
    Raw raw(p, true);
    return raw.Text("SELECT coalesce(max(db_instance_id),'') FROM mmo_db_identity");
}
static void Parser()
{
    Check(Run({}).code == 2, "parse/missing");
    Check(Run({"--db","x","--db-instance-id",trusted,"--backup-out","b"}).code == 2, "parse/mandatory-confirmation");
    Check(Run(Args("absent", "unused", "bad id")).code == 2, "parse/malformed-id");
    auto duplicate = Args("absent", "unused"); duplicate.push_back("--i-have-stopped-all-servers");
    Check(Run(duplicate).code == 2, "parse/duplicate-confirmation");
    Check(Run({"--fake"}).code == 2, "parse/unknown");
    const std::string missing = directory + "/missing.db";
    Check(Run(Args(missing, missing + ".bak")).code == 50 && !Exists(missing) && !Exists(missing + ".deploy.lock"), "parse/no-create-missing-db");
}
static void ProvisionAndAlready()
{
    const auto path = Fresh("good");
    const auto original = Hash(path);
    std::string schema, app;
    { Raw raw(path, true); schema = raw.Text("SELECT group_concat(sql,'|') FROM (SELECT sql FROM sqlite_schema ORDER BY type,name)");
      app = raw.Text("SELECT level||':'||exp||':'||gold||':'||data_version FROM characters WHERE id=1"); }
    const auto r = Run(Args(path, path + ".bak"));
    Check(r.code == 0 && Id(path) == trusted, "provision/commit-exact-id", r.text);
    { Raw raw(path, true); Check(raw.Text("PRAGMA user_version") == "15" && raw.Text("SELECT created_by FROM mmo_db_identity") == "mmo_sqlite_identity/v1", "provision/schema15-and-provenance");
      Check(raw.Text("SELECT group_concat(sql,'|') FROM (SELECT sql FROM sqlite_schema ORDER BY type,name)") == schema &&
            raw.Text("SELECT level||':'||exp||':'||gold||':'||data_version FROM characters WHERE id=1") == app,
            "provision/schema-and-application-data-preserved"); }
    Check(Hash(path + ".bak") == original && Id(path + ".bak").empty(), "provision/actual-preidentity-backup-byte-identical");
    const auto before = Committed(path); const auto backupHash = Hash(path + ".bak");
    const auto again = Run(Args(path, path + ".bak"));
    Check(again.code == 10 && Committed(path) == before && Hash(path + ".bak") == backupHash, "already/existing-original-backup-no-writes", again.text);
    const auto newBackup = path + ".never-created";
    Check(Run(Args(path, newBackup)).code == 10 && !Exists(newBackup) && Committed(path) == before, "already/new-backup-not-created");
    Check(Run(Args(path, path + ".bak", trusted + "_wrong")).code == 50 && Hash(path + ".bak") == backupHash && Committed(path) == before, "different-id/refused-before-backup-exists-check");
}
static void WalReadOnly()
{
    const auto p = Fresh("wal-already");
    { Raw raw(p); raw.PreserveWal(); raw.Exec("INSERT INTO mmo_db_identity VALUES(1,'" + trusted + "','test-wal-only')"); }
    Check(Exists(p + "-wal") && fs::file_size(fs::u8path(p + "-wal")) > 0, "wal/committed-identity-only-in-wal-fixture");
    const auto before = Committed(p); const auto shmBefore = Hash(p + "-shm");
    const auto shmBytesBefore = Exists(p + "-shm") ? fs::file_size(fs::u8path(p + "-shm")) : 0;
    const auto r = Run(Args(p, p + ".bak"));
    Check(r.code == 10 && Committed(p) == before && !Exists(p + ".bak"), "wal/read-committed-id-no-db-wal-journal-writes", r.text);
    std::printf("INFO: wal/SHM-coordination before=%s bytes=%llu after=%s bytes=%llu (not committed-data oracle)\n", shmBefore.c_str(), static_cast<unsigned long long>(shmBytesBefore), Hash(p + "-shm").c_str(), static_cast<unsigned long long>(Exists(p + "-shm") ? fs::file_size(fs::u8path(p + "-shm")) : 0));
    const auto p2 = Fresh("wal-active");
    { Raw raw(p2); raw.PreserveWal(); raw.Exec("INSERT INTO character_leases(character_id,owner_node,owner_boot,epoch,expires_db_ms) VALUES(1,1,1,1,9000000000000000)"); }
    const auto activeBefore = Committed(p2); const auto shm2 = Hash(p2 + "-shm");
    const auto shmBytes2 = Exists(p2 + "-shm") ? fs::file_size(fs::u8path(p2 + "-shm")) : 0;
    const auto active = Run(Args(p2, p2 + ".bak"));
    Check(active.code == 20 && Committed(p2) == activeBefore && !Exists(p2 + ".bak"), "wal/actual-current-authority-not-stale-main", active.text);
    std::printf("INFO: wal/active-SHM before=%s bytes=%llu after=%s bytes=%llu\n", shm2.c_str(), static_cast<unsigned long long>(shmBytes2), Hash(p2 + "-shm").c_str(), static_cast<unsigned long long>(Exists(p2 + "-shm") ? fs::file_size(fs::u8path(p2 + "-shm")) : 0));
}
static void AdaptiveReadOnlyGuards()
{
    for (const bool zeroWal : {false, true}) {
        const auto p = Fresh(zeroWal ? "helper-zero-wal" : "helper-clean");
        if (zeroWal) { std::ofstream file(fs::u8path(p + "-wal"), std::ios::binary); }
        auto lock = Exclusive(p);
        const auto before = Committed(p);
        std::unique_ptr<Database> db;
        const auto opened = offline::OpenOfflineReadOnly(p, *lock, db);
        Check(opened == OfflineStatus::Ok && db != nullptr, "helper/adaptive-open-" + std::to_string(zeroWal), offline::ToString(opened));
        if (!db) continue;  // failed prerequisite already counted, never mark a skip
        const auto h = db->Handle();
        const bool begun = sqlite3_exec(h, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK;
        Check(begun, "helper/caller-snapshot-begin");
        if (!begun) continue;
        Check(offline::ValidateIdentityV15InTx(*db, p, *lock, trusted) == OfflineStatus::Ok,
              "helper/real-read-snapshot");
        Check(sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_get_autocommit(h),
              "helper/caller-snapshot-ends");
        Check(offline::VerifyOfflineReadOnlySnapshot(*db, p, *lock) == OfflineStatus::Ok,
              "helper/post-read-canonical-sidecar-state-stable");
        db.reset();
        Check(Committed(p) == before, "helper/clean-or-zero-wal-no-creation-or-mutation");
    }
    const auto p = Fresh("helper-reject-sidecars"); auto lock = Exclusive(p);
    { std::ofstream journal(fs::u8path(p + "-journal"), std::ios::binary); }
    const auto before = Committed(p);
    std::unique_ptr<Database> db;
    Check(offline::OpenOfflineReadOnly(p, *lock, db) == OfflineStatus::Io && !db && Committed(p) == before,
          "helper/journal-presence-refused-before-immutable-open");
    fs::remove(fs::u8path(p + "-journal"));  // known test-created input, never a product-created artifact
    const auto mainHash = Hash(p);
    Check(fs::create_directory(fs::u8path(p + "-wal")), "helper/nonregular-wal-fixture");
    Check(offline::OpenOfflineReadOnly(p, *lock, db) == OfflineStatus::Io && !db && Hash(p) == mainHash &&
          fs::is_directory(fs::u8path(p + "-wal")), "helper/nonregular-wal-fails-closed");
    const auto late = Fresh("helper-late-sidecar"); auto lateLock = Exclusive(late);
    const auto opened = offline::OpenOfflineReadOnly(late, *lateLock, db);
    Check(opened == OfflineStatus::Ok && db != nullptr, "helper/late-state-required-fixture");
    if (!db) return;
    Check(sqlite3_exec(db->Handle(), "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK &&
          offline::ValidateIdentityV15InTx(*db, late, *lateLock, trusted) == OfflineStatus::Ok &&
          sqlite3_exec(db->Handle(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
          "helper/actual-snapshot-before-observed-change");
    { std::ofstream newWal(fs::u8path(late + "-wal"), std::ios::binary); }
    Check(offline::VerifyOfflineReadOnlySnapshot(*db, late, *lateLock) == OfflineStatus::Io && Exists(late + "-wal"),
          "helper/observed-post-snapshot-sidecar-change-refuses-without-deletion");
}

static void Refusals()
{
    for (const auto& tag : {std::string("missing-table"), std::string("missing-trigger"), std::string("bad-table"), std::string("bad-row")}) {
        const auto p = Fresh(tag);
        { Raw raw(p);
          if (tag == "missing-table") raw.Exec("DROP TABLE mmo_db_identity");
          if (tag == "missing-trigger") raw.Exec("DROP TRIGGER mmo_db_identity_no_update");
          if (tag == "bad-table") raw.Exec("DROP TABLE mmo_db_identity; CREATE TABLE mmo_db_identity(k,db_instance_id,created_by); INSERT INTO mmo_db_identity VALUES(1,'" + trusted + "','test'),(2,'other_id','test')");
          if (tag == "bad-row") raw.Exec("PRAGMA ignore_check_constraints=ON; INSERT INTO mmo_db_identity VALUES(2,'" + trusted + "','test')"); }
        const auto before = Committed(p); const auto r = Run(Args(p, p + ".bak"));
        Check(r.code == 50 && Committed(p) == before && !Exists(p + ".bak"), "metadata/" + tag + "-no-repair-no-backup", r.text);
    }
    for (const int version : {14, 16}) {
        const std::string p = directory + "/version" + std::to_string(version) + ".db";
        { auto lock = Exclusive(p); std::unique_ptr<Database> db;
          const auto st = offline::InitFresh(p, *lock, version, version == 14 ? DbIdentity::Legacy() : DbIdentity::Exact(trusted), "test", db);
          Check(st == OfflineStatus::Ok, "version/genuine-init" + std::to_string(version)); }
        const auto before = Committed(p); const auto r = Run(Args(p, p + ".bak"));
        Check(r.code == 50 && Committed(p) == before && !Exists(p + ".bak"), "version/refuse-actual" + std::to_string(version), r.text);
    }
    const auto p = Fresh("lock");
    deploy::LockStatus status; std::string error;
    auto shared = deploy::FileDeployLock::Acquire(p, deploy::LockMode::Shared, status, error);
    Check(shared != nullptr, "lock/shared-fixture", error);
    const auto before = Committed(p); const auto r = Run(Args(p, p + ".bak"));
    Check(r.code == 3 && Committed(p) == before && !Exists(p + ".bak"), "lock/busy-no-backup", r.text);
}
static void Authority()
{
    for (const int state : {0, 1, 2}) {
        const auto p = Fresh("authority" + std::to_string(state));
        { Raw raw(p);
          if (state == 2) raw.Exec("INSERT INTO character_leases(character_id,owner_node,owner_boot,epoch,expires_db_ms) VALUES(1,1,1,1,9000000000000000)");
          else raw.Exec("INSERT INTO transfer_tickets(transfer_id,character_id,account_id,op_id,fingerprint,source_node,source_boot,source_epoch,dest_world,dest_map,dest_region,result_data_version,ticket_hash,issued_db_ms,expires_db_ms,state,claim_attempt,finalize_by_db_ms) VALUES(randomblob(16),1,1,1,1,1,1,1,1,1,1,0,randomblob(32),1,9000000000000000," + std::to_string(state) + "," + (state == 1 ? "randomblob(16)" : "NULL") + ",3)"); }
        const auto before = Committed(p); const auto r = Run(Args(p, p + ".bak"));
        Check(r.code == 20 && Committed(p) == before && Id(p).empty() && !Exists(p + ".bak"), "authority/refused" + std::to_string(state), r.text);
    }
    const auto p = Fresh("expired");
    { Raw raw(p); raw.Exec("INSERT INTO character_leases(character_id,owner_node,owner_boot,epoch,expires_db_ms) VALUES(1,1,1,1,1)"); }
    Check(Run(Args(p, p + ".bak")).code == 0, "authority/expired-lease-does-not-refuse");
}
static void BackupFailures()
{
    const auto p = Fresh("backup");
    { std::ofstream sentinel(fs::u8path(p + ".exists")); sentinel << "never overwrite"; }
    const auto sentinel = Hash(p + ".exists");
    Check(Run(Args(p, p + ".exists")).code == 2 && Hash(p + ".exists") == sentinel && Id(p).empty(), "backup/existing-no-overwrite");
    const auto missing = Run(Args(p, directory + "/missing-parent/backup.db"));
    Check(missing.code == 4 && Id(p).empty(), "backup/create-failure-no-identity", missing.text);
    backupcli::testing::SetAfterBackupCopyHook([](const std::string& backup) { std::ofstream file(fs::u8path(backup), std::ios::binary | std::ios::app); file << "corrupt-copy"; });
    const auto corrupt = Run(Args(p, p + ".corrupt"));
    backupcli::testing::SetAfterBackupCopyHook({});
    Check(corrupt.code == 4 && Id(p).empty(), "backup/corrupt-copy-no-identity", corrupt.text);
    auto other = Fresh("wrong-lock"); auto lock = Exclusive(other);
    offline::DbState expected; expected.version = 15; expected.identityTable = true;
    backupcli::SqliteBackupEvidence proof; std::string error;
    Check(!backupcli::CreateVerifiedSqliteBackup(p, p + ".wrong-lock", *lock, expected, proof, error) && !Exists(p + ".wrong-lock"), "backup/actual-resource-lock-required", error);
}
static void TransactionGuards()
{
    const auto p = Fresh("transaction"); auto lock = Exclusive(p); std::unique_ptr<Database> db;
    Check(offline::OpenOffline(p, *lock, db) == OfflineStatus::Ok, "transaction/open");
    if (!db) return;
    auto* h = db->Handle();
    Check(offline::ValidateIdentityV15InTx(*db, p, *lock, trusted) == OfflineStatus::Io && sqlite3_get_autocommit(h), "transaction/helper-requires-caller-snapshot");
    sqlite3_exec(h, "BEGIN", nullptr, nullptr, nullptr);
    Check(offline::ValidateIdentityV15InTx(*db, p, *lock, trusted) == OfflineStatus::Ok && !sqlite3_get_autocommit(h), "transaction/helper-does-not-close-caller-snapshot");
    Check(offline::WriteIdentity(*db, p, *lock, trusted, "test", offline::IdentityWritePolicy::QuiescentExistingV15) == OfflineStatus::Io && !sqlite3_get_autocommit(h), "transaction/strict-write-refuses-nesting-without-commit");
    sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr);
    sqlite3_exec(h, "INSERT INTO character_leases(character_id,owner_node,owner_boot,epoch,expires_db_ms) VALUES(1,1,1,1,9000000000000000)", nullptr, nullptr, nullptr);
    const auto changes = sqlite3_total_changes64(h);
    Check(offline::WriteIdentity(*db, p, *lock, trusted, "test", offline::IdentityWritePolicy::QuiescentExistingV15) == OfflineStatus::ActiveLeases &&
          sqlite3_total_changes64(h) == changes, "transaction/authority-rechecked-inside-actual-write");
    db.reset(); lock.reset();
    const auto p14 = directory + "/legacy-default.db"; lock = Exclusive(p14);
    const auto initialized = offline::InitFresh(p14, *lock, 14, DbIdentity::Legacy(), "test", db);
    const bool ready = initialized == OfflineStatus::Ok && db != nullptr;
    Check(ready, "transaction/default14-fixture", offline::ToString(initialized));
    if (!ready) return;  // prerequisite failure is counted; do not dereference a missing fixture
    Check(offline::WriteIdentity(*db, p14, *lock, trusted, "test") == OfflineStatus::Ok, "transaction/existing-default14-behavior-preserved");
}
static void CommittedCheckpointFailure()
{
    const auto p = Fresh("postcommit");
    std::unique_ptr<Raw> reader;
    backupcli::testing::SetAfterBackupCopyHook([&](const std::string&) { reader = std::make_unique<Raw>(p, true); reader->Exec("BEGIN"); reader->Text("SELECT count(*) FROM mmo_db_identity"); });
    const auto r = Run(Args(p, p + ".bak"));
    backupcli::testing::SetAfterBackupCopyHook({});
    Check(reader != nullptr, "postcommit/reader-hook-fixture-required", r.text);
    if (!reader) return;  // hook may not run on an earlier backup failure; keep a counted FAIL
    Check(r.code == 30 && Id(p) == trusted && Exists(p + ".bak"), "postcommit/real-reader-checkpoint-busy-reports-committed-not50", r.text);
    reader->Exec("ROLLBACK"); reader.reset();
}
int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    directory = (fs::u8path(argv[1]) / ("sqlite_identity_cli_" + std::to_string(OWN_PID()))).u8string();
    if (!fs::create_directory(fs::u8path(directory))) { std::printf("FAIL: preserve existing test directory\n"); return 1; }
    try { Parser(); ProvisionAndAlready(); WalReadOnly(); AdaptiveReadOnlyGuards(); Refusals(); Authority(); BackupFailures(); TransactionGuards(); CommittedCheckpointFailure(); }
    catch (const std::exception& error) { Check(false, "fixture/exception", error.what()); }
    backupcli::testing::SetAfterBackupCopyHook({});
    std::printf("sqlite_identity_cli_tests: %d passed, %d failed\n", passed, failed);
    if (!failed) fs::remove_all(fs::u8path(directory));
    return failed ? 1 : 0;
}
