#pragma once
// Per-window tick/egress/sync metrics, emitted as one '[METRICS] {json}' line (owner: Claude lane).
// Counters are "queued" (handed to the network layer), not wire completion.
#include <cstdint>
#include <string>
#include <vector>

namespace mmo::core {

class TickMetrics {
public:
    static constexpr int kSchemaVersion = 2;

    void Reset(uint64_t nowMs);
    void Tick(uint64_t tickUs, bool overrun);
    void DroppedTime(uint64_t ms) { droppedMs_ += ms; }
    // Network Update + persistence replies + save retry of one loop iteration (runs outside the sim tick).
    void Ingress(uint64_t us) { ingressUs_.push_back(us); }
    void Late(uint64_t ms) { lateMs_.push_back(ms); }
    void Sends(uint64_t n) { batchedSends_ += n; }
    void MoveReceived(bool coalesced) { movesReceived_++; if (coalesced) movesCoalesced_++; }
    void MoveApplied() { movesApplied_++; }
    void Out(uint64_t packets, uint64_t bytes) { packetsOut_ += packets; bytesOut_ += bytes; }
    void World(uint64_t visiblePairs, uint64_t dirtyEntities) { visiblePairs_ = visiblePairs; dirtyEntities_ += dirtyEntities; }

    uint64_t WindowStartMs() const { return windowStartMs_; }
    uint64_t SimulatedTicks() const { return tickUs_.size(); }
    // Zero samples: percentiles are null, counts are 0.
    std::string Json(uint64_t nowMs, uint64_t tickIndex, int tickHz) const;

private:
    uint64_t windowStartMs_ = 0;
    std::vector<uint64_t> tickUs_, ingressUs_, lateMs_;
    uint64_t overruns_ = 0, droppedMs_ = 0;
    uint64_t movesReceived_ = 0, movesApplied_ = 0, movesCoalesced_ = 0;
    uint64_t packetsOut_ = 0, bytesOut_ = 0, batchedSends_ = 0;
    uint64_t visiblePairs_ = 0, dirtyEntities_ = 0;
};

} // namespace mmo::core
