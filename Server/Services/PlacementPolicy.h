#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace mmo::services {

struct NodeLoad
{
    uint64_t nodeId = 0;
    uint64_t bootId = 0;
    bool ready = false;
    bool draining = false;
    uint32_t players = 0;
    uint32_t capacity = 0;
    double tickP99Ms = 0;
    double ingressUtilization = 0;
    // Registry-local receipt time, using the SAME monotonic clock as nowMs.
    // Never populate this from a remote node's monotonic/wall-clock timestamp.
    uint64_t lastHeartbeatMs = 0;
};

struct PlacementConfig
{
    uint64_t heartbeatTimeoutMs = 3000;
    double maxTickP99Ms = 33.0;
};

// Pure placement policy over the registry's load snapshot. The returned node is
// a candidate for placement only: health observations grant no ownership and do
// not acquire/renew leases, promote nodes, or decide failover. A caller must use
// its authoritative ownership protocol before starting any world simulation.
//
// Duplicate node IDs are ambiguous even if both records have the same boot ID,
// or one record is unhealthy/otherwise invalid. Exclude EVERY entry for that ID.
inline std::optional<NodeLoad> ChooseNode(const std::vector<NodeLoad>& nodes, uint64_t nowMs,
    const PlacementConfig& config = PlacementConfig{})
{
    if (config.heartbeatTimeoutMs == 0 || !std::isfinite(config.maxTickP99Ms) || config.maxTickP99Ms <= 0)
        return std::nullopt;

    // Store only uniqueness, so counts cannot wrap for duplicate-heavy input.
    std::unordered_map<uint64_t, bool> unique;
    for (const auto& node : nodes)
    {
        if (node.nodeId == 0) continue;
        const auto inserted = unique.emplace(node.nodeId, true);
        if (!inserted.second) inserted.first->second = false;
    }

    std::optional<NodeLoad> best;
    double bestScore = 0;
    for (const auto& node : nodes)
    {
        if (node.nodeId == 0 || node.bootId == 0 || !unique.at(node.nodeId) ||
            !node.ready || node.draining || node.capacity == 0 || node.players >= node.capacity)
            continue;
        // Check future timestamps before subtraction; zero is a valid receipt
        // time when both timestamps belong to a just-started monotonic clock.
        if (node.lastHeartbeatMs > nowMs || nowMs - node.lastHeartbeatMs >= config.heartbeatTimeoutMs)
            continue;
        if (!std::isfinite(node.tickP99Ms) || node.tickP99Ms < 0 || node.tickP99Ms >= config.maxTickP99Ms ||
            !std::isfinite(node.ingressUtilization) || node.ingressUtilization < 0 || node.ingressUtilization >= 1)
            continue;

        const double score = (std::max)({static_cast<double>(node.players) / node.capacity,
            node.tickP99Ms / config.maxTickP99Ms, node.ingressUtilization});
        const bool winsTie = best && (node.players < best->players ||
            (node.players == best->players && (node.nodeId < best->nodeId ||
                (node.nodeId == best->nodeId && node.bootId < best->bootId))));
        if (!best || score < bestScore || (score == bestScore && winsTie))
        {
            best = node;
            bestScore = score;
        }
    }
    return best;
}

} // namespace mmo::services
