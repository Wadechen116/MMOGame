#pragma once
// GameServer-side wiring of the RTT probe (lag-compensation design r2 §3.1-§3.3).
// --lag-comp off (default): GameServer does not even construct LagCompManager; every
// call site is guarded so behaviour and bytes are identical to the unwired server.
// probe: pings are issued through an injected sink and RTT is collected; no compensation.
// on: CompensationTiles is added to player->monster basic attack / skill range checks only.
//
// Protocol gating (rule: never invent an opcode): S2C 1060 ServerProbePing and
// C2S 59 ServerProbePong exist only in Shared/ServerProbeWire.h, not in the release
// Shared/Protocol.h PacketType. Until the release profile adds them, the production ping
// sink is empty (no ping is ever issued, TryIssuePing is never called) and C2S 59 is NOT
// dispatched by the packet handler: it stays an unknown opcode in every mode. Tests drive
// the sink and OnPongBody directly.
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>

#include "RttProbeState.h"

namespace RttProbe {

inline constexpr bool kProbeOpcodesInReleaseProtocol = false;  // see header comment

enum class LagCompMode : std::uint8_t { Off, Probe, On };

inline bool ParseLagCompMode(const char* s, LagCompMode& out)
{
    if (!s) return false;
    if (!std::strcmp(s, "off")) { out = LagCompMode::Off; return true; }
    if (!std::strcmp(s, "probe")) { out = LagCompMode::Probe; return true; }
    if (!std::strcmp(s, "on")) { out = LagCompMode::On; return true; }
    return false;
}
inline const char* ToString(LagCompMode m)
{
    return m == LagCompMode::On ? "on" : m == LagCompMode::Probe ? "probe" : "off";
}

// Per-entity path-length ring of the last 16 ticks (§3.1). vTarget = path length of the
// newest 15 steps / (15 / tickHz), clamped to the entity's legal max speed. Death, respawn
// and teleport (a step longer than maxStepTiles) clear it: never counted as high speed.
class SpeedRing {
public:
    static constexpr std::size_t kTicks = 16;
    static constexpr std::size_t kSumTicks = 15;

    void Clear() { m_count = 0; m_head = 0; m_hasPos = false; }
    void Observe(bool alive, float x, float y, float maxStepTiles)
    {
        if (!alive) { Clear(); return; }
        if (!m_hasPos) { m_hasPos = true; m_x = x; m_y = y; return; }
        const double dx = double(x) - m_x, dy = double(y) - m_y;
        const double step = std::sqrt(dx * dx + dy * dy);
        m_x = x; m_y = y;
        if (!std::isfinite(step) || step > maxStepTiles) { m_count = 0; m_head = 0; return; }  // teleport: re-anchor
        m_steps[m_head] = step;
        m_head = (m_head + 1) % kTicks;
        if (m_count < kTicks) ++m_count;
    }
    double TilesPerSec(int tickHz, double maxSpeed) const
    {
        if (m_count == 0 || tickHz <= 0) return 0.0;
        const std::size_t n = m_count < kSumTicks ? m_count : kSumTicks;
        double sum = 0.0;
        for (std::size_t i = 0; i < n; ++i) sum += m_steps[(m_head + kTicks - 1 - i) % kTicks];
        // Fixed 0.5 s denominator (15 ticks at 30 Hz) even when fewer samples exist: a young
        // ring can only under-estimate.
        const double v = sum / (double(kSumTicks) / double(tickHz));
        return v < maxSpeed ? v : maxSpeed;
    }
    std::size_t Count() const { return m_count; }

private:
    std::array<double, kTicks> m_steps{};
    std::size_t m_count = 0, m_head = 0;
    bool m_hasPos = false;
    double m_x = 0.0, m_y = 0.0;
};

struct LagCompCounters {
    std::uint64_t pingsSent = 0;       // TryIssuePing + encode + synchronous enqueue all succeeded
    std::uint64_t pingsRefused = 0;    // issued then cancelled: encode failed or outbox refused
    std::uint64_t pongsMatched = 0;    // Accepted
    std::uint64_t pongsMismatched = 0; // malformed / no pending / wrong session|generation / nonce|seq mismatch
    std::uint64_t pongsExpired = 0;    // pending dropped on timeout (in TryIssuePing or a late pong)
    std::uint64_t unsupportedSessions = 0; // gauge: last tick, sessions without the probe capability (no ping)
    std::uint64_t compUnsupported = 0;     // range checks forced to 0 because the client lacks the capability
    std::uint64_t compChecks = 0;      // on-mode compensated range checks
    std::uint64_t compApplied = 0;     // ... with extra > 0
    double compMaxTiles = 0.0;
    std::array<std::uint64_t, 4> compHist{};  // (0,0.25] (0.25,0.5] (0.5,0.75] (0.75,inf)

    void Reset() { *this = LagCompCounters{}; }
    void NoteComp(double extra)
    {
        ++compChecks;
        if (!(extra > 0.0)) return;
        ++compApplied;
        if (extra > compMaxTiles) compMaxTiles = extra;
        compHist[extra <= 0.25 ? 0 : extra <= 0.5 ? 1 : extra <= 0.75 ? 2 : 3]++;
    }
    std::string Json(LagCompMode mode, std::size_t sessions) const
    {
        char buf[640];
        std::snprintf(buf, sizeof(buf),
            "{\"mode\":\"%s\",\"wire\":\"%s\",\"sessions\":%zu,\"pings_sent\":%llu,\"pings_refused\":%llu,"
            "\"pongs_matched\":%llu,\"pongs_mismatched\":%llu,\"pongs_expired\":%llu,\"comp_checks\":%llu,"
            "\"unsupported_sessions\":%llu,\"comp_unsupported\":%llu,\"comp_applied\":%llu,\"comp_max_tiles\":%.4f,\"comp_hist\":[%llu,%llu,%llu,%llu]}",
            ToString(mode), kProbeOpcodesInReleaseProtocol ? "release" : "stubbed", sessions,
            (unsigned long long)pingsSent, (unsigned long long)pingsRefused, (unsigned long long)pongsMatched,
            (unsigned long long)pongsMismatched, (unsigned long long)pongsExpired, (unsigned long long)compChecks,
            (unsigned long long)unsupportedSessions, (unsigned long long)compUnsupported, (unsigned long long)compApplied, compMaxTiles, (unsigned long long)compHist[0],
            (unsigned long long)compHist[1], (unsigned long long)compHist[2], (unsigned long long)compHist[3]);
        return buf;
    }
};

// Per-session probe states bound to the GameServer session generation (u64; a change of
// the value -> ResetGeneration: pending probe and filter discarded).
class LagCompManager {
public:
    using Clock = RttProbeState::Clock;
    using Rng = RttProbeState::Rng;
    // Returns true only when the ping frame was synchronously enqueued in the session outbox.
    using PingSink = std::function<bool(std::uint32_t sid, const ServerProbeWire::Bytes& body)>;

    LagCompManager(LagCompMode mode, Clock clock, Rng rng, Config cfg = {})
        : m_mode(mode), m_clock(std::move(clock)), m_rng(std::move(rng)), m_cfg(cfg) {}

    LagCompMode Mode() const { return m_mode; }
    LagCompCounters& Counters() { return m_counters; }
    const LagCompCounters& Counters() const { return m_counters; }
    std::size_t Sessions() const { return m_sessions.size(); }

    void MaybePing(std::uint32_t sid, std::uint64_t generation, const PingSink& sink)
    {
        if (m_mode == LagCompMode::Off || !sink) return;  // stub sink: TryIssuePing never called
        Entry& e = Get(sid, generation);
        const std::uint64_t expBefore = e.state.ExpiredCount();
        ServerProbeWire::Ping ping;
        const bool issued = e.state.TryIssuePing(ping);  // bounded nonce draws; refusal is fine
        m_counters.pongsExpired += e.state.ExpiredCount() - expBefore;
        if (!issued) return;
        ServerProbeWire::Bytes body;
        if (!ServerProbeWire::EncodePing(ping, body) || !sink(sid, body)) {
            e.state.CancelPending();  // codec cleared output / outbox refused: never a pending probe
            m_counters.pingsRefused++;
            return;
        }
        m_counters.pingsSent++;
    }

    PongResult OnPongBody(std::uint32_t sid, std::uint64_t generation, const void* body, std::size_t size)
    {
        ServerProbeWire::Pong pong;
        if (m_mode == LagCompMode::Off) return PongResult::NoPending;
        if (!ServerProbeWire::DecodePong(body, size, pong)) {  // decode cleared output: discard
            m_counters.pongsMismatched++;
            return PongResult::NonceMismatch;
        }
        auto it = m_sessions.find(sid);
        if (it == m_sessions.end()) { m_counters.pongsMismatched++; return PongResult::NoPending; }
        Entry& e = it->second;
        if (e.generation != generation) {  // stale pong of an older generation: never sampled
            m_counters.pongsMismatched++;
            return PongResult::WrongGeneration;
        }
        const PongResult r = e.state.OnPong(sid, static_cast<std::uint32_t>(generation), pong);
        if (r == PongResult::Accepted) m_counters.pongsMatched++;
        else if (r == PongResult::Expired) m_counters.pongsExpired++;
        else m_counters.pongsMismatched++;
        return r;
    }

    // On mode only; 0 for monster->player, pickup, unknown session, other generation or no sample.
    double Compensation(std::uint32_t sid, std::uint64_t generation, AttackKind kind, double vTarget,
                        std::uint32_t snapshotIntervalN, double interpMs)
    {
        if (m_mode != LagCompMode::On) return 0.0;
        double extra = 0.0;
        auto it = m_sessions.find(sid);
        if (it != m_sessions.end() && it->second.generation == generation)
            extra = it->second.state.CompensationTiles(kind, vTarget, snapshotIntervalN, interpMs);
        m_counters.NoteComp(extra);
        return extra;
    }

    void Forget(std::uint32_t sid) { m_sessions.erase(sid); }
    const RttProbeState* Find(std::uint32_t sid) const
    {
        auto it = m_sessions.find(sid);
        return it == m_sessions.end() ? nullptr : &it->second.state;
    }

private:
    struct Entry {
        std::uint64_t generation;
        RttProbeState state;
    };
    Entry& Get(std::uint32_t sid, std::uint64_t generation)
    {
        auto it = m_sessions.find(sid);
        if (it == m_sessions.end())
            it = m_sessions.emplace(sid, Entry{ generation,
                RttProbeState(sid, static_cast<std::uint32_t>(generation), m_clock, m_rng, m_cfg) }).first;
        else if (it->second.generation != generation) {
            it->second.generation = generation;
            it->second.state.ResetGeneration(static_cast<std::uint32_t>(generation));
        }
        return it->second;
    }

    LagCompMode m_mode;
    Clock m_clock;
    Rng m_rng;
    Config m_cfg;
    LagCompCounters m_counters;
    std::unordered_map<std::uint32_t, Entry> m_sessions;
};

} // namespace RttProbe
