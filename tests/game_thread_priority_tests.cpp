// R-67: --game-thread-priority / --game-thread-affinity parsing; default is a no-op.
#include "GameThreadPriority.h"
#include <cstdio>
#include <string>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif
using namespace mmo::core;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main()
{
    GameThreadPriority p = GameThreadPriority::Above;
    CHECK(ParseGameThreadPriority("normal", p) && p == GameThreadPriority::Normal);
    CHECK(ParseGameThreadPriority("above", p) && p == GameThreadPriority::Above);
    CHECK(ParseGameThreadPriority("high", p) && p == GameThreadPriority::High);
    for (const char* bad : {"", "HIGH", "realtime", "time_critical", "highest", "high ", "1", "abovee"})
    {
        p = GameThreadPriority::Above;
        CHECK(!ParseGameThreadPriority(bad, p) && p == GameThreadPriority::Above);
    }
    CHECK(!ParseGameThreadPriority(nullptr, p));

    int cpu = -1;
    CHECK(ParseGameThreadAffinity("0", cpu) && cpu == 0);
    CHECK(ParseGameThreadAffinity("63", cpu) && cpu == 63);
    for (const char* bad : {"", "-1", "64", "100", "1a", " 1", "+1", "0x1"})
    {
        cpu = 7;
        CHECK(!ParseGameThreadAffinity(bad, cpu) && cpu == 7);
    }
    CHECK(!ParseGameThreadAffinity(nullptr, cpu));

    GameThreadSchedOptions def;
    CHECK(IsNoop(def));
    std::thread([&] {
#ifdef _WIN32
        int before = GetThreadPriority(GetCurrentThread());
        DWORD_PTR procMask = 0, sysMask = 0;
        GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
#endif
        std::string log;
        CHECK(ApplyGameThreadSched(def, log));
        CHECK(log.find("OS default") != std::string::npos);
#ifdef _WIN32
        CHECK(GetThreadPriority(GetCurrentThread()) == before);
        // affinity untouched: setting the process mask back returns the previous (== process) mask
        DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), procMask);
        CHECK(prev == procMask);
        GameThreadSchedOptions hi; hi.priority = GameThreadPriority::High; hi.priorityGiven = true;
        CHECK(!IsNoop(hi));
        CHECK(ApplyGameThreadSched(hi, log));
        CHECK(GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_HIGHEST);
        CHECK(log.find("priority=high applied") != std::string::npos);
        GameThreadSchedOptions ab; ab.priority = GameThreadPriority::Above; ab.priorityGiven = true;
        CHECK(ApplyGameThreadSched(ab, log) && GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_ABOVE_NORMAL);
        GameThreadSchedOptions aff; aff.affinityCpu = 0;
        CHECK(ApplyGameThreadSched(aff, log) && log.find("affinity=cpu0 applied") != std::string::npos);
#endif
    }).join();
    std::printf(g_fail ? "game_thread_priority_tests: %d FAILED\n" : "game_thread_priority_tests: OK\n", g_fail);
    return g_fail ? 1 : 0;
}
