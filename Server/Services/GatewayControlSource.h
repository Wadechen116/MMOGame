#pragma once

#include "GatewayTransport.h"
#include "RegistryControlClient.h"

namespace mmo::services {

struct GatewayControlSourceConfig {
    // Raw role=Gateway client. Caller fills the advertised endpoint's actual
    // bound player port before construction; operator owns policy/admission.
    RegistryControlClientConfig registry;
    ControlRegion region;
    uint64_t routeRequestNamespaceHi = 0; // nonzero, distinct from registry.requestNamespaceHi
    uint32_t startupWaitMs = 30000;
    uint32_t heartbeatIntervalMs = 3000;
    uint32_t heartbeatRetryMs = 500;
    uint32_t heartbeatFailAfterMs = 9000;
    uint32_t resolveTimeoutMs = 1500;
    uint32_t refreshLeadMs = 1000;
    uint32_t routeSafetyMarginMs = 50;
    std::size_t maxQueued = 32, maxResults = 32; // 1..32; shared by all regions
    // Includes inactive rollback fences; entries are never evicted. region is
    // the legacy default/prewarm, while bounded demand may track other regions.
    std::size_t maxRegions = 64; // 1..1024
};

struct GatewayControlSourceStats {
    bool registered = false, heartbeatConfirmed = false, revoked = false, stopped = false;
    uint64_t registrationEpoch = 0, heartbeatCounter = 0;
    std::optional<uint64_t> freshnessReferenceMs;
    uint64_t registerAttempts = 0, heartbeatAttempts = 0, resolveAttempts = 0;
    uint64_t droppedResults = 0, lookupOverloads = 0;
    std::size_t queued = 0, results = 0, peakQueued = 0, peakResults = 0;
    std::size_t trackedRegions = 0, pendingResolves = 0;
};

// Construct on the data IO owner after the listener binds. Construction starts
// one control worker and performs NO synchronous registry/network operation.
// The worker exclusively owns the raw Gateway-role client; IO methods own the
// cache and never perform an RPC. All timestamps are local steady milliseconds.
// A local unknown Resolve outcome preserves only an existing route's original
// deadline; verified Registry refusals invalidate it. Neither outcome extends
// the route proof or this Gateway's heartbeat freshness budget.
class GatewayControlSource final : public IGatewayRouteSource {
public:
    using Config = GatewayControlSourceConfig;
    explicit GatewayControlSource(Config config);
    ~GatewayControlSource() override;
    GatewayControlSource(const GatewayControlSource&) = delete;
    GatewayControlSource& operator=(const GatewayControlSource&) = delete;

    void Poll(uint64_t nowMs) override;
    std::optional<GatewayRoute> Lookup(uint64_t nowMs) override;
    std::optional<GatewayRoute> Lookup(const ControlRegion& region, uint64_t nowMs) override;
    void TransportFailed(const GatewayRoute& attempted, uint64_t nowMs) override;
    bool IsRefused() const override; // sticky own-node authority/config refusal, never a target-map route miss
    bool IsControlReady(uint64_t nowMs) override;
    void RequestStop() override; // nonblocking; worker closes its own TLS channel
    GatewayControlSourceStats GetStats() const; // IO owner; snapshots bounded worker state
    void Stop(); // IO owner after data-IO drain; joins a worker with bounded RPC

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mmo::services
