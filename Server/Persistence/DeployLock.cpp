#include "DeployLock.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstring>
#include <cwctype>
#else
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>
#endif

namespace mmo::deploy {

const char* ToString(LockStatus s)
{
    switch (s) {
    case LockStatus::Acquired: return "Acquired";
    case LockStatus::Busy: return "Busy";
    case LockStatus::Unsupported: return "Unsupported";
    case LockStatus::Error: return "Error";
    }
    return "?";
}

int64_t PgDeployLockKey(const std::string& dbInstanceId)
{
    // FNV-1a 64 over the id, seeded with the fixed "MMOGame deployment" constant, then a splitmix64 finalizer.
    uint64_t h = 0x4D4D4F4445504C59ull;  // "MMODEPLY"
    for (unsigned char c : dbInstanceId) {
        h ^= c;
        h *= 0x100000001B3ull;
    }
    h ^= h >> 30; h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27; h *= 0x94D049BB133111EBull;
    h ^= h >> 31;
    return static_cast<int64_t>(h);
}

static const char kSuffix[] = ".deploy.lock";

namespace testing {
static AfterLockHook g_afterLockHook = nullptr;
void SetAfterLockHook(AfterLockHook hook) { g_afterLockHook = hook; }
}
static void RunAfterLockHook(const std::string& lockPath)
{
    if (testing::g_afterLockHook) testing::g_afterLockHook(lockPath);
}

#ifdef _WIN32

static std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

static std::string Narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

static std::string WinErr(const char* what, DWORD e) { return std::string(what) + " failed (Win32 error " + std::to_string(e) + ")"; }

// Final (canonical) path of an open handle: symlinks, junctions, 8.3 names and case resolved by the OS.
static bool FinalPath(HANDLE h, std::wstring& out)
{
    DWORD n = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0) return false;
    std::wstring buf(n, L'\0');
    n = GetFinalPathNameByHandleW(h, buf.data(), n, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= buf.size()) return false;
    buf.resize(n);
    out = buf;
    return true;
}

// Final path component of the caller's path, exactly as given (before any Win32 normalization).
static std::wstring RawFinalComponent(const std::wstring& w)
{
    const size_t sep = w.find_last_of(L"\\/");
    return sep == std::wstring::npos ? w : w.substr(sep + 1);
}

// Rejects final names whose Win32 normalization would differ from the literal text, so the lock resource can never
// silently diverge from the file SQLite (sqlite3_open_v2, UTF-8 path -> CreateFileW) actually opens or creates:
// trailing dots / spaces (stripped by Win32), DOS device names (CON, NUL, COM1, ... even with an extension, which
// name a device rather than a file), characters invalid in names (incl. ':' = alternate data stream) and controls.
static bool NameIsUnambiguous(const std::wstring& name, std::string& why)
{
    if (name.empty() || name == L"." || name == L"..") { why = "empty or relative final path component"; return false; }
    if (name.back() == L'.' || name.back() == L' ') { why = "final path component ends with a dot or space"; return false; }
    for (wchar_t c : name) {
        if (c < 32 || std::wstring(L"<>:\"|?*").find(c) != std::wstring::npos) {
            why = "final path component contains a character invalid in Windows file names"; return false;
        }
    }
    // Device-name check on the base name: text before the first dot, trailing spaces removed, case-insensitive.
    std::wstring base = name.substr(0, name.find(L'.'));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (auto& c : base) c = static_cast<wchar_t>(towupper(c));
    static const wchar_t* const kDevices[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$", L"CLOCK$"};
    for (const wchar_t* d : kDevices)
        if (base == d) { why = "final path component is a reserved device name"; return false; }
    if (base.size() == 4 && (base.compare(0, 3, L"COM") == 0 || base.compare(0, 3, L"LPT") == 0) &&
        ((base[3] >= L'0' && base[3] <= L'9') || base[3] == L'\u00B9' || base[3] == L'\u00B2' || base[3] == L'\u00B3')) {
        why = "final path component is a reserved device name"; return false;
    }
    return true;
}

static LockStatus CanonicalW(const std::string& dbPath, std::wstring& lockW, std::string& error)
{
    const std::wstring w = Widen(dbPath);
    if (w.empty()) { error = "invalid database path"; return LockStatus::Error; }
    // Win32 file / device namespace prefixes bypass normalization; refuse them rather than guess the identity.
    if (w.rfind(L"\\\\?\\", 0) == 0 || w.rfind(L"\\\\.\\", 0) == 0 || w.rfind(L"\\??\\", 0) == 0) {
        error = "database path uses a \\\\?\\ or \\\\.\\ namespace prefix (unsupported)"; return LockStatus::Unsupported;
    }
    {
        std::string why;
        if (!NameIsUnambiguous(RawFinalComponent(w), why)) { error = "ambiguous database file name: " + why + " (unsupported)"; return LockStatus::Unsupported; }
    }
    std::wstring canon;
    HANDLE h = CreateFileW(w.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION fi{};
        const bool okInfo = GetFileInformationByHandle(h, &fi) != 0;
        const bool okPath = FinalPath(h, canon);
        const DWORD e = GetLastError();
        CloseHandle(h);
        if (!okInfo || !okPath) { error = WinErr("canonicalize database path", e); return LockStatus::Error; }
        if (fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { error = "database path is a directory"; return LockStatus::Error; }
        if (fi.nNumberOfLinks > 1) { error = "database file has hardlink aliases (unsupported)"; return LockStatus::Unsupported; }
    } else {
        const DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND) { error = WinErr("open database path", e); return LockStatus::Error; }
        // The entry itself may still exist: a symlink / junction / other reparse point whose target is missing.
        // GetFileAttributesW does not follow the final reparse point. Fail closed (same as the POSIX lstat check).
        const DWORD attr = GetFileAttributesW(w.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES) {
            error = (attr & FILE_ATTRIBUTE_REPARSE_POINT) ? "database path is a dangling symlink or reparse point"
                                                          : "database path exists but cannot be opened";
            return LockStatus::Error;
        }
        // Not created yet: canonicalize the directory, keep the file name.
        DWORD fn = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
        std::wstring full(fn, L'\0');
        wchar_t* namePart = nullptr;
        fn = GetFullPathNameW(w.c_str(), fn, full.data(), &namePart);
        if (fn == 0 || !namePart) { error = "invalid database path"; return LockStatus::Error; }
        const std::wstring name = namePart;
        if (name != RawFinalComponent(w)) { error = "database file name changes under Win32 normalization (unsupported)"; return LockStatus::Unsupported; }
        const std::wstring dir(full.data(), namePart);
        HANDLE d = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (d == INVALID_HANDLE_VALUE) { error = WinErr("open database directory", GetLastError()); return LockStatus::Error; }
        std::wstring dcanon;
        const bool ok = FinalPath(d, dcanon);
        CloseHandle(d);
        if (!ok) { error = "canonicalize database directory failed"; return LockStatus::Error; }
        if (!dcanon.empty() && dcanon.back() != L'\\') dcanon += L'\\';
        canon = dcanon + name;
    }
    // Remote / cross-OS storage is unsupported.
    if (canon.rfind(L"\\\\?\\UNC\\", 0) == 0) { error = "database on a network share (unsupported)"; return LockStatus::Unsupported; }
    if (canon.rfind(L"\\\\?\\", 0) == 0) canon = canon.substr(4);
    wchar_t volume[MAX_PATH + 1] = {};
    if (!GetVolumePathNameW(canon.c_str(), volume, MAX_PATH)) { error = WinErr("GetVolumePathNameW", GetLastError()); return LockStatus::Error; }
    if (GetDriveTypeW(volume) == DRIVE_REMOTE) { error = "database on a remote drive (unsupported)"; return LockStatus::Unsupported; }
    lockW = canon + Widen(kSuffix);
    return LockStatus::Acquired;
}

static bool FileId(HANDLE h, FILE_ID_INFO& id)
{
    return GetFileInformationByHandleEx(h, FileIdInfo, &id, sizeof id) != 0;
}

static bool SamePathIdentity(HANDLE locked, const std::wstring& path, std::string& why)
{
    FILE_ID_INFO a{}, b{};
    if (!FileId(locked, a)) { why = WinErr("query locked handle id", GetLastError()); return false; }
    HANDLE p = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (p == INVALID_HANDLE_VALUE) { why = WinErr("reopen lock path", GetLastError()); return false; }
    const bool ok = FileId(p, b);
    const DWORD e = GetLastError();
    CloseHandle(p);
    if (!ok) { why = WinErr("query lock path id", e); return false; }
    if (a.VolumeSerialNumber != b.VolumeSerialNumber || std::memcmp(&a.FileId, &b.FileId, sizeof a.FileId) != 0) {
        why = "path now names a different file"; return false;
    }
    return true;
}

LockStatus CanonicalLockPath(const std::string& dbPath, std::string& lockPath, std::string& error)
{
    std::wstring w;
    LockStatus s = CanonicalW(dbPath, w, error);
    if (s == LockStatus::Acquired) lockPath = Narrow(w);
    return s;
}

std::unique_ptr<FileDeployLock> FileDeployLock::Acquire(const std::string& dbPath, LockMode mode, LockStatus& status,
                                                        std::string& error)
{
    error.clear();
    std::wstring lockW;
    status = CanonicalW(dbPath, lockW, error);
    if (status != LockStatus::Acquired) return nullptr;
    // Never follow a reparse point for the lock file itself; it must be a plain single-link regular file.
    HANDLE h = CreateFileW(lockW.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) { status = LockStatus::Error; error = WinErr("open lock file", GetLastError()); return nullptr; }
    BY_HANDLE_FILE_INFORMATION fi{};
    if (!GetFileInformationByHandle(h, &fi)) {
        status = LockStatus::Error; error = WinErr("query lock file", GetLastError()); CloseHandle(h); return nullptr;
    }
    if (fi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) {
        status = LockStatus::Unsupported; error = "lock file is a reparse point or directory (unsupported)"; CloseHandle(h); return nullptr;
    }
    if (fi.nNumberOfLinks != 1) {
        status = LockStatus::Unsupported; error = "lock file has hardlink aliases (unsupported)"; CloseHandle(h); return nullptr;
    }
    OVERLAPPED ov{};  // offset 0, length 1; the byte is never read or written
    DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (mode == LockMode::Exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (!LockFileEx(h, flags, 0, 1, 0, &ov)) {
        const DWORD e = GetLastError();
        CloseHandle(h);
        if (e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING) { status = LockStatus::Busy; error = "deployment lock busy"; }
        else { status = LockStatus::Error; error = WinErr("LockFileEx", e); }
        return nullptr;
    }
    RunAfterLockHook(Narrow(lockW));
    // The path must still name the file we locked (guards against a concurrent delete/replace, operator error):
    // reopen the path without following reparse points and compare volume serial number + 128-bit file id.
    std::string why;
    if (!SamePathIdentity(h, lockW, why)) {
        OVERLAPPED un{};
        UnlockFileEx(h, 0, 1, 0, &un);
        CloseHandle(h);
        status = LockStatus::Error;
        error = "lock file was replaced while acquiring (" + why + ")";
        return nullptr;
    }
    return std::unique_ptr<FileDeployLock>(
        new FileDeployLock(reinterpret_cast<intptr_t>(h), mode, Narrow(lockW)));
}

FileDeployLock::~FileDeployLock()
{
    HANDLE h = reinterpret_cast<HANDLE>(handle_);
    OVERLAPPED ov{};
    UnlockFileEx(h, 0, 1, 0, &ov);
    CloseHandle(h);
}

#else  // POSIX (Linux)

static std::string Errno(const char* what) { return std::string(what) + " failed: " + std::strerror(errno); }

static bool RemoteFs(const std::string& dir, std::string& error, bool& remote)
{
    struct statfs sf{};
    if (statfs(dir.c_str(), &sf) != 0) { error = Errno("statfs"); return false; }
    const unsigned long t = static_cast<unsigned long>(sf.f_type);
    remote = t == 0x01021997ul /*9p: WSL drvfs*/ || t == 0x6969ul /*NFS*/ || t == 0xFF534D42ul /*CIFS*/ ||
             t == 0xFE534D42ul /*SMB2*/ || t == 0x517Bul /*SMB*/ || t == 0x00C36400ul /*Ceph*/ ||
             t == 0x5346414Ful /*AFS*/ || t == 0x6B414653ul /*kAFS*/;
    return true;
}

LockStatus CanonicalLockPath(const std::string& dbPath, std::string& lockPath, std::string& error)
{
    if (dbPath.empty()) { error = "invalid database path"; return LockStatus::Error; }
    std::string canon, dir;
    char buf[PATH_MAX];
    struct stat st{};
    if (realpath(dbPath.c_str(), buf)) {
        canon = buf;
        if (stat(canon.c_str(), &st) != 0) { error = Errno("stat database"); return LockStatus::Error; }
        if (!S_ISREG(st.st_mode)) { error = "database path is not a regular file"; return LockStatus::Error; }
        if (st.st_nlink > 1) { error = "database file has hardlink aliases (unsupported)"; return LockStatus::Unsupported; }
        dir = canon.substr(0, canon.find_last_of('/') + 1);
    } else {
        if (errno != ENOENT) { error = Errno("realpath database"); return LockStatus::Error; }
        if (lstat(dbPath.c_str(), &st) == 0) { error = "database path is a dangling symlink"; return LockStatus::Error; }
        // Not created yet: canonicalize the directory, keep the file name.
        const size_t slash = dbPath.find_last_of('/');
        const std::string d = slash == std::string::npos ? "." : (slash == 0 ? "/" : dbPath.substr(0, slash));
        const std::string name = slash == std::string::npos ? dbPath : dbPath.substr(slash + 1);
        if (name.empty() || name == "." || name == "..") { error = "invalid database path"; return LockStatus::Error; }
        if (!realpath(d.c_str(), buf)) { error = Errno("realpath database directory"); return LockStatus::Error; }
        dir = buf;
        if (dir.back() != '/') dir += '/';
        canon = dir + name;
    }
    bool remote = false;
    if (!RemoteFs(dir, error, remote)) return LockStatus::Error;
    if (remote) { error = "database on a network or cross-OS file system (unsupported)"; return LockStatus::Unsupported; }
    lockPath = canon + kSuffix;
    return LockStatus::Acquired;
}

std::unique_ptr<FileDeployLock> FileDeployLock::Acquire(const std::string& dbPath, LockMode mode, LockStatus& status,
                                                        std::string& error)
{
    error.clear();
    std::string lockPath;
    status = CanonicalLockPath(dbPath, lockPath, error);
    if (status != LockStatus::Acquired) return nullptr;
    const int fd = open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        status = errno == ELOOP ? LockStatus::Unsupported : LockStatus::Error;
        error = status == LockStatus::Unsupported ? "lock file is a symlink (unsupported)" : Errno("open lock file");
        return nullptr;
    }
    auto fail = [&](LockStatus s, std::string e) { close(fd); status = s; error = std::move(e); return nullptr; };
    struct stat st{};
    if (fstat(fd, &st) != 0) return fail(LockStatus::Error, Errno("fstat lock file"));
    if (!S_ISREG(st.st_mode)) return fail(LockStatus::Unsupported, "lock file is not a regular file (unsupported)");
    if (st.st_nlink != 1) return fail(LockStatus::Unsupported, "lock file has hardlink aliases (unsupported)");
    if (flock(fd, (mode == LockMode::Exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK) return fail(LockStatus::Busy, "deployment lock busy");
        return fail(LockStatus::Error, Errno("flock"));
    }
    RunAfterLockHook(lockPath);
    // The path must still name the inode we locked (guards against a concurrent delete/replace, operator error).
    struct stat now{};
    if (lstat(lockPath.c_str(), &now) != 0 || now.st_dev != st.st_dev || now.st_ino != st.st_ino)
        return fail(LockStatus::Error, "lock file was replaced while acquiring");
    return std::unique_ptr<FileDeployLock>(new FileDeployLock(fd, mode, lockPath));
}

FileDeployLock::~FileDeployLock()
{
    flock(static_cast<int>(handle_), LOCK_UN);
    close(static_cast<int>(handle_));
}

#endif

} // namespace mmo::deploy
