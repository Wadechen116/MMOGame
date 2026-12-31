#pragma once
// Login deadline with a paused server queue (lane loginpool, R-66).
// The 30 s login deadline (NetworkPolicy::LoginTimeoutMs) measures the CLIENT's time to authenticate. Time a session
// spends waiting for the server's own password KDF (Login / Register posted, reply not back yet: the "auth wait") is
// not the client's fault, so it is PAUSED: the deadline is acceptedAt + loginTimeout + total auth-wait time.
// Hard bound (slowloris): no unauthenticated session lives longer than hardCapMs after accept, waits included.
// A client that never sends Login is never in an auth wait, so it is closed at loginTimeout exactly as before.
#include <cstdint>

namespace LoginDeadline
{
    constexpr uint64_t DefaultHardCapMs = 120000;  // 4 x LoginTimeoutMs: > 70 queued KDFs (~23 s on 4 threads)

    enum class Verdict { Live, Expired, HardCap };

    // waitedMs: closed auth waits so far; waitSince: start of the open wait (0 = none).
    inline Verdict Check(uint64_t now, uint64_t acceptedAt, uint64_t waitedMs, uint64_t waitSince,
                         uint64_t loginTimeoutMs, uint64_t hardCapMs)
    {
        if (now < acceptedAt) return Verdict::Live;
        const uint64_t age = now - acceptedAt;
        if (age >= hardCapMs) return Verdict::HardCap;
        uint64_t paused = waitedMs + ((waitSince != 0 && now >= waitSince) ? now - waitSince : 0);
#ifdef LOGINPOOL_MUTANT_TIMER_COUNTS_QUEUE
        paused = 0;  // mutant: the server's own queue counts against the client (the R-66 bug)
#endif
        if (paused > age) paused = age;
        return age - paused >= loginTimeoutMs ? Verdict::Expired : Verdict::Live;
    }
}
