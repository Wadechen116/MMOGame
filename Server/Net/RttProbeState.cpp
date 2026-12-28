#include "RttProbeState.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace RttProbe {

RttProbeState::RttProbeState(std::uint64_t sessionId, std::uint32_t generation, Clock clock,
                             Rng rng, Config cfg)
    : m_session(sessionId), m_generation(generation), m_clock(std::move(clock)),
      m_rng(std::move(rng)), m_cfg(cfg), m_nextSeq(cfg.firstSeq)
{
}

bool RttProbeState::TryIssuePing(ServerProbeWire::Ping& out)
{
    out = {};
    const std::uint64_t now = m_clock();
    if (m_pending) {
        if (now - m_pendingSentMs < m_cfg.timeoutMs) return false;
        m_pending = false; // expired: drop, never sampled
        ++m_expired;
    }
    if (m_everIssued && now - m_lastIssueMs < m_cfg.intervalMs) return false;
    std::uint64_t nonce = 0;
    for (int i = 0; i < kMaxNonceDraws && nonce == 0; ++i) nonce = m_rng();
    if (nonce == 0) return false; // broken RNG: issue nothing
    m_pending = true;
    m_pendingNonce = nonce;
    m_pendingSeq = m_nextSeq++; // u32 wraps over the full range
    m_pendingSentMs = now;
    m_everIssued = true;
    m_lastIssueMs = now;
    out.nonce = nonce;
    out.seq = m_pendingSeq;
    return true;
}

PongResult RttProbeState::OnPong(std::uint64_t sessionId, std::uint32_t generation,
                                 const ServerProbeWire::Pong& pong)
{
    if (sessionId != m_session) return PongResult::WrongSession;
#ifndef RTT_PROBE_MUTANT_ACCEPT_STALE_GENERATION
    if (generation != m_generation) return PongResult::WrongGeneration;
#else
    (void)generation;
#endif
    if (!m_pending) return PongResult::NoPending;
    if (pong.nonce == 0 || pong.nonce != m_pendingNonce) return PongResult::NonceMismatch;
    if (pong.seq != m_pendingSeq) return PongResult::SeqMismatch;
    m_pending = false; // consumed exactly once
    const std::uint64_t elapsed = m_clock() - m_pendingSentMs;
    if (elapsed >= m_cfg.timeoutMs) {
        ++m_expired;
        return PongResult::Expired;
    }
    AddSample(static_cast<double>(elapsed));
    return PongResult::Accepted;
}

void RttProbeState::ResetGeneration(std::uint32_t generation)
{
#ifndef RTT_PROBE_MUTANT_ACCEPT_STALE_GENERATION
    m_generation = generation;
    m_pending = false;
    m_count = 0;
    m_head = 0;
    m_ewma = 0.0;
#else
    m_generation = generation;
#endif
}

void RttProbeState::AddSample(double rttMs)
{
    if (m_count == 0) m_ewma = rttMs;
    else m_ewma += m_cfg.ewmaAlpha * (rttMs - m_ewma);
    m_window[m_head] = rttMs;
    m_head = (m_head + 1) % kWindow;
    if (m_count < kWindow) ++m_count;
}

double RttProbeState::WindowMinMs() const
{
    if (m_count == 0) return 0.0;
    return *std::min_element(m_window.begin(), m_window.begin() + static_cast<std::ptrdiff_t>(m_count));
}

double RttProbeState::RttCompMs() const
{
    if (m_count == 0) return 0.0;
    return std::min(m_ewma, WindowMinMs());
}

double RttProbeState::CompensationTiles(AttackKind kind, double vTargetTilesPerSec,
                                        std::uint32_t snapshotIntervalN, double interpMs) const
{
    double cap = 0.0;
    switch (kind) {
    case AttackKind::BasicAttack: cap = m_cfg.basicCapTiles; break;
    case AttackKind::Skill: cap = m_cfg.skillCapTiles; break;
    case AttackKind::MonsterToPlayer:
    case AttackKind::Pickup:
    default: return 0.0;
    }
    if (m_count == 0) return 0.0;
    if (!std::isfinite(vTargetTilesPerSec) || vTargetTilesPerSec <= 0.0) return 0.0;
    if (!std::isfinite(interpMs) || interpMs < 0.0) interpMs = 0.0;
#ifndef RTT_PROBE_MUTANT_NO_CAP
    const double rtt = std::min(RttCompMs(), m_cfg.rttCapMs);
#else
    const double rtt = RttCompMs();
#endif
    const double phases = snapshotIntervalN > 0 ? static_cast<double>(snapshotIntervalN - 1) : 0.0;
    const double lagMs = rtt + phases * m_cfg.snapshotPhaseMs + interpMs;
    const double extra = vTargetTilesPerSec * lagMs / 1000.0;
#ifndef RTT_PROBE_MUTANT_NO_CAP
    return std::min(extra, cap);
#else
    return extra;
#endif
}

} // namespace RttProbe
