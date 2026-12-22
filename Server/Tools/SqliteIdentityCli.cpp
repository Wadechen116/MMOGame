#include "SqliteIdentityCli.h"
#include "CappedOpen.h"
#include "Exp16UpgradeCli.h"
#include "sqlite3.h"

#include <exception>
#include <filesystem>
#include <map>
#include <memory>
#include <ostream>
#include <string>

namespace fs = std::filesystem;
namespace mmo::tools::identitycli {
namespace {
namespace offline = persist::offline;
using offline::OfflineStatus;
constexpr const char* kCreatedBy = "mmo_sqlite_identity/v1";

int Done(std::ostream& out, int code, const std::string& detail)
{
    out << "RESULT " << code << ": " << detail << '\n';
    return code;
}
bool Exists(const std::string& path)
{
    std::error_code error;
    return fs::exists(fs::symlink_status(fs::u8path(path), error)) || fs::exists(fs::u8path(path), error);
}
bool SourceExists(const std::string& path)
{
    std::error_code error;
    return fs::is_regular_file(fs::u8path(path), error) && !error;
}
bool PendingSidecar(const std::string& path)
{
    if (Exists(path + "-journal")) return true;
    std::error_code error;
    if (!Exists(path + "-wal")) return false;
    const auto bytes = fs::file_size(fs::u8path(path + "-wal"), error);
    return error || bytes != 0;
}
OfflineStatus Snapshot(persist::Database& db, const std::string& path, const deploy::FileDeployLock& lock,
                       const std::string& id, offline::IdentityV15Report& report)
{
    sqlite3* h = db.Handle();
    if (!h || !sqlite3_get_autocommit(h) || sqlite3_exec(h, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK)
        return OfflineStatus::Io;
    const auto status = offline::ValidateIdentityV15InTx(db, path, lock, id, &report);
    const bool ended = sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_get_autocommit(h);
    // Opening SQLite is lazy: inspect sidecars after the actual read transaction, not just immediately at open.
    const auto stable = ended ? offline::VerifyOfflineReadOnlySnapshot(db, path, lock) : OfflineStatus::Io;
    return ended && stable == OfflineStatus::Ok ? status : OfflineStatus::Io;
}
bool ConfigureMaintenance(persist::Database& db)
{
    sqlite3* h = db.Handle();
    if (!h || !sqlite3_get_autocommit(h) ||
        sqlite3_db_config(h, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) != SQLITE_OK ||
        sqlite3_exec(h, "PRAGMA synchronous=FULL", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
    sqlite3_stmt* statement = nullptr;
    const bool prepared = sqlite3_prepare_v2(h, "PRAGMA synchronous", -1, &statement, nullptr) == SQLITE_OK;
    const bool full = prepared && sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_int(statement, 0) == 2 &&
                      sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    return full;
}
bool Checkpoint(persist::Database& db)
{
    sqlite3_stmt* statement = nullptr;
    sqlite3* h = db.Handle();
    if (!h || !sqlite3_get_autocommit(h) ||
        sqlite3_prepare_v2(h, "PRAGMA wal_checkpoint(TRUNCATE)", -1, &statement, nullptr) != SQLITE_OK) {
        sqlite3_finalize(statement);
        return false;
    }
    const bool ok = sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_type(statement, 0) == SQLITE_INTEGER &&
                    sqlite3_column_int(statement, 0) == 0 && sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    return ok;
}
int Refusal(std::ostream& out, OfflineStatus status, const std::string& phase)
{
    const bool active = status == OfflineStatus::ActiveLeases || status == OfflineStatus::TransfersInFlight;
    return Done(out, active ? kExitRefusedInFlight : kExitNotChanged,
                phase + ": " + offline::ToString(status) + "; no identity written by this tool");
}
}  // namespace

int RunSqliteIdentityCli(const std::vector<std::string>& args, std::ostream& out, std::ostream& err)
{
    bool writeAttempted = false, committed = false;
    try {
        std::map<std::string, std::string> values;
        bool confirmed = false;
        for (std::size_t index = 0; index < args.size(); ++index) {
            const auto& key = args[index];
            if (key == "--i-have-stopped-all-servers") {
                if (confirmed) return Done(err, kExitUsage, "duplicate stop-all confirmation");
                confirmed = true;
            } else if (key == "--db" || key == "--db-instance-id" || key == "--backup-out") {
                if (values.count(key) || ++index == args.size() || args[index].empty() || args[index].rfind("--", 0) == 0)
                    return Done(err, kExitUsage, "missing/duplicate value for " + key);
                values[key] = args[index];
            } else {
                return Done(err, kExitUsage, "unknown argument: " + key);
            }
        }
        if (!confirmed || values.size() != 3 || !persist::ValidDbInstanceId(values["--db-instance-id"]))
            return Done(err, kExitUsage, "require --db existing15 --db-instance-id trusted8..64 --backup-out NEW --i-have-stopped-all-servers");
        const auto& path = values.at("--db");
        const auto& id = values.at("--db-instance-id");
        const auto& backup = values.at("--backup-out");
        if (!SourceExists(path)) return Done(out, kExitNotChanged, "existing regular schema15 database is required; no identity written");
        if (Exists(path + "-journal")) return Done(out, kExitNotChanged, "journal present; recover offline before provisioning, no identity written");
        deploy::LockStatus lockStatus;
        std::string error;
        auto lock = deploy::FileDeployLock::Acquire(path, deploy::LockMode::Exclusive, lockStatus, error);
        if (!lock) return Done(out, lockStatus == deploy::LockStatus::Busy ? kExitLockBusy : kExitNotChanged,
                               "exclusive deployment lock not acquired: " + error);
        std::unique_ptr<persist::Database> db;
        auto status = offline::OpenOfflineReadOnly(path, *lock, db);
        if (status != OfflineStatus::Ok) return Refusal(out, status, "offline open refused");
        offline::IdentityV15Report before;
        status = Snapshot(*db, path, *lock, id, before);
        if (status == OfflineStatus::AlreadyMigrated)
            return Done(out, kExitAlready, "actual schema15 and configured identity already verified; no DB/WAL/checkpoint/backup writes (deployment lock file may exist)");
        if (status != OfflineStatus::Ok) return Refusal(out, status, "read-only preflight refused before checkpoint/backup");
        // This check intentionally follows the truthful same-ID verdict: an old backup is ignored on rerun.
        if (Exists(backup)) return Done(err, kExitUsage, "--backup-out exists; never overwritten; no identity written");
        std::error_code sourceError, backupError;
        const auto canonicalSource = fs::weakly_canonical(fs::u8path(path), sourceError);
        const auto canonicalBackup = fs::weakly_canonical(fs::u8path(backup), backupError);
        if (sourceError || backupError || canonicalSource == canonicalBackup)
            return Done(err, kExitUsage, "--backup-out must be a different resolvable path; no identity written");
        db.reset();  // read-only close cannot checkpoint a WAL on an ALREADY/refusal path
        status = offline::OpenOffline(path, *lock, db);
        if (status != OfflineStatus::Ok) return Refusal(out, status, "writable maintenance reopen refused");
        if (!ConfigureMaintenance(*db))
            return Done(out, kExitNotChanged, "could not configure verified synchronous=FULL/no-close-checkpoint maintenance; identity not written");
        offline::IdentityV15Report latest;
        status = Snapshot(*db, path, *lock, id, latest);
        if (status != OfflineStatus::Ok) return Refusal(out, status, "target changed before explicit checkpoint; identity not written");
        before = latest;
        if (!Checkpoint(*db)) return Done(out, kExitBackupFailed, "pre-backup checkpoint failed; identity not written; physical WAL maintenance may have occurred");
        db.reset();
        if (PendingSidecar(path)) return Done(out, kExitBackupFailed, "WAL/journal remains after checkpoint+close; identity not written");
        exp16cli::SqliteBackupEvidence evidence;
        if (!exp16cli::CreateVerifiedSqliteBackup(path, backup, *lock, before.state, evidence, error))
            return Done(out, kExitBackupFailed, "verified backup failed: " + error + "; identity not written; checkpoint maintenance may have occurred");
        out << "verified pre-identity backup: " << backup << " sha256 " << evidence.sha256 << " (" << evidence.bytes << " bytes)\n";
        status = offline::OpenOffline(path, *lock, db);
        if (status != OfflineStatus::Ok) return Refusal(out, status, "reopen after verified backup refused");
        if (!ConfigureMaintenance(*db))
            return Done(out, kExitNotChanged, "could not configure verified synchronous=FULL/no-close-checkpoint after backup; identity not written");
        writeAttempted = true;
        status = offline::WriteIdentity(*db, path, *lock, id, kCreatedBy, offline::IdentityWritePolicy::QuiescentExistingV15);
        if (status == OfflineStatus::Io) {
            db.reset();  // never infer rollback from an I/O outcome or reuse an uncertain transaction
            auto opened = offline::OpenOfflineReadOnly(path, *lock, db);
            offline::IdentityV15Report observed;
            const auto probe = opened == OfflineStatus::Ok ? Snapshot(*db, path, *lock, id, observed) : opened;
            if (probe == OfflineStatus::AlreadyMigrated)
                return Done(out, kExitUnknown, "write reported I/O and matching identity is visible, but durable commit outcome is not proven; backup retained; operator review required");
            if (probe == OfflineStatus::Ok)
                return Done(out, kExitNotChanged, "write reported I/O; fresh locked snapshot proves schema15 identity remains empty; backup retained; checkpoint maintenance may have occurred");
            return Done(out, kExitUnknown, "identity write outcome cannot be proven; do not retry/restore blindly; backup retained");
        }
        if (status != OfflineStatus::Ok) return Refusal(out, status, "strict transaction refused after backup; backup retained");
        committed = true;
        if (!Checkpoint(*db)) return Done(out, kExitCommittedCleanupFailed, "identity committed at schema15 but post-commit checkpoint failed; retain WAL and verified backup");
        offline::IdentityV15Report after;
        if (Snapshot(*db, path, *lock, id, after) != OfflineStatus::AlreadyMigrated)
            return Done(out, kExitCommittedCleanupFailed, "identity commit succeeded but exact post-state verification failed; backup retained; operator review required");
        return Done(out, kExitOk, "identity committed and verified at schema15; db_instance_id=" + id + "; created_by=" + kCreatedBy +
                                  "; backup_sha256=" + evidence.sha256 + "; schema16 upgrade was not performed");
    } catch (const std::exception& error) {
        return Done(err, committed ? kExitCommittedCleanupFailed : writeAttempted ? kExitUnknown : kExitNotChanged,
                    std::string("operator tool error: ") + error.what());
    }
}
}  // namespace mmo::tools::identitycli
