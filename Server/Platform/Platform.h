#pragma once
// Portable replacements for the Win32/CRT calls the game core used (owner: Claude lane).
// Header-only, C++17. Keep the core free of <windows.h>.
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mmo::platform {

// Monotonic milliseconds. On Windows this is GetTickCount64 on purpose: the network layer stamps
// session deadlines and lastHeartbeat with it, and the core compares against them.
inline uint64_t NowMs()
{
#ifdef _WIN32
    return GetTickCount64();
#else
    using namespace std::chrono;
    return (uint64_t)duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
#endif
}

// Monotonic microseconds for measurements (steady_clock on every platform).
inline uint64_t NowUs()
{
    using namespace std::chrono;
    return (uint64_t)duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

inline void SleepMs(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Truncating, always NUL-terminated copy into a fixed char array (replaces strncpy_s(dst, src, sizeof(dst)-1)).
template <size_t N>
inline void CopyStr(char (&dst)[N], const char* src)
{
    static_assert(N > 0, "empty buffer");
    size_t i = 0;
    if (src)
        for (; i + 1 < N && src[i]; ++i) dst[i] = src[i];
    dst[i] = '\0';
}

template <size_t N>
inline void CopyStr(char (&dst)[N], const std::string& src) { CopyStr(dst, src.c_str()); }

} // namespace mmo::platform
