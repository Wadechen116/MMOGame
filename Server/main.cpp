#include <cctype>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include "Core/GameServer.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

// Usage: MMOGameServer [--db PATH] [--port N] [--kdf-iterations N] [--monsters N] [--seed S] [--verbose] [--map-size N] [--spawn-random]
//   --monsters/--seed: deterministic test fixtures; --verbose: per-packet logs
//   --db              SQLite file (default: mmogame.db next to the executable)
//   --port            TCP port (default: SERVER_PORT)
//   --kdf-iterations  PBKDF2 work factor for new/upgraded password hashes (default 600000; tests may lower it)
// Stop: Ctrl+C / CTRL_BREAK_EVENT (Windows) or SIGINT / SIGTERM (POSIX) -> saves every online character,
// closes the DB, exits 0 (3 = some snapshots could not be written to the DB and were quarantined to
// <db>.unsaved-<time>.txt). Windows console close waits up to 4.5 s (not verified by tests).

#ifdef _WIN32
// Signaled after Run() returned (all characters saved or quarantined).
static HANDLE g_shutdownComplete = nullptr;

static BOOL WINAPI OnConsoleCtrl(DWORD type)
{
    switch (type)
    {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
        GameServer::RequestStop();
        return TRUE;
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
        // Windows terminates the process when this handler returns (hard limit ~5 s for close),
        // so wait here for the save to finish instead of returning immediately.
        GameServer::RequestStop();
        if (g_shutdownComplete) WaitForSingleObject(g_shutdownComplete, 4500);
        return TRUE;
    }
    return FALSE;
}

static void InstallStopHandlers()
{
    g_shutdownComplete = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(OnConsoleCtrl, TRUE);
}

static void SignalShutdownComplete()
{
    if (g_shutdownComplete) SetEvent(g_shutdownComplete);
}
#else
extern "C" void OnStopSignal(int) { GameServer::RequestStop(); }  // only touches a lock-free atomic

static void InstallStopHandlers()
{
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = OnStopSignal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);  // a closed peer must not kill the server
}

static void SignalShutdownComplete() {}
#endif

static std::string DefaultDbPath(const char* argv0)
{
    std::error_code ec;
    std::filesystem::path exe = std::filesystem::absolute(argv0 ? argv0 : "", ec);
    if (ec || !exe.has_parent_path()) return "mmogame.db";
    return (exe.parent_path() / "mmogame.db").string();
}

static bool ParseUint(const char* s, unsigned long minV, unsigned long maxV, unsigned long& out)
{
    char* end = nullptr;
    unsigned long v = strtoul(s, &end, 10);
    if (!s[0] || *end || v < minV || v > maxV) return false;
    out = v;
    return true;
}

// Instance ids appear in logs/metrics JSON and later in the registry: keep them to a safe charset.
static bool ValidInstanceId(const char* s)
{
    size_t n = strlen(s);
    if (n == 0 || n > 32) return false;
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)s[i]) && s[i] != '_' && s[i] != '-') return false;
    return true;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::string dbPath = DefaultDbPath(argc > 0 ? argv[0] : nullptr);
    unsigned long port = SERVER_PORT;
    unsigned long kdf = 600000;
    unsigned long monsters = 0, seed = 0, mapSize = MAP_WIDTH, mapId = 1;
    std::string instanceId = "1";
    bool haveMonsters = false, verbose = false, spawnRandom = false;
    for (int i = 1; i < argc; i++)
    {
        bool hasValue = i + 1 < argc;
        if (!strcmp(argv[i], "--db") && hasValue) dbPath = argv[++i];
        else if (!strcmp(argv[i], "--port") && hasValue && ParseUint(argv[i + 1], 1, 65535, port)) i++;
        else if (!strcmp(argv[i], "--kdf-iterations") && hasValue && ParseUint(argv[i + 1], 1000, 2000000, kdf)) i++;
        else if (!strcmp(argv[i], "--monsters") && hasValue && ParseUint(argv[i + 1], 0, 100000, monsters)) { haveMonsters = true; i++; }
        else if (!strcmp(argv[i], "--seed") && hasValue && ParseUint(argv[i + 1], 1, 4294967295ul, seed)) i++;
        else if (!strcmp(argv[i], "--verbose")) verbose = true;
        else if (!strcmp(argv[i], "--spawn-random")) spawnRandom = true;
        else if (!strcmp(argv[i], "--map-id") && hasValue && ParseUint(argv[i + 1], 1, 65535, mapId)) i++;
        else if (!strcmp(argv[i], "--instance-id") && hasValue && ValidInstanceId(argv[i + 1])) instanceId = argv[++i];
        else if (!strcmp(argv[i], "--map-size") && hasValue && ParseUint(argv[i + 1], 100, 8192, mapSize)) i++;
        else
        {
            printf("Usage: %s [--db PATH] [--port 1-65535] [--kdf-iterations 1000-2000000] [--monsters N] [--seed S] [--verbose] [--map-size 100-8192] [--spawn-random] [--map-id 1-65535] [--instance-id [A-Za-z0-9_-]{1,32}]\n", argv[0]);
            return 2;
        }
    }

    InstallStopHandlers();
    auto& server = GameServer::GetInstance();
    GameServer::Options opt;
    opt.port = (uint16_t)port;
    opt.dbPath = dbPath;
    opt.kdfIterations = (uint32_t)kdf;
    opt.monsters = haveMonsters ? (int)monsters : -1;
    opt.seed = (uint32_t)seed;
    opt.verbose = verbose;
    opt.mapSize = (int)mapSize;
    opt.spawnRandom = spawnRandom;
    opt.mapId = (uint32_t)mapId;
    opt.instanceId = instanceId;
    if (!server.Initialize(opt))
    {
        printf("Failed to initialize server on port %lu\n", port);
        return 1;
    }

    int code = server.Run();  // returns after a stop request, once all characters are saved (0) or quarantined (3)
    SignalShutdownComplete();
    return code;
}
