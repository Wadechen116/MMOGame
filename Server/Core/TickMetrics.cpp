#include "TickMetrics.h"

#include <algorithm>
#include <cstdio>

namespace mmo::core {

void TickMetrics::Reset(uint64_t nowMs)
{
    windowStartMs_ = nowMs;
    tickUs_.clear();
    ingressUs_.clear();
    lateMs_.clear();
    overruns_ = droppedMs_ = 0;
    movesReceived_ = movesApplied_ = movesCoalesced_ = 0;
    packetsOut_ = bytesOut_ = batchedSends_ = 0;
    dirtyEntities_ = 0;  // visiblePairs_ is a gauge (last tick), kept
}

void TickMetrics::Tick(uint64_t tickUs, bool overrun)
{
    tickUs_.push_back(tickUs);
    if (overrun) overruns_++;
}

static std::string Dist(std::vector<uint64_t> v)
{
    if (v.empty()) return "{\"n\":0,\"p50\":null,\"p95\":null,\"p99\":null,\"max\":null}";
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return std::to_string(v[std::min(v.size() - 1, size_t(q * double(v.size() - 1) + 0.5))]); };
    return "{\"n\":" + std::to_string(v.size()) + ",\"p50\":" + at(0.50) + ",\"p95\":" + at(0.95) + ",\"p99\":" + at(0.99) +
           ",\"max\":" + std::to_string(v.back()) + "}";
}

std::string TickMetrics::Json(uint64_t nowMs, uint64_t tickIndex, int tickHz) const
{
    char buf[768];
    std::snprintf(buf, sizeof(buf),
        "{\"schema_version\":%d,\"monotonic_now_ms\":%llu,\"window_ms\":%llu,\"tick_index\":%llu,\"tick_hz\":%d,"
        "\"simulated_ticks\":%zu,\"overruns\":%llu,\"dropped_time_ms\":%llu,"
        "\"input_move_received\":%llu,\"input_move_applied\":%llu,\"input_move_coalesced\":%llu,"
        "\"packets_out_queued\":%llu,\"bytes_out_queued\":%llu,\"visible_pairs\":%llu,\"dirty_entities\":%llu,\"batched_sends\":%llu,",
        kSchemaVersion, (unsigned long long)nowMs, (unsigned long long)(nowMs - windowStartMs_),
        (unsigned long long)tickIndex, tickHz, tickUs_.size(), (unsigned long long)overruns_, (unsigned long long)droppedMs_,
        (unsigned long long)movesReceived_, (unsigned long long)movesApplied_, (unsigned long long)movesCoalesced_,
        (unsigned long long)packetsOut_, (unsigned long long)bytesOut_, (unsigned long long)visiblePairs_,
        (unsigned long long)dirtyEntities_, (unsigned long long)batchedSends_);
    // tick_us = simulation only; ingress_us = network/persistence work per loop iteration (outside the tick);
    // tick_late_ms = start delay of each tick vs its schedule. End-to-end latency is measured by the harness.
    return std::string(buf) + "\"tick_us\":" + Dist(tickUs_) + ",\"ingress_us\":" + Dist(ingressUs_) +
           ",\"tick_late_ms\":" + Dist(lateMs_) + "}";
}

} // namespace mmo::core
