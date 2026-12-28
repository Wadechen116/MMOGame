// R-30 F2 test isolation: ctest TEST_LAUNCHER that gives every test process its OWN PostgreSQL database.
//
// Why: the schema serializer S (pg::kSchemaSerializerKey) and the deployment keys K are advisory locks, which
// PostgreSQL scopes to ONE database. Every capped open takes S exclusively (bounded by lock_timeout=3s) and every
// capped transaction takes S shared, so when many test processes share one database, one suite's opens/migrations
// queue another suite's runtime transactions until lock_timeout fires (SQLSTATE 55P03 -> Io, lost region leases).
// A deployment owns its database in production; the tests now do too.
//
// Usage (set by CMake as TEST_LAUNCHER): pg_private_db_launcher <test command...>
//  - MMO_PG_CONNINFO unset/empty: runs the command unchanged (SQLite-only runs, PG suites skip with 77 as before).
//  - otherwise: CREATE DATABASE <base>_t<pid>_<n> (same server/user), runs the command with MMO_PG_CONNINFO naming it,
//    then DROP DATABASE ... WITH (FORCE) and returns the command's exit code. If the database cannot be created the
//    launcher FAILS (exit 1); it never silently falls back to the shared database.
//  - MMO_PG_SHARED_DATABASE=1: explicit opt-out (old shared behaviour), printed.
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#define NOMINMAX
#include <windows.h>
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <libpq-fe.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

std::string Env(const char* k)
{
    const char* v = std::getenv(k);
    return v ? v : "";
}

void SetEnv(const char* k, const std::string& v)
{
#ifdef _WIN32
    _putenv_s(k, v.c_str());
#else
    setenv(k, v.c_str(), 1);
#endif
}

// libpq conninfo value quoting. Plain values stay unquoted: several suites parse MMO_PG_CONNINFO with a simple
// "key=value" splitter (e.g. PgKv), exactly like the operator-written conninfo they were given before.
std::string QuoteValue(const std::string& v)
{
    bool plain = !v.empty();
    for (char c : v) plain = plain && (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '.' || c == '-' || c == '/' || c == ':');
    if (plain) return v;
    std::string o = "'";
    for (char c : v) {
        if (c == '\'' || c == '\\') o += '\\';
        o += c;
    }
    return o + "'";
}

// Rebuild conninfo from libpq's own parse with dbname replaced; nullopt-like empty string on parse failure.
bool WithDbname(const std::string& conninfo, const std::string& db, std::string& out, std::string& base, std::string& err)
{
    char* e = nullptr;
    PQconninfoOption* opts = PQconninfoParse(conninfo.c_str(), &e);
    if (!opts) {
        err = e ? e : "conninfo parse failed";
        if (e) PQfreemem(e);
        return false;
    }
    std::string user;
    out.clear();
    for (PQconninfoOption* o = opts; o->keyword; ++o) {
        if (!o->val) continue;
        const std::string k = o->keyword;
        if (k == "dbname") { base = o->val; continue; }
        if (k == "user") user = o->val;
        out += k + "=" + QuoteValue(o->val) + " ";
    }
    PQconninfoFree(opts);
    if (base.empty()) base = user.empty() ? Env("PGDATABASE") : user;
    if (base.empty()) base = Env("PGUSER");
    out += "dbname=" + QuoteValue(db);
    return true;
}

bool Admin(const std::string& conninfo, const std::string& sql, std::string& err)
{
    PGconn* c = PQconnectdb(conninfo.c_str());
    bool ok = PQstatus(c) == CONNECTION_OK;
    if (ok) {
        PGresult* r = PQexec(c, sql.c_str());
        ok = PQresultStatus(r) == PGRES_COMMAND_OK;
        if (!ok) {
            const char* st = PQresultErrorField(r, PG_DIAG_SQLSTATE);
            err = std::string(st ? st : "-----") + " " + PQerrorMessage(c);
        }
        PQclear(r);
    } else {
        err = PQerrorMessage(c);
    }
    PQfinish(c);
    while (!err.empty() && (err.back() == '\n' || err.back() == ' ')) err.pop_back();
    return ok;
}

#ifdef _WIN32
// Child command line = our own raw command line minus argv[0] (preserves the exact quoting ctest produced).
int RunChild()
{
    const wchar_t* p = GetCommandLineW();
    bool q = false;
    while (*p && (q || (*p != L' ' && *p != L'\t'))) {
        if (*p == L'"') q = !q;
        ++p;
    }
    while (*p == L' ' || *p == L'\t') ++p;
    std::wstring cl(p);
    // Contain the process before it can run or spawn descendants. Any job/setup failure is fail-closed.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        std::fprintf(stderr, "PG-PRIVATE-DB: cannot create child job (error %lu)\n", GetLastError());
        return 1;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) {
        std::fprintf(stderr, "PG-PRIVATE-DB: cannot configure child job (error %lu)\n", GetLastError());
        CloseHandle(job);
        return 1;
    }
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, &cl[0], nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) {
        std::fprintf(stderr, "PG-PRIVATE-DB: cannot start the test command (error %lu)\n", GetLastError());
        CloseHandle(job);
        return 1;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess) || ResumeThread(pi.hThread) == DWORD(-1)) {
        std::fprintf(stderr, "PG-PRIVATE-DB: cannot contain/resume child (error %lu)\n", GetLastError());
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(job);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 1;
    }
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess(pi.hProcess, &code)) {
        std::fprintf(stderr, "PG-PRIVATE-DB: cannot wait/read child result (error %lu)\n", GetLastError());
        code = 1;
    }
    // Closing also stops any child descendants before the caller drops its private database.
    CloseHandle(job);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    std::fflush(stdout);
    return int(code);
}
#else
int RunChild(char** argv)
{
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid == 0) {
        execvp(argv[1], argv + 1);
        std::perror("PG-PRIVATE-DB: exec");
        _exit(127);
    }
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) < 0) return 1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WIFSIGNALED(st) ? WTERMSIG(st) : 0);
}
#endif

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: pg_private_db_launcher <command...>\n");
        return 2;
    }
#ifdef _WIN32
    (void)argv;
    auto run = [] { return RunChild(); };
#else
    auto run = [&] { return RunChild(argv); };
#endif
    const std::string conninfo = Env("MMO_PG_CONNINFO");
    if (conninfo.empty()) return run();
    if (Env("MMO_PG_SHARED_DATABASE") == "1") {
        std::printf("PG-PRIVATE-DB: MMO_PG_SHARED_DATABASE=1, using the shared database (no isolation)\n");
        return run();
    }
#ifdef _WIN32
    const long pid = long(_getpid());
#else
    const long pid = long(getpid());
#endif
    const auto ns = std::chrono::steady_clock::now().time_since_epoch().count();
    std::string base, priv, admin, err;
    if (!WithDbname(conninfo, "x", priv, base, err)) {
        std::printf("PG-PRIVATE-DB: FAIL bad MMO_PG_CONNINFO: %s\n", err.c_str());
        return 1;
    }
    std::string db;
    for (char c : base) db += (std::isalnum(static_cast<unsigned char>(c)) || c == '_') ? char(std::tolower(static_cast<unsigned char>(c))) : '_';
    if (db.empty() || std::isdigit(static_cast<unsigned char>(db[0]))) db = "mmo" + db;
    const std::string suffix = "_t" + std::to_string(pid) + "_" + std::to_string(static_cast<unsigned long long>(ns) % 1000000007ULL);
    if (db.size() + suffix.size() > 63) db.resize(63 - suffix.size());
    db += suffix;
    WithDbname(conninfo, db, priv, base, err);
    WithDbname(conninfo, base, admin, base, err);  // admin connection: the configured (shared) database
    if (!Admin(admin, "CREATE DATABASE " + db, err)) {
        std::printf("PG-PRIVATE-DB: FAIL CREATE DATABASE %s: %s (needs CREATEDB; set MMO_PG_SHARED_DATABASE=1 to opt out)\n",
                    db.c_str(), err.c_str());
        return 1;
    }
    std::printf("PG-PRIVATE-DB: database %s (base %s)\n", db.c_str(), base.c_str());
    std::fflush(stdout);
    SetEnv("MMO_PG_CONNINFO", priv);
    const int rc = run();
    if (!Admin(admin, "DROP DATABASE IF EXISTS " + db + " WITH (FORCE)", err)) {
        std::printf("PG-PRIVATE-DB: FAIL DROP DATABASE %s: %s\n", db.c_str(), err.c_str());
        return rc == 0 ? 1 : rc;  // a leaked database is a failure, never silent
    }
    std::printf("PG-PRIVATE-DB: dropped %s\n", db.c_str());
    return rc;
}
