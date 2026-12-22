// Schema16 E3: MMOGameServer --exp-profile / --db-instance-id CLI negative controls (child process).
// Usage: server_cli_exp16_tests <MMOGameServer path> <scratch dir>
// Every case must be refused before the listener (the child exits by itself; a started listener would hang the
// test until the ctest timeout) and must not create the --db file. The positive start (build 2 + SQLite + exact id on a
// real v16 file) and the wrong-id / v15 refusals of the same Initialize path are covered in-process by
// gameserver_exp16_tests (e3-e2e, e3-refuse-identity, e3-refuse-v15).
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>
#ifdef _WIN32
#define popen _popen
#define pclose _pclose
#else
#include <sys/wait.h>
#endif

static int g_fail = 0, g_pass = 0;
static std::string g_exe;

static int RunChild(const std::vector<std::string>& args, std::string& out)
{
    std::string cmd = "\"" + g_exe + "\"";
    for (const auto& a : args) cmd += " \"" + a + "\"";
    cmd += " 2>&1";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips the outer quotes
#endif
    out.clear();
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return -1;
    char buf[512];
    while (fgets(buf, sizeof buf, p)) out += buf;
    const int st = pclose(p);
#ifdef _WIN32
    return st;
#else
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
}

static void Case(const char* name, const std::vector<std::string>& args, const std::string& db, bool wantExit2)
{
    std::string out;
    const int rc = RunChild(args, out);
    std::error_code ec;
    const bool created = !db.empty() && std::filesystem::exists(std::filesystem::u8path(db), ec);
    const bool ok = (wantExit2 ? rc == 2 : (rc != 0 && rc != -1)) && !created;
    std::printf("%s: %s rc=%d dbCreated=%d\n", ok ? "PASS" : "FAIL", name, rc, (int)created);
    if (!ok) std::printf("--- child output ---\n%s--------------------\n", out.c_str());
    (ok ? g_pass : g_fail)++;
}

int main(int argc, char** argv)
{
    if (argc < 3) { std::printf("usage: server_cli_exp16_tests <MMOGameServer> <scratch dir>\n"); return 2; }
    g_exe = argv[1];
    const std::string db = std::string(argv[2]) + "/server_cli_exp16_never_created.db";
    std::error_code ec;
    for (const char* sfx : { "", "-wal", "-shm" }) std::filesystem::remove(std::filesystem::u8path(db + sfx), ec);
    const std::string goodId = "cli_exp16_instance";
    auto base = [&](const char* build) {
        return std::vector<std::string>{ "--db", db, "--port", "45992", "--exp-profile", "exp16", "--required-client-build", build };
    };
    auto with = [](std::vector<std::string> v, std::initializer_list<std::string> more) { v.insert(v.end(), more); return v; };

    Case("exp16 build2 without --db-instance-id", base("2"), db, true);
    Case("exp16 build1 with a valid id", with(base("1"), { "--db-instance-id", goodId }), db, true);
    // Build1 refusal is covered explicitly above. The release default is now Build2: the gate passes and the
    // never-created database is refused at the protected open (non-zero, not 2), nothing created.
    Case("exp16 default build (Build2) with a valid id", { "--db", db, "--port", "45992", "--exp-profile", "exp16", "--db-instance-id", goodId }, db, false);
    Case("--db-instance-id too short", with(base("2"), { "--db-instance-id", "short" }), db, true);
    Case("--db-instance-id bad charset", with(base("2"), { "--db-instance-id", "bad id!!x" }), db, true);
    Case("--db-instance-id missing value", with(base("2"), { "--db-instance-id" }), db, true);
    Case("--exp-profile unknown", { "--db", db, "--port", "45992", "--exp-profile", "exp17" }, db, true);
    // PostgreSQL is a protected Exp16 backend (normal PG lane): the gate itself no longer refuses it, so the gate
    // conditions are still enforced first (exit 2) and an unreachable/unverifiable PG store is refused at the
    // protected V16 open (non-zero, not 2), before the listener, with nothing created.
    const std::string pgUrl = "postgres:host=127.0.0.1 port=1 dbname=none";
    Case("exp16 on postgres without --db-instance-id", { "--db", pgUrl, "--port", "45992", "--exp-profile", "exp16",
                                                         "--required-client-build", "2" }, db, true);
    Case("exp16 on postgres with build 1", { "--db", pgUrl, "--port", "45992", "--exp-profile", "exp16",
                                             "--required-client-build", "1", "--db-instance-id", goodId }, db, true);
    Case("exp16 on an unreachable postgres url", { "--db", pgUrl, "--port", "45992", "--exp-profile", "exp16",
                                                   "--required-client-build", "2", "--db-instance-id", goodId }, db, false);
    // All gate conditions hold, but no schema-16 file exists: the capped V16 store open refuses (before the listener).
    Case("exp16 gate ok, missing v16 file", with(base("2"), { "--db-instance-id", goodId }), db, false);
    for (const char* sfx : { "", "-wal", "-shm" }) std::filesystem::remove(std::filesystem::u8path(db + sfx), ec);
    std::printf("server_cli_exp16_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
