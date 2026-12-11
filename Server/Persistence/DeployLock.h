#pragma once
// Offline deployment exclusion lock (v15 phase 3 design R4 §7). STANDALONE module: not yet wired into any server,
// tool or store Open path; that wiring is a later phase-3 step.
//
// Protocol (every opener of a database follows it, with no exceptions and no alternative path):
//   1. Acquire the deployment lock for the database BEFORE the first database open:
//        servers / tools that read or write the DB  -> AcquireShared   (held for the whole process lifetime)
//        migrator / offline backup or restore tool  -> AcquireExclusive
//   2. Open the database; use it; close every database handle.
//   3. Release the lock (destroy the object) only after the last database handle is closed.
//   Acquisition is fail-fast and non-blocking. Busy -> refuse to start ("deployment in progress" for a server,
//   "servers running" for the migrator). No waiting, no queueing, no lock stealing; there is only one resource.
//
// SQLite: the one resource is the file `<canonical db path>.deploy.lock`. It is created when missing and is NEVER
// deleted; its existence and contents mean nothing, only the OS lock on it does. Deleting it while held is operator
// error (two processes could then lock different files). After the OS lock is granted, Acquire re-checks that the
// path still names the locked file (Linux: lstat st_dev+st_ino vs fstat; Windows: reopen without following reparse
// points, compare volume serial number + 128-bit FILE_ID_INFO file id) and fails with Error, releasing the lock, on
// a mismatch or if the path is gone. This narrows the replace race during Acquire only; a delete or replace AFTER
// Acquire returns is not detected and remains unsupported operator error.
//   Windows: CreateFileW(OPEN_ALWAYS, share read|write|delete) + LockFileEx(byte 0, length 1, LOCKFILE_FAIL_IMMEDIATELY
//            [| LOCKFILE_EXCLUSIVE_LOCK]). Linux/POSIX: open(O_RDWR|O_CREAT|O_CLOEXEC|O_NOFOLLOW) + flock(LOCK_SH|LOCK_EX
//            | LOCK_NB). flock, NOT fcntl: fcntl record locks are per process and are dropped when the process closes
//            ANY descriptor of the file; flock belongs to the open file description. Released on destruction, or by
//            the OS when the process exits or crashes.
//
// Canonical identity: the DB path is canonicalized (symlinks and, on Windows, junctions / 8.3 names / case resolved
// through the OS) so every symlink alias of one database maps to one lock file. UNSUPPORTED and refused where
// detectable (LockStatus::Unsupported):
//   - hardlink aliases: a DB file or lock file with more than one link (one inode, several unrelated paths);
//   - a lock file that is itself a symlink / reparse point, or not a regular file;
//   - network or cross-OS file systems: Linux 9p (WSL /mnt/c drvfs), NFS, CIFS/SMB, Ceph, AFS; Windows remote drives
//     and UNC paths. A Linux process and a Windows process using one database at the same time is unsupported, and
//     no claim is made that drvfs or a network share carries these locks across the OS boundary.
//   Undetectable aliases (e.g. bind mounts, the same share mounted under two names) are equally unsupported.
//   Windows file names whose Win32 normalization differs from the literal text are refused (Unsupported) rather
//   than guessed: a final component with a trailing dot or space, a DOS device name (CON, PRN, AUX, NUL, COM0-9,
//   LPT0-9, CONIN$, CONOUT$, CLOCK$, also with an extension), invalid characters (<>:"|?* , controls; ':' would be
//   an alternate data stream), and \\?\ / \\.\ namespace prefixes. A missing DB whose final entry exists as a
//   dangling symlink / reparse point is refused with Error on both OSes. Case differences in a missing name map to
//   the same lock file through the case-insensitive open (per-directory case-sensitive NTFS treats them as distinct
//   names, exactly as SQLite's open does).
//
// PostgreSQL: a dedicated, non-pooled libpq session holds pg_try_advisory_lock_shared(K) / pg_try_advisory_lock(K),
// K = a fixed 64-bit "MMOGame deployment" constant mixed with db_instance_id. The lock lives exactly as long as that
// session. The session is never reconnected: once it drops, ownership is LOST for good and CheckHealthy() reports it
// (fail closed); the owner must stop using the database. A transaction-mode pooler would break session locks and is
// forbidden; CheckHealthy() also fails if the backend pid changes.
//
// No claim is made about older binaries that do not take this lock, or about rolling upgrades mixing such binaries.
#include <cstdint>
#include <memory>
#include <string>

namespace mmo::deploy {

enum class LockMode { Shared, Exclusive };

enum class LockStatus {
    Acquired,
    Busy,         // held by someone else in a conflicting mode (refuse, do not wait)
    Unsupported,  // hardlink alias, symlinked lock file, network / cross-OS file system, ...
    Error,        // I/O or connection failure
};

const char* ToString(LockStatus s);

// Canonical identity of the lock resource for a SQLite database path: `<canonical db path>.deploy.lock` (UTF-8).
// The database file need not exist yet (its directory must). Fails with Unsupported/Error as described above.
LockStatus CanonicalLockPath(const std::string& dbPath, std::string& lockPath, std::string& error);

class FileDeployLock {
public:
    // Non-blocking. On success returns the held lock and status Acquired; otherwise nullptr with status/error set.
    static std::unique_ptr<FileDeployLock> Acquire(const std::string& dbPath, LockMode mode, LockStatus& status,
                                                   std::string& error);
    ~FileDeployLock();  // releases the lock (the file is kept)
    FileDeployLock(const FileDeployLock&) = delete;
    FileDeployLock& operator=(const FileDeployLock&) = delete;

    LockMode Mode() const { return mode_; }
    const std::string& LockPath() const { return lockPath_; }

private:
    FileDeployLock(intptr_t h, LockMode m, std::string p) : handle_(h), mode_(m), lockPath_(std::move(p)) {}
    intptr_t handle_;  // POSIX fd or Windows HANDLE
    LockMode mode_;
    std::string lockPath_;
};

inline std::unique_ptr<FileDeployLock> AcquireShared(const std::string& dbPath, LockStatus& s, std::string& e)
{
    return FileDeployLock::Acquire(dbPath, LockMode::Shared, s, e);
}
inline std::unique_ptr<FileDeployLock> AcquireExclusive(const std::string& dbPath, LockStatus& s, std::string& e)
{
    return FileDeployLock::Acquire(dbPath, LockMode::Exclusive, s, e);
}

namespace testing {
// TEST SEAM ONLY: called by FileDeployLock::Acquire with the lock path after the OS lock is granted and before the
// path-identity re-check (lets a test swap the file in that window). Null by default; never set in production.
using AfterLockHook = void (*)(const std::string& lockPath);
void SetAfterLockHook(AfterLockHook hook);
}

// Advisory key for a PostgreSQL database identity (fixed constant mixed with db_instance_id; deterministic).
int64_t PgDeployLockKey(const std::string& dbInstanceId);

#ifdef MMO_DEPLOY_LOCK_HAVE_PG
class PgDeployLock {
public:
    // conninfo: libpq key=value form WITHOUT a password (libpq reads PGPASSWORD / PGPASSFILE). Opens its own dedicated
    // session; non-blocking (pg_try_*). Error messages never contain the conninfo.
    static std::unique_ptr<PgDeployLock> Acquire(const std::string& conninfo, const std::string& dbInstanceId,
                                                 LockMode mode, LockStatus& status, std::string& error);
    ~PgDeployLock();  // unlocks and closes the session (closing alone also releases)
    PgDeployLock(const PgDeployLock&) = delete;
    PgDeployLock& operator=(const PgDeployLock&) = delete;

    // Round-trips to the server and verifies this session still owns the lock. Any failure (connection lost,
    // backend changed, lock not granted) marks ownership LOST permanently: every later call returns false too.
    bool CheckHealthy(std::string& error);
    // v15 phase 3 C2: the lock session's own binding B0 (current_database(), coalesce(host(inet_server_addr()),
    // 'unix'), inet_server_port()). One round trip on this session; false on any failure (no state change).
    bool ServerBinding(std::string& db, std::string& addr, int& port);
    bool Lost() const { return lost_; }
    int BackendPid() const { return pid_; }
    int64_t Key() const { return key_; }
    LockMode Mode() const { return mode_; }

private:
    PgDeployLock(void* c, LockMode m, int64_t k, int pid) : conn_(c), mode_(m), key_(k), pid_(pid) {}
    void* conn_;  // PGconn*
    LockMode mode_;
    int64_t key_;
    int pid_;
    bool lost_ = false;
};

inline std::unique_ptr<PgDeployLock> AcquirePgShared(const std::string& ci, const std::string& id, LockStatus& s,
                                                     std::string& e)
{
    return PgDeployLock::Acquire(ci, id, LockMode::Shared, s, e);
}
inline std::unique_ptr<PgDeployLock> AcquirePgExclusive(const std::string& ci, const std::string& id, LockStatus& s,
                                                        std::string& e)
{
    return PgDeployLock::Acquire(ci, id, LockMode::Exclusive, s, e);
}
#endif

} // namespace mmo::deploy
