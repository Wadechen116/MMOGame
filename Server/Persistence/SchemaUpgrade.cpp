#include "SchemaUpgrade.h"
#include "CappedOpen.h"
#include "Crypto.h"
#include "DeployLock.h"
#include "sqlite3.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace mmo::persist::upgrade {
namespace {
namespace fs = std::filesystem;

// ---------------- typed file identity of the backup ----------------
struct FileId {
#ifdef _WIN32
    ULONGLONG volume = 0;
    FILE_ID_128 id{};
#else
    dev_t dev = 0;
    ino_t ino = 0;
#endif
    bool operator==(const FileId& o) const
    {
#ifdef _WIN32
        return volume == o.volume && std::memcmp(&id, &o.id, sizeof(id)) == 0;
#else
        return dev == o.dev && ino == o.ino;
#endif
    }
};

#ifdef _WIN32
std::wstring W(const std::string& u8) { return fs::u8path(u8).wstring(); }

bool HandleId(HANDLE h, FileId& out)
{
    FILE_ID_INFO info{};
    if (!GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof(info))) return false;
    out.volume = info.VolumeSerialNumber;
    out.id = info.FileId;
    return true;
}

// Owns the exclusively created backup file (kept open until the end so its identity stays observable).
struct BackupFile {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~BackupFile() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    bool Create(const std::string& path, FileId& id, std::string& why)
    {
        h = CreateFileW(W(path).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            why = GetLastError() == ERROR_FILE_EXISTS ? "backup file already exists (never overwritten)"
                                                       : "cannot create the backup file exclusively";
            return false;
        }
        if (!HandleId(h, id)) { why = "cannot read the backup file identity"; return false; }
        return true;
    }
    bool Sync() { return FlushFileBuffers(h) != 0; }
};

bool PathId(const std::string& path, FileId& out, std::string& why)
{
    HANDLE p = CreateFileW(W(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (p == INVALID_HANDLE_VALUE) { why = "backup path no longer opens"; return false; }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    const bool ok = GetFileInformationByHandleEx(p, FileAttributeTagInfo, &tag, sizeof(tag)) &&
                    !(tag.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) && HandleId(p, out);
    CloseHandle(p);
    if (!ok) why = "backup path is not the regular file that was created";
    return ok;
}

bool SyncDirectory(const std::string& dir)
{
    // Directory handle opened for write with backup semantics: FlushFileBuffers flushes its metadata (NTFS).
    HANDLE d = CreateFileW(W(dir).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (d == INVALID_HANDLE_VALUE) return false;
    const bool ok = FlushFileBuffers(d) != 0;
    CloseHandle(d);
    return ok;
}

struct CurrentUser {
    std::vector<unsigned char> buf;
    PSID Sid() const { return buf.empty() ? nullptr : reinterpret_cast<const TOKEN_USER*>(buf.data())->User.Sid; }
    bool Load()
    {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
        DWORD n = 0;
        GetTokenInformation(tok, ::TokenUser, nullptr, 0, &n);
        buf.resize(n ? n : 1);
        const bool ok = n && GetTokenInformation(tok, ::TokenUser, buf.data(), n, &n);
        CloseHandle(tok);
        return ok;
    }
};
#else
// Owns the exclusively created backup file (kept open until the end so its identity stays observable).
struct BackupFile {
    int fd = -1;
    ~BackupFile() { if (fd >= 0) close(fd); }
    bool Create(const std::string& path, FileId& id, std::string& why)
    {
        fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) {
            why = errno == EEXIST ? "backup file already exists (never overwritten)" : "cannot create the backup file exclusively";
            return false;
        }
        struct stat st {};
        if (fstat(fd, &st) != 0) { why = "cannot read the backup file identity"; return false; }
        id.dev = st.st_dev;
        id.ino = st.st_ino;
        return true;
    }
    bool Sync() { return fsync(fd) == 0; }
};

bool PathId(const std::string& path, FileId& out, std::string& why)
{
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        why = "backup path is not the regular single-link file that was created";
        return false;
    }
    out.dev = st.st_dev;
    out.ino = st.st_ino;
    return true;
}

#endif

// ---------------- logical digest ----------------
// SHA-256 chained over a canonical serialization: user_version, every sqlite_schema row (ordered), then every row of
// every table (sqlite_sequence included) ordered by all columns. Each value is type-tagged and length-prefixed.
class Digest {
public:
    void Add(const void* p, size_t n)
    {
        buf_.insert(buf_.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
        if (buf_.size() >= (1u << 20)) Flush();
    }
    void AddU64(uint64_t v) { uint8_t b[8]; for (int i = 0; i < 8; ++i) b[i] = uint8_t(v >> (56 - 8 * i)); Add(b, 8); }
    void AddText(const std::string& s) { AddU64(s.size()); Add(s.data(), s.size()); }
    std::string Hex()
    {
        Flush();
        return crypto::ToHex(state_.data(), state_.size());
    }

private:
    void Flush()
    {
        std::vector<uint8_t> in(state_);
        in.insert(in.end(), buf_.begin(), buf_.end());
        state_ = crypto::Sha256(in.data(), in.size());
        buf_.clear();
    }
    std::vector<uint8_t> state_ = std::vector<uint8_t>(32, 0);
    std::vector<uint8_t> buf_;
};

std::string Quote(const std::string& id)
{
    std::string q = "\"";
    for (char c : id) { q += c; if (c == '"') q += '"'; }
    return q + "\"";
}

bool AddRows(sqlite3* h, const std::string& sql, Digest& d, int64_t* rows = nullptr)
{
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
    int rc;
    int64_t n = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        ++n;
        const int cols = sqlite3_column_count(st);
        d.AddU64(uint64_t(cols));
        for (int i = 0; i < cols; ++i) {
            const int t = sqlite3_column_type(st, i);
            const uint8_t tag = uint8_t(t);
            d.Add(&tag, 1);
            if (t == SQLITE_INTEGER) d.AddU64(uint64_t(sqlite3_column_int64(st, i)));
            else if (t == SQLITE_FLOAT) { double v = sqlite3_column_double(st, i); uint64_t u; std::memcpy(&u, &v, 8); d.AddU64(u); }
            else if (t != SQLITE_NULL) {
                const void* p = t == SQLITE_BLOB ? sqlite3_column_blob(st, i) : static_cast<const void*>(sqlite3_column_text(st, i));
                const int len = sqlite3_column_bytes(st, i);
                d.AddU64(uint64_t(len));
                if (len) d.Add(p, size_t(len));
            }
        }
    }
    sqlite3_finalize(st);
    if (rows) *rows = n;
    return rc == SQLITE_DONE;
}

bool Exec(sqlite3* h, const char* sql) { return sqlite3_exec(h, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

// One read transaction: user_version + schema + all rows. `rowsTotal` = sum of table row counts.
bool LogicalDigest(sqlite3* h, std::string& hex, int& userVersion, int64_t& rowsTotal)
{
    if (!Exec(h, "BEGIN")) return false;
    struct End { sqlite3* h; ~End() { sqlite3_exec(h, "ROLLBACK", nullptr, nullptr, nullptr); } } end{h};
    Digest d;
    sqlite3_stmt* st = nullptr;
    userVersion = -1;
    if (sqlite3_prepare_v2(h, "PRAGMA user_version", -1, &st, nullptr) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
        userVersion = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    if (userVersion < 0) return false;
    d.AddU64(uint64_t(userVersion));
    if (!AddRows(h, "SELECT type, name, tbl_name, sql FROM sqlite_schema ORDER BY type, name", d)) return false;
    std::vector<std::string> tables;
    if (sqlite3_prepare_v2(h, "SELECT name FROM sqlite_schema WHERE type = 'table' ORDER BY name", -1, &st, nullptr) != SQLITE_OK)
        return false;
    while (sqlite3_step(st) == SQLITE_ROW) tables.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)));
    sqlite3_finalize(st);
    rowsTotal = 0;
    for (const auto& t : tables) {
        // Column count for a full ORDER BY (every column, so the order is total even without a rowid).
        int cols = 0;
        if (sqlite3_prepare_v2(h, ("SELECT * FROM " + Quote(t) + " LIMIT 0").c_str(), -1, &st, nullptr) != SQLITE_OK) return false;
        cols = sqlite3_column_count(st);
        sqlite3_finalize(st);
        std::string order;
        for (int i = 1; i <= cols; ++i) order += (i > 1 ? "," : "") + std::to_string(i);
        d.AddText(t);
        int64_t n = 0;
        if (!AddRows(h, "SELECT * FROM " + Quote(t) + (cols ? " ORDER BY " + order : std::string()), d, &n)) return false;
        d.AddU64(uint64_t(n));
        rowsTotal += n;
    }
    hex = d.Hex();
    return true;
}

bool IntegrityOk(sqlite3* h)
{
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(h, "PRAGMA integrity_check", -1, &st, nullptr) != SQLITE_OK) return false;
    bool ok = sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0) &&
              std::strcmp(reinterpret_cast<const char*>(sqlite3_column_text(st, 0)), "ok") == 0 && sqlite3_step(st) == SQLITE_DONE;
    sqlite3_finalize(st);
    return ok;
}

std::string UtcStamp()
{
    std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char b[32];
    std::strftime(b, sizeof(b), "%Y%m%dT%H%M%SZ", &tm);
    return b;
}

int Fail(const std::string& msg)
{
    std::printf("[UPGRADE] FAILED: %s\n", msg.c_str());
    return 1;
}

// Test seam: value of an environment variable ("" when unset). Only tests set the MMO_TEST_UPGRADE_* variables; they
// can only make the tool fail or attempt an attack it must detect (never skip a check).
std::string TestEnv(const char* name)
{
#ifdef _WIN32
    char* v = nullptr;
    size_t n = 0;
    if (_dupenv_s(&v, &n, name) != 0 || !v) return {};
    std::string s(v);
    std::free(v);
    return s;
#else
    const char* v = std::getenv(name);
    return v ? v : "";
#endif
}

// The checked backup directory, HELD open for the whole run (anchor, reviewer C3F-P02). The privacy checks run on the
// held handle (not on a path that could be swapped afterwards) and SamePath() re-verifies that the directory path
// still names exactly the held directory; RunSqliteUpgrade calls it after the create, right before and right after
// VACUUM INTO (which opens the backup by name), and again before the migration.
//   POSIX: open(O_DIRECTORY|O_NOFOLLOW) + fstat (owner, mode); the backup is created with openat(dirfd, O_EXCL).
//   Windows: CreateFileW(FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT) WITHOUT FILE_SHARE_DELETE, so the
//   held directory cannot be renamed or deleted while held; owner/DACL read from the handle (GetSecurityInfo).
class HeldDir {
public:
    ~HeldDir()
    {
#ifdef _WIN32
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
#else
        if (fd_ >= 0) close(fd_);
#endif
    }
    bool Open(const std::string& dir, std::string& why);
    bool SamePath(std::string& why) const;
    bool CreateExclusive(const std::string& name, BackupFile& bf, FileId& id, std::string& why) const;
    bool Sync() const;

private:
    std::string path_;
    FileId id_;
#ifdef _WIN32
    HANDLE h_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

#ifdef _WIN32
bool CheckSecurity(PSID owner, PACL dacl, std::string& why)
{
    CurrentUser me;
    if (!me.Load()) { why = "cannot read the current user"; return false; }
    if (!owner || !EqualSid(owner, me.Sid())) { why = "backup directory is not owned by the current user"; return false; }
    if (!dacl) { why = "backup directory has no DACL (everyone has full access)"; return false; }
    BYTE sysBuf[SECURITY_MAX_SID_SIZE], admBuf[SECURITY_MAX_SID_SIZE], coBuf[SECURITY_MAX_SID_SIZE];
    DWORD n1 = sizeof(sysBuf), n2 = sizeof(admBuf), n3 = sizeof(coBuf);
    if (!CreateWellKnownSid(WinLocalSystemSid, nullptr, sysBuf, &n1) ||
        !CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admBuf, &n2) ||
        !CreateWellKnownSid(WinCreatorOwnerSid, nullptr, coBuf, &n3)) {
        why = "cannot build well-known SIDs";
        return false;
    }
    const ACCESS_MASK kWrite = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD |
                               DELETE | WRITE_DAC | WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
        void* ace = nullptr;
        if (!GetAce(dacl, i, &ace)) { why = "cannot read an ACE"; return false; }
        const auto* hdr = static_cast<const ACE_HEADER*>(ace);
        if (hdr->AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (hdr->AceType != ACCESS_ALLOWED_ACE_TYPE) { why = "backup directory has an unsupported allow-ACE type"; return false; }
        const auto* a = static_cast<const ACCESS_ALLOWED_ACE*>(ace);
        if (!(a->Mask & kWrite)) continue;
        PSID sid = const_cast<DWORD*>(&a->SidStart);
        if (EqualSid(sid, me.Sid()) || EqualSid(sid, sysBuf) || EqualSid(sid, admBuf) || EqualSid(sid, coBuf)) continue;
        LPWSTR s = nullptr;
        std::string name = "another principal";
        if (ConvertSidToStringSidW(sid, &s)) {
            name.clear();
            for (const wchar_t* p = s; *p; ++p) name += char(*p);
            LocalFree(s);
        }
        why = "backup directory grants write/create/delete to " + name + " (not private)";
        return false;
    }
    return true;
}

bool DirIdOfPath(const std::string& dir, FileId& out)
{
    HANDLE p = CreateFileW(W(dir).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (p == INVALID_HANDLE_VALUE) return false;
    FILE_ATTRIBUTE_TAG_INFO tag{};
    const bool ok = GetFileInformationByHandleEx(p, FileAttributeTagInfo, &tag, sizeof(tag)) &&
                    !(tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    HandleId(p, out);
    CloseHandle(p);
    return ok;
}

bool HeldDir::Open(const std::string& dir, std::string& why)
{
    path_ = dir;
    const DWORD attr = GetFileAttributesW(W(dir).c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) { why = "backup directory does not exist"; return false; }
    h_ = CreateFileW(W(dir).c_str(), READ_CONTROL | FILE_READ_ATTRIBUTES | FILE_TRAVERSE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) { why = "cannot open (hold) the backup directory"; return false; }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    if (!GetFileInformationByHandleEx(h_, FileAttributeTagInfo, &tag, sizeof(tag))) { why = "cannot read directory attributes"; return false; }
    if (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { why = "backup directory is a reparse point (symlink / junction)"; return false; }
    if (!(tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { why = "backup directory is not a directory"; return false; }
    if (!HandleId(h_, id_)) { why = "cannot read the directory identity"; return false; }
    PSID owner = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetSecurityInfo(h_, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl,
                        nullptr, &sd) != ERROR_SUCCESS) {
        why = "cannot read the backup directory security descriptor";
        return false;
    }
    struct Free { PSECURITY_DESCRIPTOR p; ~Free() { LocalFree(p); } } freeSd{sd};
    return CheckSecurity(owner, dacl, why);
}

bool HeldDir::SamePath(std::string& why) const
{
    FileId now;
    if (!DirIdOfPath(path_, now) || !(now == id_)) { why = "backup directory path no longer names the checked directory"; return false; }
    return true;
}

bool HeldDir::CreateExclusive(const std::string& name, BackupFile& bf, FileId& id, std::string& why) const
{
    // By name inside the held directory (which cannot be renamed/deleted while held); SamePath() is re-checked by the
    // caller right after.
    return bf.Create((fs::u8path(path_) / fs::u8path(name)).u8string(), id, why);
}

bool HeldDir::Sync() const { return SyncDirectory(path_); }

bool RenameForTest(const std::string& from, const std::string& to)
{
    return MoveFileExW(W(from).c_str(), W(to).c_str(), 0) != 0;
}
#else
bool HeldDir::Open(const std::string& dir, std::string& why)
{
    path_ = dir;
    struct stat ls {};
    if (lstat(dir.c_str(), &ls) != 0) { why = "backup directory does not exist"; return false; }
    if (S_ISLNK(ls.st_mode)) { why = "backup directory is a symlink"; return false; }
    fd_ = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd_ < 0) { why = "cannot open (hold) the backup directory (symlink or not a directory)"; return false; }
    struct stat st {};
    if (fstat(fd_, &st) != 0 || !S_ISDIR(st.st_mode)) { why = "backup directory is not a directory"; return false; }
    if (st.st_uid != geteuid()) { why = "backup directory is not owned by the current user"; return false; }
    if ((st.st_mode & 077) != 0) { why = "backup directory is accessible by group/others (mode & 077 != 0)"; return false; }
    id_.dev = st.st_dev;
    id_.ino = st.st_ino;
    return true;
}

bool HeldDir::SamePath(std::string& why) const
{
    struct stat st {};
    if (lstat(path_.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_dev != id_.dev || st.st_ino != id_.ino) {
        why = "backup directory path no longer names the checked directory";
        return false;
    }
    return true;
}

bool HeldDir::CreateExclusive(const std::string& name, BackupFile& bf, FileId& id, std::string& why) const
{
    bf.fd = openat(fd_, name.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (bf.fd < 0) {
        why = errno == EEXIST ? "backup file already exists (never overwritten)" : "cannot create the backup file exclusively";
        return false;
    }
    struct stat st {};
    if (fstat(bf.fd, &st) != 0) { why = "cannot read the backup file identity"; return false; }
    id.dev = st.st_dev;
    id.ino = st.st_ino;
    return true;
}

bool HeldDir::Sync() const { return fsync(fd_) == 0; }

bool RenameForTest(const std::string& from, const std::string& to) { return rename(from.c_str(), to.c_str()) == 0; }
#endif

// Test seam MMO_TEST_UPGRADE_SWAP_DIR=<point>: at that point the tool itself tries to replace the backup directory
// (rename it to <dir>.swapped, create a new private <dir>), simulating an attacker. The checks must then refuse.
void MaybeSwapForTest(const char* point, const std::string& dir)
{
    if (TestEnv("MMO_TEST_UPGRADE_SWAP_DIR") != point) return;
    std::string why;
    if (!RenameForTest(dir, dir + ".swapped")) { std::printf("[UPGRADE] test swap blocked at %s (directory held)\n", point); return; }
    CreatePrivateDirectory(dir, why);
    std::printf("[UPGRADE] test swap done at %s\n", point);
}
}  // namespace

bool CheckPrivateDirectory(const std::string& dir, std::string& why)
{
    HeldDir d;
    return d.Open(dir, why);
}

#ifdef _WIN32
bool CreatePrivateDirectory(const std::string& dir, std::string& why)
{
    CurrentUser me;
    LPWSTR sidText = nullptr;
    if (!me.Load() || !ConvertSidToStringSidW(me.Sid(), &sidText)) { why = "cannot read the current user"; return false; }
    std::wstring sddl = L"O:" + std::wstring(sidText) + L"D:P(A;OICI;FA;;;" + sidText + L")";
    LocalFree(sidText);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        why = "cannot build the private security descriptor";
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    const BOOL ok = CreateDirectoryW(W(dir).c_str(), &sa);
    LocalFree(sd);
    if (!ok) { why = "cannot create the directory"; return false; }
    return true;
}
#else
bool CreatePrivateDirectory(const std::string& dir, std::string& why)
{
    if (mkdir(dir.c_str(), 0700) != 0) { why = "cannot create the directory"; return false; }
    if (chmod(dir.c_str(), 0700) != 0) { why = "cannot set mode 0700"; return false; }
    return true;
}
#endif

int RunSqliteUpgrade(const SqliteUpgradeArgs& args, std::string& backupPath, std::string& digestHex)
{
    using namespace mmo::persist::offline;
    backupPath.clear();
    digestHex.clear();
    std::string why;
    // 1. Private backup directory and a backup name that does not exist; nothing is touched before this.
    if (args.db.empty() || args.backupDir.empty()) return Fail("--upgrade-schema <db> --backup-dir <dir> are required");
    HeldDir held;
    if (!held.Open(args.backupDir, why)) return Fail(why);
    std::error_code ec;
    if (!fs::exists(fs::u8path(args.db), ec) || ec) return Fail("source database does not exist");
    const std::string name = !args.backupName.empty() ? args.backupName
                                                      : fs::u8path(args.db).filename().u8string() + ".v14-backup-" + UtcStamp() + ".db";
    if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos || name == "." || name == "..")
        return Fail("--backup-name must be a plain file name");
    backupPath = (fs::u8path(args.backupDir) / fs::u8path(name)).u8string();
    if (fs::exists(fs::symlink_status(fs::u8path(backupPath), ec))) return Fail("backup file already exists (never overwritten)");
    if (!args.dbInstanceId.empty() && !ValidDbInstanceId(args.dbInstanceId)) return Fail("--db-instance-id is invalid (8..64 of [A-Za-z0-9_-])");

    // 2. C1 offline exclusive lock + offline handle; must be exactly schema 14.
    deploy::LockStatus ls{};
    std::string lerr;
    auto lock = deploy::AcquireExclusive(args.db, ls, lerr);
    if (!lock) return Fail(std::string("cannot take the exclusive deployment lock (stop every server first): ") + deploy::ToString(ls));
    // Reviewer C3F-P01: opening a WAL database with SQLite creates the -shm (when absent) and may run WAL recovery
    // (rewriting the -shm) or checkpoint on close. So a source with ANY sidecar is refused HERE, under the exclusive
    // lock and before any sqlite open: the source must be cleanly closed. With no sidecar, the offline handle below
    // only creates an EMPTY -wal + -shm (reads only; VACUUM INTO writes nothing to the source) which the default
    // close removes again without writing the main file (empty WAL: nothing to checkpoint).
    for (const char* suf : {"-wal", "-shm", "-journal"})
        if (fs::exists(fs::symlink_status(fs::u8path(args.db + suf), ec)))
            return Fail(std::string("source has a ") + suf + " file (a process has it open, or it was not closed cleanly); "
                        "nothing was changed. Close it cleanly first");
    std::unique_ptr<Database> src;
    OfflineStatus os = OpenOffline(args.db, *lock, src);
    if (os != OfflineStatus::Ok) return Fail(std::string("cannot open the source offline: ") + ToString(os));
    DbState state;
    os = ReadState(*src, args.db, *lock, state);
    if (os != OfflineStatus::Ok) return Fail(std::string("cannot read the source state: ") + ToString(os));
    if (state.version == kV15Schema) return Fail("source is already at schema 15; nothing to do");
    if (state.version != kV1SchemaCap) return Fail("source schema is " + std::to_string(state.version) + "; only 14 -> 15 is supported");
    std::string id = args.dbInstanceId;
    if (state.identityRow) {
        if (!id.empty() && id != state.identity) return Fail("--db-instance-id differs from the database's identity row");
        id = state.identity;
    }
    if (id.empty()) {
        try {
            const auto r = crypto::RandomBytes(16);
            id = "db-" + crypto::ToHex(r.data(), r.size());
        } catch (const crypto::CryptoError&) {
            return Fail("cannot generate a db instance id");
        }
    }
    std::string srcDigest;
    int srcVersion = -1;
    int64_t srcRows = 0;
    if (!LogicalDigest(src->Handle(), srcDigest, srcVersion, srcRows) || srcVersion != kV1SchemaCap)
        return Fail("cannot digest the source");

    // 3. Exclusive create + typed identity.
    BackupFile bf;
    FileId created;
    MaybeSwapForTest("before_create", args.backupDir);
    if (!held.CreateExclusive(name, bf, created, why)) return Fail(why);
    if (!held.SamePath(why)) return Fail(why + " (after create; partial backup kept)");
    std::printf("[UPGRADE] backup file created: %s\n", backupPath.c_str());

    // 4. VACUUM INTO on the locked source handle, flush file + directory, verify through its own lock, TRUE read-only (immutable).
    if (!held.SamePath(why)) return Fail(why + " (before VACUUM INTO; partial backup kept)");
    MaybeSwapForTest("during_backup", args.backupDir);
    {
        sqlite3_stmt* st = nullptr;
        bool ok = sqlite3_prepare_v2(src->Handle(), "VACUUM INTO ?1", -1, &st, nullptr) == SQLITE_OK &&
                  sqlite3_bind_text(st, 1, backupPath.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK && sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        if (!ok) return Fail(std::string("VACUUM INTO failed: ") + sqlite3_errmsg(src->Handle()) + " (partial backup kept)");
    }
    if (!held.SamePath(why)) return Fail(why + " (after VACUUM INTO; partial backup kept)");
    if (!bf.Sync()) return Fail("cannot fsync the backup file (partial backup kept)");
    if (!held.Sync()) return Fail("cannot fsync the backup directory (backup kept)");
    {
        deploy::LockStatus bls{};
        std::string berr;
        auto block = deploy::AcquireExclusive(backupPath, bls, berr);
        if (!block) return Fail(std::string("cannot lock the backup for verification: ") + deploy::ToString(bls));
        std::unique_ptr<Database> bk;
        if (OpenOfflineReadOnlyImmutable(backupPath, *block, bk) != OfflineStatus::Ok)
            return Fail("cannot open the backup read-only for verification (backup kept)");
        if (!IntegrityOk(bk->Handle())) return Fail("backup integrity_check failed (backup kept)");
        std::string bkDigest;
        int bkVersion = -1;
        int64_t bkRows = 0;
        if (!LogicalDigest(bk->Handle(), bkDigest, bkVersion, bkRows)) return Fail("cannot digest the backup (backup kept)");
        if (bkVersion != kV1SchemaCap) return Fail("backup user_version is not 14 (backup kept)");
        if (bkDigest != srcDigest || bkRows != srcRows) return Fail("backup digest differs from the source (backup kept)");
    }
    digestHex = srcDigest;

    // 5. The backup path still names the file created in step 3.
    FileId now;
    if (!PathId(backupPath, now, why)) return Fail(why + " (backup kept)");
    if (!(now == created)) return Fail("backup file identity changed after creation (backup kept)");
    std::printf("[UPGRADE] backup verified: %s rows=%lld logical_sha256=%s\n", backupPath.c_str(), (long long)srcRows,
                digestHex.c_str());
    if (TestEnv("MMO_TEST_UPGRADE_FAIL_AFTER_BACKUP") == "1")
        return Fail("injected test failure after backup (source unchanged, backup kept)");
    if (!held.SamePath(why)) return Fail(why + " (before migration; backup kept)");

    // 6. Migrate on the SAME locked handle (MigrateV14ToV15 re-verifies CheckLockAndHandle).
    os = MigrateV14ToV15(*src, args.db, *lock, id, "MMOGameServer --upgrade-schema");
    if (os != OfflineStatus::Ok) return Fail(std::string("migration 14 -> 15 failed: ") + ToString(os) + " (backup kept)");

    // 7. Report.
    std::printf("[UPGRADE] OK: %s upgraded 14 -> 15 db_instance_id=%s\n", args.db.c_str(), id.c_str());
    std::printf("[UPGRADE] backup=%s logical_sha256=%s\n", backupPath.c_str(), digestHex.c_str());
    return 0;
}

}  // namespace mmo::persist::upgrade
