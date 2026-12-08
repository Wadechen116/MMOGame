#pragma once
#include "MapSocialBridge.h"
#include "MapSocialClient.h"
#include <functional>

namespace mmo::services {
struct MapSocialWorkerConfig {
    uint64_t world = 0;
    size_t maxRecipients = 1024,maxJobs = 256,maxCompletions = 256,maxDrain = 64;
    uint32_t pollIntervalMs = 250,retryIntervalMs = 250;
    // Nonblocking, thread-safe snapshot readers; never capture Player/Session.
    std::function<bool()> authorityUsable;
    std::function<uint64_t()> nowMs;
    // Runs on the worker; returned client is owned and called there exclusively.
    std::function<std::unique_ptr<IMapSocialClient>()> makeClient;
};
// Construction starts one bounded worker. Stop joins after the current bounded
// RPC; no game-thread I/O, no direct Core callbacks, no acknowledgement on enqueue.
std::shared_ptr<IMapSocialBridge> MakeMapSocialWorker(MapSocialWorkerConfig);
} // namespace mmo::services
