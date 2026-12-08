#pragma once
#include "GatewayRoutes.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace mmo::services {
// All calls and destruction on the transport's single IO owner. Must not block
// on control RPC/DB; source may internally own a separately bounded worker.
// Destructor may bounded-join that worker only after data IO handlers drain.
// Time is steady_clock::time_since_epoch(), milliseconds (same process origin).
class IGatewayRouteSource {
public:
    virtual ~IGatewayRouteSource() = default;
    virtual bool IsRefused() const { return false; }
    // Global registered control-plane freshness, independent of any default
    // region's route. Used only for selector-mode startup. Fixed-route sources
    // and existing mocks need not implement it.
    virtual bool IsControlReady(uint64_t) { return false; }
    virtual void RequestStop() {} // nonblocking; destructor joins after IO drain
    virtual void Poll(uint64_t nowMs) = 0;
    virtual std::optional<GatewayRoute> Lookup(uint64_t nowMs) = 0;
    virtual std::optional<GatewayRoute> Lookup(const ControlRegion& region, uint64_t nowMs) {
        auto route = Lookup(nowMs);
        if (!route || route->region.world != region.world || route->region.map != region.map ||
            route->region.region != region.region) return {};
        return route;
    }
    virtual void TransportFailed(const GatewayRoute& attempted, uint64_t nowMs) = 0;
};
struct GatewayUpstreamTlsConfig {
    uint64_t localNode = 0, localBoot = 0;
    std::string caFile, certificateFile, privateKeyFile;
};
struct GatewayFrontendTlsConfig {
    std::string certificateFile, privateKeyFile;
};
struct GatewayTransportConfig {
    std::string listenAddress = "127.0.0.1";
    uint16_t listenPort = 0;
    size_t maxClients = 256, maxConnecting = 32;
    uint32_t connectTimeoutMs = 1000, writeTimeoutMs = 5000;
    uint32_t idleTimeoutMs = 30000, drainTimeoutMs = 5000, pollIntervalMs = 20;
    // Present means mTLS + exact RouteOpen approval; failures never fall back to raw.
    // connectTimeoutMs bounds the combined TCP/TLS/RouteOpen setup.
    std::optional<GatewayUpstreamTlsConfig> upstreamTls;
    // Server-authenticated player TLS; never requests a player certificate.
    // Requires upstreamTls so exact-connection assurance reaches the Map.
    std::optional<GatewayFrontendTlsConfig> frontendTls;
    // Exactly one credential-free MMRG selection after frontend encryption.
    bool routePreface = false;
    std::function<bool(const ControlRegion&)> regionAllowed;
    // Called on IO owner after bind, exactly once. First slice has no client wait queue.
    std::function<std::unique_ptr<IGatewayRouteSource>(uint16_t boundPort)> routeSourceFactory;
    // Mandatory trusted deployment policy; numeric endpoint syntax alone grants no permission.
    std::function<bool(const GatewayRoute&)> upstreamAllowed;
};
struct GatewayTransportStats {
    uint64_t accepted = 0, rejected = 0, connectFailures = 0, writeTimeouts = 0;
    uint64_t routeClosures = 0, clientToUpstreamBytes = 0, upstreamToClientBytes = 0;
    size_t active = 0, connecting = 0, peakActive = 0, peakConnecting = 0;
    bool ready = false, authorityRefused = false, stopped = false;
    bool controlReady = false;
    uint64_t routeOwnerNode = 0, routeOwnerBoot = 0, routeOwnerEpoch = 0, routeRevision = 0;
};
class GatewayTransport {
public:
    static std::unique_ptr<GatewayTransport> Start(GatewayTransportConfig config, std::string& error);
    ~GatewayTransport();
    GatewayTransport(const GatewayTransport&) = delete;
    GatewayTransport& operator=(const GatewayTransport&) = delete;
    uint16_t BoundPort() const;
    GatewayTransportStats Stats() const;
    void RequestStop();
    void Stop(); // join, drain cancelled handlers; do not call on IO owner
private:
    struct Impl;
    explicit GatewayTransport(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> impl_;
};
} // namespace mmo::services
