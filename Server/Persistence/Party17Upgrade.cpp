// Schema17 explicit offline SQLite upgrade 16 -> 17 with a verified backup. See Party17Upgrade.h.
#include "Party17Upgrade.h"

#include "CappedOpen.h"
#include "DeployLock.h"
#include "Exp16UpgradeCli.h"
#include "Persistence.h"

#include "sqlite3.h"

#include <filesystem>
#include <memory>

namespace mmo::persist::party17upgrade {

namespace fs = std::filesystem;
using offline::OfflineStatus;

namespace {
bool Exists(const std::string& p) { std::error_code ec; return fs::exists(fs::u8path(p), ec); }
std::uintmax_t SizeOr0(const std::string& p)
{
    std::error_code ec;
    const auto n = fs::file_size(fs::u8path(p), ec);
    return ec ? 0 : n;
}
Result Done(int code, std::string why)
{
    Result r;
    r.code = code;
    r.detail = std::move(why);
    return r;
}
}  // namespace

Result RunSqliteParty17Upgrade(const std::string& db, const std::string& backupOut, const std::string& migratedBy,
                               const claims::ExpiredClaimOptions& claimOptions)
{
    if (migratedBy.empty() || migratedBy.size() > 200) return Done(kUsage, "migratedBy must be 1..200 chars");
    if (!Exists(db)) return Done(kUsage, "database does not exist");
    if (backupOut.empty() || Exists(backupOut)) return Done(kUsage, "backup path empty or already exists (never overwritten)");
    {
        std::error_code e1, e2;
        const auto a = fs::weakly_canonical(fs::u8path(db), e1), b = fs::weakly_canonical(fs::u8path(backupOut), e2);
        if (e1 || e2 || a == b) return Done(kUsage, "backup must be a different, resolvable path");
    }
    deploy::LockStatus ls = deploy::LockStatus::Error;
    std::string e;
    auto lock = deploy::FileDeployLock::Acquire(db, deploy::LockMode::Exclusive, ls, e);
    if (!lock) return Done(ls == deploy::LockStatus::Busy ? kLockBusy : kNotChanged, std::string("exclusive lock: ") + deploy::ToString(ls) + " " + e);

    offline::DbState state;
    claims::Input claimed;
    bool claimsScanned = false;
    // Every exit after the ticket read reports the claimed ids it saw (the exclusive lock keeps the set stable).
    auto seen = [&](Result r) {
        r.claimsScanned = claimsScanned;
        r.claimedTickets = claims::ClaimedIds(claimed);
        return r;
    };
    {
        std::unique_ptr<Database> h;
        OfflineStatus s = offline::OpenOffline(db, *lock, h);
        if (s != OfflineStatus::Ok) return Done(kNotChanged, std::string("offline open: ") + offline::ToString(s));
        s = offline::ReadState(*h, db, *lock, state);
        if (s != OfflineStatus::Ok && !(s == OfflineStatus::NewerThanBuild && state.version == kV17Schema))
            return Done(kNotChanged, std::string("read state: ") + offline::ToString(s));
        if (state.version == kV17Schema) {  // decided BEFORE checkpoint/backup: nothing changes
            const OfflineStatus v = offline::VerifyParty17(*h, db, *lock);
            return v == OfflineStatus::Ok ? Done(kAlreadyMigrated, "genuine schema 17; nothing changed")
                                          : Done(kNotChanged, std::string("schema 17 tag is not a genuine v17: ") + offline::ToString(v));
        }
        if (state.version != kV16Schema) return Done(kNotChanged, "schema " + std::to_string(state.version) + " is not 16");
        const OfflineStatus v16 = offline::VerifyExp16(*h, db, *lock);
        if (v16 != OfflineStatus::Ok) return Done(kNotChanged, std::string("not a genuine v16: ") + offline::ToString(v16));
        if (claimOptions.invalidateExpiredClaims) {
            claims::Plan plan;
            claimsScanned = offline::InspectExpiredClaims(*h, db, *lock, claimed, plan) == OfflineStatus::Ok;
        }
        if (sqlite3_exec(h->Handle(), "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr) != SQLITE_OK)
            return seen(Done(kBackupFailed, "checkpoint before backup failed"));
    }  // closed; the exclusive lock is still held
    if (SizeOr0(db + "-wal") > 0 || Exists(db + "-journal")) return seen(Done(kBackupFailed, "-wal/-journal remained after checkpoint+close"));

    tools::exp16cli::SqliteBackupEvidence ev;
    std::string be;
    if (!tools::exp16cli::CreateVerifiedSqliteBackup(db, backupOut, *lock, state, ev, be)) return seen(Done(kBackupFailed, "backup: " + be));

    std::unique_ptr<Database> h;
    OfflineStatus s = offline::OpenOffline(db, *lock, h);
    if (s != OfflineStatus::Ok) return seen(Done(kNotChanged, std::string("offline reopen: ") + offline::ToString(s)));
    std::string why;
    std::vector<std::string> invalidated;
    s = offline::MigrateV16ToV17(*h, db, *lock, migratedBy, ev.sha256, &why, claimOptions, &invalidated);
    Result r;
    r.backupSha256 = ev.sha256;
    r.backupBytes = ev.bytes;
    r.code = s == OfflineStatus::Ok ? kOk : s == OfflineStatus::AlreadyMigrated ? kAlreadyMigrated : kNotChanged;
    r.refusedInFlight = s == OfflineStatus::ActiveLeases || s == OfflineStatus::TransfersInFlight;
    r.claimIntegrity = s == OfflineStatus::ClaimIntegrity;
    if (s == OfflineStatus::Ok) r.invalidatedClaims = std::move(invalidated);
    r.detail = std::string(offline::ToString(s)) + (why.empty() ? "" : ": " + why);
    return seen(std::move(r));
}

}  // namespace mmo::persist::party17upgrade
