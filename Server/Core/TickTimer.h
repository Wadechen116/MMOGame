#pragma once
// Precise short sleeps for the game loop's tick schedule (owner: Claude lane).
// Windows waits (Sleep, condition variable timeouts) round to the system timer resolution, 15.6 ms by default, which
// made ticks start up to one timer period late. HighResTickTimer owns, for its lifetime:
//  - a high-resolution waitable timer (CreateWaitableTimerExW + CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, Windows 10
//    1803+), which sleeps precisely without changing the process timer resolution; or, if that is unavailable,
//  - timeBeginPeriod(1) (process-wide 1 ms resolution), released by timeEndPeriod(1) in the destructor.
// Elsewhere it is a plain std::this_thread::sleep_for (already precise on Linux).
#include <chrono>
#include <cstdint>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <timeapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "winmm.lib")
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace mmo::core {

class HighResTickTimer {
public:
    enum class Mode { Precise, HighResWaitableTimer, TimeBeginPeriod1, Coarse };

    HighResTickTimer()
    {
#ifdef _WIN32
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (timer_) { mode_ = Mode::HighResWaitableTimer; return; }
        if (timeBeginPeriod(1) == TIMERR_NOERROR) { periodRaised_ = true; mode_ = Mode::TimeBeginPeriod1; return; }
        mode_ = Mode::Coarse;
#endif
    }
    ~HighResTickTimer()
    {
#ifdef _WIN32
        if (timer_) CloseHandle(timer_);
        if (periodRaised_) timeEndPeriod(1);
#endif
    }
    HighResTickTimer(const HighResTickTimer&) = delete;
    HighResTickTimer& operator=(const HighResTickTimer&) = delete;

    Mode GetMode() const { return mode_; }
    // True when only SleepUs is precise and other timed waits (condition variables) still use the coarse system
    // timer resolution: the caller should keep a margin before its deadline and finish with SleepUs.
    bool CoarseWaits() const { return mode_ == Mode::HighResWaitableTimer || mode_ == Mode::Coarse; }
    // Granularity of other timed waits in microseconds (worst-case overshoot), for the caller's margin.
    uint64_t CoarseWaitUs() const { return CoarseWaits() ? 16000 : 1000; }
    const char* ModeName() const
    {
        switch (mode_) {
        case Mode::Precise: return "precise";
        case Mode::HighResWaitableTimer: return "high-resolution waitable timer";
        case Mode::TimeBeginPeriod1: return "timeBeginPeriod(1)";
        case Mode::Coarse: return "coarse (default timer resolution)";
        }
        return "?";
    }

    // Blocks the calling thread for about `us` microseconds (no network wake-up).
    void SleepUs(uint64_t us)
    {
        if (!us) return;
#ifdef _WIN32
        if (timer_) {
            LARGE_INTEGER due;
            due.QuadPart = -static_cast<LONGLONG>(us * 10);  // relative, 100 ns units
            if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer_, INFINITE);
                return;
            }
        }
        Sleep(static_cast<DWORD>((us + 999) / 1000));
#else
        std::this_thread::sleep_for(std::chrono::microseconds(us));
#endif
    }

private:
    Mode mode_ = Mode::Precise;
#ifdef _WIN32
    HANDLE timer_ = nullptr;
    bool periodRaised_ = false;
#endif
};

} // namespace mmo::core
