#include "GameThreadPriority.h"
#include <cstring>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace mmo::core {

bool ParseGameThreadPriority(const char* t, GameThreadPriority& out)
{
    if (!t) return false;
    if (!std::strcmp(t, "normal")) { out = GameThreadPriority::Normal; return true; }
    if (!std::strcmp(t, "above")) { out = GameThreadPriority::Above; return true; }
    if (!std::strcmp(t, "high")) { out = GameThreadPriority::High; return true; }
    return false;  // includes "realtime" / "time_critical": never accepted
}

bool ParseGameThreadAffinity(const char* t, int& out)
{
    if (!t || !*t || std::strlen(t) > 2) return false;
    int v = 0;
    for (const char* p = t; *p; ++p)
    {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (*p - '0');
    }
    if (v > 63) return false;
    out = v;
    return true;
}

const char* ToString(GameThreadPriority p)
{
    switch (p)
    {
    case GameThreadPriority::Above: return "above";
    case GameThreadPriority::High: return "high";
    default: return "normal";
    }
}

bool ApplyGameThreadSched(const GameThreadSchedOptions& o, std::string& log)
{
    if (IsNoop(o)) { log = "[SCHED] game thread: OS default (no priority/affinity flag)"; return true; }
    bool ok = true;
    log = "[SCHED] game thread:";
#ifdef _WIN32
    if (o.priorityGiven)
    {
        // THREAD_PRIORITY_HIGHEST is the ceiling here; TIME_CRITICAL / REALTIME_PRIORITY_CLASS are never used.
        int level = o.priority == GameThreadPriority::High    ? THREAD_PRIORITY_HIGHEST
                    : o.priority == GameThreadPriority::Above ? THREAD_PRIORITY_ABOVE_NORMAL
                                                              : THREAD_PRIORITY_NORMAL;
        bool r = SetThreadPriority(GetCurrentThread(), level) != 0;
        ok &= r;
        log += std::string(" priority=") + ToString(o.priority) + (r ? " applied" : " FAILED err=" + std::to_string(GetLastError()));
        if (r) log += " (now " + std::to_string(GetThreadPriority(GetCurrentThread())) + ")";
    }
    if (o.affinityCpu >= 0)
    {
        DWORD_PTR mask = DWORD_PTR(1) << o.affinityCpu;
        bool r = SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
        ok &= r;
        log += " affinity=cpu" + std::to_string(o.affinityCpu) + (r ? " applied" : " FAILED err=" + std::to_string(GetLastError()));
    }
#else
    // POSIX: raising nice/SCHED_* needs CAP_SYS_NICE, which this server must not require. Report, do not change.
    if (o.priorityGiven) log += std::string(" priority=") + ToString(o.priority) + " ignored (non-Windows: no unprivileged raise)";
    if (o.affinityCpu >= 0) log += " affinity=cpu" + std::to_string(o.affinityCpu) + " ignored (non-Windows)";
#endif
    return ok;
}

}  // namespace mmo::core
