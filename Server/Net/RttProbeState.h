#pragma once
// Server-side RTT probe state (lag-compensation design r2, §3.2/§3.3).
// Pure per-session state: no sockets, no GameServer wiring. Clock and RNG are
// injected (production: monotonic ms clock and a CSPRNG).
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "../../Shared/ServerProbeWire.h"

namespace RttProbe {

enum class AttackKind : std::uint8_t { BasicAttack, Skill, MonsterToPlayer, Pickup };

enum class PongResult : std::uint8_t {
    Accepted,
    NoPending,        // nothing outstanding (includes duplicates of a consumed pong)
    WrongSession,
    WrongGeneration,
    NonceMismatch,
    SeqMismatch,
    Expired,          // matched the pending probe but arrived after the timeout
};

struct Config {
    std::uint64_t intervalMs = 2000;   // min gap between pings
    std::uint64_t timeoutMs = 5000;    // pending probe lifetime
    double ewmaAlpha = 1.0 / 8.0;
    double rttCapMs = 300.0;           // user decision
    double skillCapTiles = 0.75;       // user decision
    double basicCapTiles = 0.5;        // user decision
    double snapshotPhaseMs = 33.3;     // per (N - 1)
    std::uint32_t firstSeq = 0;
};

class RttProbeState {
public:
    static constexpr std::size_t kWindow = 10;
    static constexpr int kMaxNonceDraws = 16;
    using Clock = std::function<std::uint64_t()>; // monotonic ms
    using Rng = std::function<std::uint64_t()>;

    RttProbeState(std::uint64_t sessionId, std::uint32_t generation, Clock clock, Rng rng,
                  Config cfg = {});

    // Issues a ping if none is pending (an expired pending probe is dropped
    // first) and the interval has elapsed. Call right after a successful
    // synchronous enqueue is guaranteed; the send time is taken from the clock.
    bool TryIssuePing(ServerProbeWire::Ping& out);

    PongResult OnPong(std::uint64_t sessionId, std::uint32_t generation,
                      const ServerProbeWire::Pong& pong);

    // The issued ping could not be encoded or enqueued (codec cleared its output, or the
    // outbox refused): drop the pending probe so it is never treated as outstanding.
    void CancelPending() { m_pending = false; }

    // Reconnect / world-generation change: samples and pending probe are discarded.
    void ResetGeneration(std::uint32_t generation);

    bool HasPending() const { return m_pending; }
    bool HasSample() const { return m_count > 0; }
    std::uint32_t Generation() const { return m_generation; }
    double EwmaMs() const { return m_ewma; }
    double WindowMinMs() const;
    double RttCompMs() const;          // min(EWMA, window min); 0 with no sample
    std::uint64_t ExpiredCount() const { return m_expired; }

    // extra = min(vTarget * lagMs / 1000, cap[kind]);
    // lagMs = min(rttComp, cap) + (N-1)*phase + interpMs. 0 for monster/pickup or no sample.
    double CompensationTiles(AttackKind kind, double vTargetTilesPerSec,
                             std::uint32_t snapshotIntervalN, double interpMs) const;

private:
    void AddSample(double rttMs);

    std::uint64_t m_session;
    std::uint32_t m_generation;
    Clock m_clock;
    Rng m_rng;
    Config m_cfg;

    bool m_pending = false;
    std::uint64_t m_pendingNonce = 0;
    std::uint32_t m_pendingSeq = 0;
    std::uint64_t m_pendingSentMs = 0;
    bool m_everIssued = false;
    std::uint64_t m_lastIssueMs = 0;
    std::uint32_t m_nextSeq;

    std::array<double, kWindow> m_window{};
    std::size_t m_count = 0;  // samples in window (<= kWindow)
    std::size_t m_head = 0;
    double m_ewma = 0.0;
    std::uint64_t m_expired = 0;
};

} // namespace RttProbe
