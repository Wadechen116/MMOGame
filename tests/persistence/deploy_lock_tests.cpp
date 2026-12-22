// Deployment exclusion lock tests (Server/Persistence/DeployLock.h, design R4 §7).
// Usage: deploy_lock_tests <work dir>. Child modes (same binary): --hold <db> <S|E>, --probe <db> <S|E>,
// --probe-fcntl <file> (POSIX only). PostgreSQL cases run when built with libpq and MMO_PG_CONNINFO is set
// (conninfo WITHOUT password; libpq reads PGPASSWORD / PGPASSFILE).
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "DeployLock.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <process.h>
#define MMO_GETPID _getpid
#else
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>
#define MMO_GETPID getpid
#endif

#ifdef MMO_DEPLOY_LOCK_HAVE_PG
#include "PgConn.h"
#include <libpq-fe.h>
#endif

using namespace mmo::deploy;

// A required fixture failure must remain FAIL, while stopping dependent dereferences.
struct FixtureFailure { const char* remaining; };

static int g_fail = 0, g_pass = 0, g_nt = 0;
static void Check(bool ok, const char* name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name, detail.c_str()); }
}
static void NotTested(const char* name, const std::string& why)
{
    ++g_nt;
    std::printf("NOT TESTED: %s (%s)\n", name, why.c_str());
}

static LockMode ParseMode(const char* m) { return std::strcmp(m, "E") == 0 ? LockMode::Exclusive : LockMode::Shared; }

static int StatusCode(LockStatus s)
{
    switch (s) {
    case LockStatus::Acquired: return 0;
    case LockStatus::Busy: return 3;
    case LockStatus::Unsupported: return 4;
    default: return 5;
    }
}

// ---------------------------------------------------------------- files / processes
#ifdef _WIN32
static std::wstring W(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    for (auto& c : w) if (c == L'/') c = L'\\';  // symlink targets need native separators
    return w;
}
static bool MakeDir(const std::string& p) { return CreateDirectoryW(W(p).c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS; }
static bool Exists(const std::string& p) { return GetFileAttributesW(W(p).c_str()) != INVALID_FILE_ATTRIBUTES; }
static void RemoveFile(const std::string& p)
{
    const DWORD a = GetFileAttributesW(W(p).c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) RemoveDirectoryW(W(p).c_str());
    else DeleteFileW(W(p).c_str());
}
static std::wstring SelfExe()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    return std::wstring(buf, n);
}
static PROCESS_INFORMATION Spawn(const std::vector<std::string>& args, HANDLE stdoutW)
{
    std::wstring cmd = L"\"" + SelfExe() + L"\"";
    for (const auto& a : args) cmd += L" \"" + W(a) + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (stdoutW) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = stdoutW;
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    }
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, stdoutW ? TRUE : FALSE, 0, nullptr, nullptr, &si, &pi))
        pi.hProcess = nullptr;
    return pi;
}
static int Probe(const std::string& db, const char* mode)
{
    PROCESS_INFORMATION pi = Spawn({"--probe", db, mode}, nullptr);
    if (!pi.hProcess) return -1;
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD code = 99;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    return static_cast<int>(code);
}
struct Holder { PROCESS_INFORMATION pi{}; bool ok = false; };
static Holder StartHolder(const std::string& db, const char* mode)
{
    Holder h;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE r = nullptr, w = nullptr;
    if (!CreatePipe(&r, &w, &sa, 0)) return h;
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    h.pi = Spawn({"--hold", db, mode}, w);
    CloseHandle(w);
    if (!h.pi.hProcess) { CloseHandle(r); return h; }
    char buf[64] = {};
    DWORD got = 0;
    std::string line;
    while (line.find('\n') == std::string::npos && ReadFile(r, buf, sizeof buf - 1, &got, nullptr) && got)
        line.append(buf, got);
    CloseHandle(r);
    h.ok = line.rfind("HELD", 0) == 0;
    return h;
}
static bool KillHolder(Holder& h)
{
    const bool ok = TerminateProcess(h.pi.hProcess, 9) != 0 && WaitForSingleObject(h.pi.hProcess, 30000) == WAIT_OBJECT_0;
    CloseHandle(h.pi.hProcess); CloseHandle(h.pi.hThread);
    return ok;
}
#else
static bool MakeDir(const std::string& p) { return mkdir(p.c_str(), 0755) == 0 || errno == EEXIST; }
static bool Exists(const std::string& p) { struct stat st{}; return lstat(p.c_str(), &st) == 0; }
static void RemoveFile(const std::string& p)
{
    struct stat st{};
    if (lstat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) rmdir(p.c_str());
    else unlink(p.c_str());
}
static pid_t Spawn(const std::vector<std::string>& args, int stdoutFd)
{
    std::vector<char*> argv;
    static char self[] = "/proc/self/exe";
    argv.push_back(self);
    std::vector<std::string> copy = args;
    for (auto& a : copy) argv.push_back(a.data());
    argv.push_back(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        if (stdoutFd >= 0) dup2(stdoutFd, 1);
        execv("/proc/self/exe", argv.data());
        _exit(98);
    }
    return pid;
}
static int Wait(pid_t pid)
{
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}
static int Probe(const std::string& db, const char* mode)
{
    const pid_t pid = Spawn({"--probe", db, mode}, -1);
    return pid > 0 ? Wait(pid) : -1;
}
static int ProbeFcntl(const std::string& file)
{
    const pid_t pid = Spawn({"--probe-fcntl", file}, -1);
    return pid > 0 ? Wait(pid) : -1;
}
struct Holder { pid_t pid = -1; bool ok = false; };
static Holder StartHolder(const std::string& db, const char* mode)
{
    Holder h;
    int p[2];
    if (pipe(p) != 0) return h;
    h.pid = Spawn({"--hold", db, mode}, p[1]);
    close(p[1]);
    std::string line;
    char buf[64];
    ssize_t n;
    while (line.find('\n') == std::string::npos && (n = read(p[0], buf, sizeof buf)) > 0) line.append(buf, static_cast<size_t>(n));
    close(p[0]);
    h.ok = h.pid > 0 && line.rfind("HELD", 0) == 0;
    return h;
}
static bool KillHolder(Holder& h) { return kill(h.pid, SIGKILL) == 0 && Wait(h.pid) == 128 + SIGKILL; }
#endif

static bool WriteText(const std::string& p, const char* text)
{
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return false;
    std::fputs(text, f);
    return std::fclose(f) == 0;
}

static std::unique_ptr<FileDeployLock> Take(const std::string& db, LockMode m, LockStatus& s)
{
    std::string e;
    return FileDeployLock::Acquire(db, m, s, e);
}

// ---------------------------------------------------------------- after-lock swap seam
static std::string g_swapLock;     // lock path the hook acts on (once)
static bool g_swapReplace = false; // true: move away + recreate; false: move away only
static bool g_swapDone = false;
static void SwapHook(const std::string& lockPath)
{
    if (g_swapDone || g_swapLock.empty()) return;
    g_swapDone = true;
    const std::string moved = g_swapLock + ".moved";
#ifdef _WIN32
    (void)lockPath;
    if (!MoveFileExW(W(g_swapLock).c_str(), W(moved).c_str(), MOVEFILE_REPLACE_EXISTING)) { std::printf("hook: move failed %lu\n", GetLastError()); return; }
#else
    (void)lockPath;
    if (std::rename(g_swapLock.c_str(), moved.c_str()) != 0) { std::printf("hook: rename failed\n"); return; }
#endif
    if (g_swapReplace) WriteText(g_swapLock, "replacement");
}

// ---------------------------------------------------------------- child modes
static int ChildMain(int argc, char** argv)
{
    const std::string mode = argv[1];
    if (mode == "--hold" && argc >= 4) {
        LockStatus s;
        std::string e;
        auto l = FileDeployLock::Acquire(argv[2], ParseMode(argv[3]), s, e);
        std::printf("%s %s\n", l ? "HELD" : "FAIL", ToString(s));
        std::fflush(stdout);
        if (!l) return StatusCode(s);
        for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (mode == "--probe" && argc >= 4) {
        LockStatus s;
        std::string e;
        auto l = FileDeployLock::Acquire(argv[2], ParseMode(argv[3]), s, e);
        return StatusCode(s);
    }
#ifndef _WIN32
    if (mode == "--probe-fcntl" && argc >= 3) {
        const int fd = open(argv[2], O_RDWR | O_CLOEXEC);
        if (fd < 0) return 5;
        struct flock fl{};
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 1;
        const int r = fcntl(fd, F_SETLK, &fl);
        close(fd);
        return r == 0 ? 0 : 3;
    }
#endif
    return 97;
}

// ---------------------------------------------------------------- PostgreSQL
#ifdef MMO_DEPLOY_LOCK_HAVE_PG
static void PgTests()
{
    const char* base = std::getenv("MMO_PG_CONNINFO");
    if (!base || !*base) {
        NotTested("pg_*", "MMO_PG_CONNINFO not set");
        return;
    }
    const std::string ci = base;
    const std::string id = "mmo_test_deploylock_" + std::to_string(MMO_GETPID()) + "_" +
        std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    LockStatus s1 = LockStatus::Error, s2 = LockStatus::Error, s3 = LockStatus::Error;
    std::string e1, e2, e3, he;
    Check(PgDeployLockKey(id) == PgDeployLockKey(id) && PgDeployLockKey(id) != PgDeployLockKey(id + "x"),
          "pg_key_deterministic_and_id_mixed");
    {
        auto a = AcquirePgShared(ci, id, s1, e1);
        auto b = AcquirePgShared(ci, id, s2, e2);
        Check(a && b && a->CheckHealthy(he) && b->CheckHealthy(he) && a->BackendPid() != b->BackendPid(),
              "pg_shared_shared_coexist", e1 + "|" + e2);
        auto x = AcquirePgExclusive(ci, id, s3, e3);
        Check(!x && s3 == LockStatus::Busy, "pg_exclusive_refused_while_shared", ToString(s3));
    }
    {
        auto x = AcquirePgExclusive(ci, id, s1, e1);
        Check(x && x->CheckHealthy(he), "pg_exclusive_after_shared_released", e1);
        auto a = AcquirePgShared(ci, id, s2, e2);
        Check(!a && s2 == LockStatus::Busy, "pg_shared_refused_while_exclusive", ToString(s2));
        auto y = AcquirePgExclusive(ci, id, s3, e3);
        Check(!y && s3 == LockStatus::Busy, "pg_exclusive_exclusive_refused", ToString(s3));
        // A different db_instance_id is a different resource.
        auto other = AcquirePgExclusive(ci, id + "_other", s3, e3);
        Check(other != nullptr, "pg_other_instance_id_independent", e3);
    }
    {
        auto a = AcquirePgShared(ci, id, s1, e1);
        Check(a && a->CheckHealthy(he), "pg_terminate_setup_shared_held", e1);
        if (!a) return;
        std::string bounded, be;
        mmo::pg::PrepareBoundedConninfo(ci, bounded, be);
        PGconn* admin = PQconnectdb(bounded.c_str());
        bool terminated = false;
        if (admin && PQstatus(admin) == CONNECTION_OK) {
            // Only our OWN lock session's backend pid is terminated.
            const std::string pid = std::to_string(a->BackendPid());
            const char* vals[1] = {pid.c_str()};
            PGresult* r = PQexecParams(admin, "SELECT pg_terminate_backend($1::int)", 1, nullptr, vals, nullptr, nullptr, 0);
            terminated = r && PQresultStatus(r) == PGRES_TUPLES_OK && std::strcmp(PQgetvalue(r, 0, 0), "t") == 0;
            if (r) PQclear(r);
        }
        if (admin) PQfinish(admin);
        Check(terminated, "pg_terminate_own_lock_session");
        const bool first = a->CheckHealthy(he);
        Check(!first && a->Lost(), "pg_lost_session_health_fails_closed", he);
        Check(!a->CheckHealthy(he) && a->Lost(), "pg_lost_is_sticky");
        // The server released the dead session's lock: an exclusive is now grantable (backend exit is asynchronous).
        std::unique_ptr<PgDeployLock> x;
        for (int i = 0; i < 50 && !x; ++i) {
            x = AcquirePgExclusive(ci, id, s2, e2);
            if (!x) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        Check(x != nullptr, "pg_lock_released_after_session_killed", ToString(s2));
    }
}
#endif

// ---------------------------------------------------------------- main
int main(int argc, char** argv)
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 2 && argv[1][0] == '-' && argv[1][1] == '-') return ChildMain(argc, argv);
    if (argc < 2) { std::printf("usage: deploy_lock_tests <work dir>\n"); return 2; }
    const std::string root = std::string(argv[1]) + "/deploy_lock_work_" + std::to_string(MMO_GETPID());
    if (!MakeDir(root)) { std::printf("FAIL: cannot create %s\n", root.c_str()); return 1; }
    std::vector<std::string> created;  // removed at the end only when every case passed
    auto mk = [&](const std::string& p) { created.push_back(p); return p; };
    const std::string db = mk(root + "/game.db");
    mk(db + ".deploy.lock");
    Check(WriteText(db, "db"), "setup_db_file");
    LockStatus s = LockStatus::Error;
    std::string e;

    try {
    // Canonical identity: a "./" alias and a relative-looking path give the same lock path.
    {
        std::string a, b;
        CanonicalLockPath(db, a, e);
        CanonicalLockPath(root + "/./game.db", b, e);
        Check(!a.empty() && a == b && a.size() > 12 && a.compare(a.size() - 12, 12, ".deploy.lock") == 0,
              "canonical_path_dot_alias_same", a + " vs " + b);
        std::string c;
        CanonicalLockPath(root + "/notyet.db", c, e);
        Check(!c.empty() && !Exists(root + "/notyet.db"), "canonical_path_for_missing_db");
    }
    // Missing-file names: an ordinary one is accepted; Win32-normalized / device names are refused on Windows.
    {
        std::string lp;
        const LockStatus r = CanonicalLockPath(root + "/missing_ok.db", lp, e);
        Check(r == LockStatus::Acquired && lp.size() > 12 && lp.find("missing_ok.db.deploy.lock") != std::string::npos &&
                  !Exists(root + "/missing_ok.db"),
              "missing_ordinary_name_accepted", std::string(ToString(r)) + " " + lp + " " + e);
#ifdef _WIN32
        const struct { const char* name; const char* tag; } bad[] = {
            {"missing.db.", "missing_trailing_dot_refused"},
            {"missing.db ", "missing_trailing_space_refused"},
            {"NUL", "missing_reserved_nul_refused"},
            {"con.db", "missing_reserved_con_with_ext_refused"},
            {"COM1 .txt", "missing_reserved_com1_space_ext_refused"},
            {"lpt9", "missing_reserved_lpt9_refused"},
            {"a:stream.db", "missing_ads_colon_refused"},
            {"a?b.db", "missing_invalid_char_refused"},
        };
        for (const auto& b : bad) {
            std::string l2, e2;
            const LockStatus r2 = CanonicalLockPath(root + "/" + b.name, l2, e2);
            LockStatus s3 = LockStatus::Acquired;
            auto lk = Take(root + "/" + b.name, LockMode::Exclusive, s3);
            Check(r2 == LockStatus::Unsupported && l2.empty() && !lk && s3 == LockStatus::Unsupported, b.tag,
                  std::string(ToString(r2)) + " " + l2 + " " + e2);
        }
        {
            std::string l2, e2;
            Check(CanonicalLockPath("\\\\?\\" + root + "\\x.db", l2, e2) == LockStatus::Unsupported,
                  "win_namespace_prefix_refused", e2);
        }
        // Dangling symlink as the final component: fail closed, no lock file created.
        {
            const std::string dang = mk(root + "/dangling.db");
            mk(dang + ".deploy.lock");
            const std::string target = root + "/dangling_target_missing.db";
            if (CreateSymbolicLinkW(W(dang).c_str(), W(target).c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
                std::string l2, e2;
                const LockStatus r2 = CanonicalLockPath(dang, l2, e2);
                LockStatus s3 = LockStatus::Acquired;
                auto lk = Take(dang, LockMode::Shared, s3);
                Check((r2 == LockStatus::Error || r2 == LockStatus::Unsupported) && l2.empty() && !lk &&
                          !Exists(dang + ".deploy.lock") && !Exists(target),
                      "win_dangling_symlink_refused", std::string(ToString(r2)) + " " + e2);
            } else {
                NotTested("win_dangling_symlink_refused", "symlink creation failed without admin, error " + std::to_string(GetLastError()));
            }
        }
#else
        NotTested("missing_win32_name_normalization_refused", "Windows-only (Linux names are literal)");
#endif
    }
    // Path identity re-check after the OS lock is granted: the file is swapped in the window via the test seam.
    {
        const std::string sdb = mk(root + "/swap.db");
        const std::string slock = mk(sdb + ".deploy.lock");
        mk(slock + ".moved");
        WriteText(sdb, "s");
        testing::SetAfterLockHook(&SwapHook);
        for (bool replace : {true, false}) {
            g_swapLock = slock; g_swapReplace = replace; g_swapDone = false;
            std::string e2;
            LockStatus s3 = LockStatus::Acquired;
            auto lk = FileDeployLock::Acquire(sdb, LockMode::Exclusive, s3, e2);
            Check(g_swapDone && !lk && s3 == LockStatus::Error,
                  replace ? "identity_recheck_replaced_file_refused" : "identity_recheck_removed_file_refused",
                  std::string(ToString(s3)) + " " + e2);
            if (Exists(slock + ".moved")) RemoveFile(slock + ".moved");
        }
        g_swapLock.clear();
        testing::SetAfterLockHook(nullptr);
        LockStatus s3 = LockStatus::Error;
        auto ok = Take(sdb, LockMode::Exclusive, s3);
        Check(ok != nullptr && Probe(sdb, "S") == 3, "identity_recheck_positive_control", ToString(s3));
    }
    {
        auto a = Take(db, LockMode::Shared, s);
        LockStatus s2;
        auto b = Take(db, LockMode::Shared, s2);
        Check(a && b, "shared_shared_coexist_in_process");
        Check(Probe(db, "S") == 0, "shared_shared_coexist_cross_process");
        auto x = Take(db, LockMode::Exclusive, s2);
        Check(!x && s2 == LockStatus::Busy, "exclusive_refused_while_shared_in_process", ToString(s2));
        Check(Probe(db, "E") == 3, "exclusive_refused_while_shared_cross_process");
    }
    {
        auto x = Take(db, LockMode::Exclusive, s);
        Check(x != nullptr, "exclusive_acquired_after_shared_released");
        LockStatus s2;
        auto a = Take(db, LockMode::Shared, s2);
        Check(!a && s2 == LockStatus::Busy, "shared_refused_while_exclusive_in_process", ToString(s2));
        Check(Probe(db, "S") == 3, "shared_refused_while_exclusive_cross_process");
        auto y = Take(db, LockMode::Exclusive, s2);
        Check(!y && s2 == LockStatus::Busy, "exclusive_exclusive_refused_in_process", ToString(s2));
        Check(Probe(db, "E") == 3, "exclusive_exclusive_refused_cross_process");
    }
    Check(Probe(db, "E") == 0, "release_on_destruction");
    Check(Exists(db + ".deploy.lock"), "lock_file_never_deleted");

    // Crash release: a child holds the lock and is killed (SIGKILL / TerminateProcess).
    for (const char* m : {"E", "S"}) {
        Holder h = StartHolder(db, m);
        const std::string tag = std::string("crash_release_") + (m[0] == 'E' ? "exclusive" : "shared");
        Check(h.ok, (tag + "_child_holds").c_str());
        if (!h.ok) continue;
        LockStatus s2;
        auto x = Take(db, LockMode::Exclusive, s2);
        Check(!x && s2 == LockStatus::Busy, (tag + "_busy_while_child_alive").c_str());
        Check(KillHolder(h), (tag + "_child_killed").c_str());
        x = Take(db, LockMode::Exclusive, s2);
        Check(x != nullptr, (tag + "_acquirable_after_kill").c_str(), ToString(s2));
    }

    // Symlink alias -> one resource; hardlink alias and symlinked lock file -> refused.
    {
        const std::string alias = mk(root + "/alias.db");
        const std::string lockAlias = mk(root + "/victim.db.deploy.lock");
        const std::string victim = mk(root + "/victim.db");
        WriteText(victim, "v");
#ifdef _WIN32
        const bool sym = CreateSymbolicLinkW(W(alias).c_str(), W(db).c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
        const DWORD symErr = sym ? 0 : GetLastError();
        const bool symLock = sym && CreateSymbolicLinkW(W(lockAlias).c_str(), W(db).c_str(), SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE) != 0;
#else
        const bool sym = symlink(db.c_str(), alias.c_str()) == 0;
        const int symErr = sym ? 0 : errno;
        const bool symLock = symlink(db.c_str(), lockAlias.c_str()) == 0;
#endif
        if (!sym) {
            NotTested("symlink_alias_same_lock", "symlink creation failed without admin, error " + std::to_string(symErr));
            NotTested("symlinked_lock_file_refused", "symlink creation failed without admin");
        } else {
            std::string a, b;
            CanonicalLockPath(db, a, e);
            CanonicalLockPath(alias, b, e);
            Check(a == b, "symlink_alias_canonical_path_same", a + " vs " + b);
            auto held = Take(db, LockMode::Shared, s);
            LockStatus s2;
            auto x = Take(alias, LockMode::Exclusive, s2);
            Check(held && !x && s2 == LockStatus::Busy, "symlink_alias_same_lock", ToString(s2));
            Check(Probe(alias, "E") == 3, "symlink_alias_same_lock_cross_process");
            if (symLock) {
                auto v = Take(victim, LockMode::Shared, s2);
                Check(!v && s2 == LockStatus::Unsupported, "symlinked_lock_file_refused", ToString(s2));
            } else {
                NotTested("symlinked_lock_file_refused", "second symlink creation failed");
            }
        }
#ifndef _WIN32
        // Directory symlink alias.
        const std::string dirAlias = mk(root + "_diralias");
        if (symlink(root.c_str(), dirAlias.c_str()) == 0) {
            std::string a, b;
            CanonicalLockPath(db, a, e);
            CanonicalLockPath(dirAlias + "/game.db", b, e);
            Check(a == b, "directory_symlink_alias_canonical_path_same", a + " vs " + b);
        }
#endif
        const std::string hsrc = mk(root + "/hl_src.db");
        const std::string hdst = mk(root + "/hl_dst.db");
        WriteText(hsrc, "h");
#ifdef _WIN32
        const bool hl = CreateHardLinkW(W(hdst).c_str(), W(hsrc).c_str(), nullptr) != 0;
#else
        const bool hl = link(hsrc.c_str(), hdst.c_str()) == 0;
#endif
        if (!hl) {
            NotTested("hardlink_alias_refused", "hardlink creation failed");
        } else {
            LockStatus s1, s2;
            auto a = Take(hsrc, LockMode::Shared, s1);
            auto b = Take(hdst, LockMode::Shared, s2);
            Check(!a && !b && s1 == LockStatus::Unsupported && s2 == LockStatus::Unsupported, "hardlink_alias_refused",
                  std::string(ToString(s1)) + "/" + ToString(s2));
        }
        // Hardlinked lock file refused.
        const std::string ldb = mk(root + "/ldb.db");
        const std::string lother = mk(root + "/lother");
        WriteText(ldb, "l");
        WriteText(lother, "o");
        mk(ldb + ".deploy.lock");
#ifdef _WIN32
        const bool hl2 = CreateHardLinkW(W(ldb + ".deploy.lock").c_str(), W(lother).c_str(), nullptr) != 0;
#else
        const bool hl2 = link(lother.c_str(), (ldb + ".deploy.lock").c_str()) == 0;
#endif
        if (hl2) {
            LockStatus s1;
            auto a = Take(ldb, LockMode::Shared, s1);
            Check(!a && s1 == LockStatus::Unsupported, "hardlinked_lock_file_refused", ToString(s1));
        } else {
            NotTested("hardlinked_lock_file_refused", "hardlink creation failed");
        }
        mk(db + ".deploy.lock");
    }

#ifndef _WIN32
    // flock is per open file description: closing ANOTHER fd of the lock file in the holder does not drop it.
    {
        auto held = Take(db, LockMode::Shared, s);
        Check(held && Probe(db, "E") == 3, "flock_held_before_other_fd_close", ToString(s));
        if (!held) throw FixtureFailure{
            "flock_other_fd_opened_and_closed; flock_not_dropped_by_other_fd_close; "
            "fcntl_control_*; drvfs_9p_refused_unsupported; pg_*"};
        const int fd2 = open(held->LockPath().c_str(), O_RDONLY | O_CLOEXEC);
        Check(fd2 >= 0 && close(fd2) == 0, "flock_other_fd_opened_and_closed");
        Check(Probe(db, "E") == 3, "flock_not_dropped_by_other_fd_close");
    }
    // Discriminating control: the same sequence with an fcntl record lock loses the lock.
    {
        const std::string ctrl = mk(root + "/fcntl_control");
        WriteText(ctrl, "c");
        const int fd = open(ctrl.c_str(), O_RDWR | O_CLOEXEC);
        struct flock fl{};
        fl.l_type = F_WRLCK;
        fl.l_whence = SEEK_SET;
        fl.l_start = 0;
        fl.l_len = 1;
        Check(fd >= 0 && fcntl(fd, F_SETLK, &fl) == 0, "fcntl_control_lock_taken");
        Check(ProbeFcntl(ctrl) == 3, "fcntl_control_lock_held_before_other_fd_close");
        const int fd2 = open(ctrl.c_str(), O_RDONLY | O_CLOEXEC);
        Check(fd2 >= 0 && close(fd2) == 0, "fcntl_control_other_fd_opened_and_closed");
        Check(ProbeFcntl(ctrl) == 0, "fcntl_control_lock_DROPPED_by_other_fd_close");
        if (fd >= 0) close(fd);
    }
    // Cross-OS: refuse WSL drvfs (9p). Observation only; no interop claim. No file is created there.
    {
        struct statfs sf{};
        if (statfs("/mnt/c", &sf) == 0 && static_cast<unsigned long>(sf.f_type) == 0x01021997ul) {
            std::string lp;
            const LockStatus r = CanonicalLockPath("/mnt/c/mmo_test_deploy_lock_probe_nonexistent.db", lp, e);
            Check(r == LockStatus::Unsupported && !Exists("/mnt/c/mmo_test_deploy_lock_probe_nonexistent.db.deploy.lock"),
                  "drvfs_9p_refused_unsupported", ToString(r));
        } else {
            NotTested("drvfs_9p_refused_unsupported", "/mnt/c is not a 9p mount here");
        }
    }
#else
    NotTested("flock_not_dropped_by_other_fd_close", "Linux-only (Windows uses LockFileEx)");
    {
        // A second handle of the same file closed in the holder process does not release a LockFileEx lock.
        auto held = Take(db, LockMode::Shared, s);
        if (!held) {
            Check(false, "win_other_handle_fixture_lock", ToString(s));
            throw FixtureFailure{"win_other_handle_opened_and_closed; win_lock_not_dropped_by_other_handle_close; pg_*"};
        }
        HANDLE h2 = CreateFileW(W(held->LockPath()).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
        Check(h2 != INVALID_HANDLE_VALUE && CloseHandle(h2), "win_other_handle_opened_and_closed");
        Check(Probe(db, "E") == 3, "win_lock_not_dropped_by_other_handle_close");
    }
#endif

#ifdef MMO_DEPLOY_LOCK_HAVE_PG
    PgTests();
#else
    NotTested("pg_*", "built without libpq");
#endif

    } catch (const FixtureFailure& failure) {
        // The failed precondition was counted before throwing; never reclassify it as a skip.
        std::printf("ABORTED: required fixture lock unavailable; dependent cases NOT EXECUTED: %s\n", failure.remaining);
    }

    std::printf("SUMMARY: %d passed, %d failed, %d not tested\n", g_pass, g_fail, g_nt);
    if (g_fail == 0) {
        for (auto it = created.rbegin(); it != created.rend(); ++it)
            if (Exists(*it)) { RemoveFile(*it); std::printf("CLEANUP: removed %s\n", it->c_str()); }
        RemoveFile(root);
        std::printf("CLEANUP: removed %s\n", root.c_str());
    } else {
        std::printf("KEPT for inspection: %s\n", root.c_str());
    }
    return g_fail == 0 ? 0 : 1;
}
