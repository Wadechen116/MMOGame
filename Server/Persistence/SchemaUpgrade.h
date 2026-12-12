#pragma once
// C3f (R-09): explicit, backed-up SQLite schema upgrade 14 -> 15 (`MMOGameServer --upgrade-schema <db>
// --backup-dir <dir>`). A default open never upgrades (Persistence.h: SchemaUpgradeRequired).
//
// THIS IS A SCHEMA GATE ONLY. It is NOT the ownership gate: who may open / own a database (C3d / C4) is still open
// work, and nothing here claims to provide it.
//
// Order (every step must succeed, else exit non-zero; the source stays byte-identical at schema 14 and any partial
// backup file is KEPT for the operator):
//   1. backup directory is opened and HELD, and is PRIVATE on that handle; the backup name does not exist;
//   2. C1 offline EXCLUSIVE deployment lock on the source; the source must have NO -wal/-shm/-journal (checked before
//      any sqlite open: opening would create/recover the -shm); offline::OpenOffline + ReadState (must be exactly 14);
//   3. the backup file is created EXCLUSIVELY (POSIX O_CREAT|O_EXCL|O_NOFOLLOW 0600, Windows CREATE_NEW) and its
//      typed identity recorded (st_dev + st_ino, or volume serial + 128-bit file id);
//   4. VACUUM INTO the backup on the same locked handle (the held directory's path identity is re-verified right
//      before and right after); fsync the backup and its directory; verify the backup through its own exclusive lock
//      on a TRUE read-only handle (SQLITE_OPEN_READONLY, immutable=1): integrity_check == ok, user_version == 14, and a full logical
//      SHA-256 digest (schema + every row of every table) equal to the source's;
//   5. the backup path still names the created file (identity unchanged); the directory identity again before 6;
//   6. offline::MigrateV14ToV15 on the SAME locked handle (it re-verifies CheckLockAndHandle);
//   7. prints the backup path and its digest.
//
// Private directory:
//   POSIX:   lstat + open(O_DIRECTORY|O_NOFOLLOW) held, fstat: a directory, not a symlink; owned by the effective uid; (mode & 077) == 0.
//   Windows: held CreateFileW(BACKUP_SEMANTICS|OPEN_REPARSE_POINT, no FILE_SHARE_DELETE: cannot be renamed while
//            held), checks on that handle: not a reparse point (symlink / junction / mount point); a directory; owner SID == the current user; a
//            DACL is present; every ACCESS_ALLOWED ACE (inherit-only ones included) that grants any write / create /
//            delete / WRITE_DAC / WRITE_OWNER / GENERIC_WRITE / GENERIC_ALL right must belong to the current user,
//            SYSTEM (S-1-5-18), BUILTIN\Administrators (S-1-5-32-544) or CREATOR OWNER (S-1-3-0). Anything else
//            (Everyone, Users, Authenticated Users, any other user or group) is refused, as is any other allow-ACE
//            type. SCOPE: SYSTEM and Administrators are trusted (they can take any file on the machine anyway); read
//            access by others is NOT refused on Windows (the check is about tampering with the backup).
#include <string>

namespace mmo::persist::upgrade {

struct SqliteUpgradeArgs {
    std::string db;            // source database path (UTF-8)
    std::string backupDir;     // existing private directory
    std::string backupName;    // optional file name inside backupDir (default <db name>.v14-backup-<UTC time>.db)
    std::string dbInstanceId;  // optional identity for the v15 row (default: the existing v14 row, else generated)
};

// Runs the whole sequence above. Returns the process exit code (0 = upgraded; 1 = refused / failed). Progress and
// errors go to stdout; `backupPath` / `digestHex` are set once known.
int RunSqliteUpgrade(const SqliteUpgradeArgs& args, std::string& backupPath, std::string& digestHex);

// True when `dir` is a private directory as defined above; otherwise false with a reason.
bool CheckPrivateDirectory(const std::string& dir, std::string& why);
// Creates a NEW private directory (POSIX mode 0700; Windows protected DACL granting only the current user).
bool CreatePrivateDirectory(const std::string& dir, std::string& why);

}  // namespace mmo::persist::upgrade
