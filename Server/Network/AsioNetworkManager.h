#pragma once

#include <Constants.h>
#include <PacketValidation.h>
#include "DevFeatureIngress.h"
#include "GatewayIngress.h"
#include "IngressSecurity.h"
#include "LoginDeadline.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mmo::net::detail {
struct SessionData;
struct TransportCore;
}

class AsioNetworkSession
{
public:
    const uint32_t sessionId;
    std::atomic<bool> isConnected{true};
    std::atomic<bool> closeRequested{false};
    std::atomic<uint64_t> lastHeartbeat{0};

    ~AsioNetworkSession();
    bool IsLive() const;
    mmo::net::IngressSecurity GetIngressSecurity() const;
    void MarkAuthenticated();
    // Lane loginpool (R-66), game thread: true while a Login/Register of this session waits for the server's password
    // KDF; the login deadline is paused meanwhile (LoginDeadline.h). Idempotent per state; no-op once authenticated.
    void SetAuthWait(bool waiting);
    void QueueSend(const void* data, size_t size);
    // Accepted nonempty buffers transfer their allocation and become empty.
    // Empty, closed, over-budget and allocation-failed submissions leave the
    // caller unchanged. Capacity/allocation failures request connection close.
    void QueueSend(std::vector<char>&& data);
    // Same path, metrics, ordering and budget as QueueSend(std::vector<char>&&), plus an explicit
    // synchronous result: true iff the buffer was published to the outbox (data is then empty);
    // false = empty / closed / over budget / allocation failed (data unchanged; budget and allocation
    // failures request close exactly as QueueSend does).
    bool TryQueueSend(std::vector<char>&& data);
    // Immediately changes public state; only the IO thread touches the socket.
    void Disconnect();
    size_t QueuedSendBytes() const; // Retained vector capacity, including in-flight writes.

private:
    friend struct mmo::net::detail::TransportCore;
    friend class AsioNetworkManager;
    AsioNetworkSession(uint32_t id, std::shared_ptr<mmo::net::detail::SessionData> data);
    bool QueueSendImpl(const void* data, size_t size, std::vector<char>* owned);
    std::shared_ptr<mmo::net::detail::SessionData> data_;
};

class AsioNetworkManager
{
public:
    struct Config
    {
        size_t maxConnections = MAX_PLAYERS;
        size_t maxPendingEvents = 4096;
        size_t maxPendingEventBytes = 4 * 1024 * 1024;
        size_t maxSessionEvents = 256;
        size_t maxSessionEventBytes = 256 * 1024;
        size_t maxQueuedSendBytes = NetworkPolicy::MaxQueuedSendBytes;
        uint64_t loginTimeoutMs = NetworkPolicy::LoginTimeoutMs;
        uint64_t loginHardCapMs = LoginDeadline::DefaultHardCapMs;  // >= loginTimeoutMs; waits included
        uint64_t idleTimeoutMs = NetworkPolicy::IdleTimeoutMs;
        uint64_t partialFrameTimeoutMs = NetworkPolicy::PartialFrameTimeoutMs;
        uint32_t timerIntervalMs = 10;
    };

    struct Metrics
    {
        size_t sessions = 0;
        size_t pendingEvents = 0;
        size_t pendingEventBytes = 0;
        size_t pendingGatewayHandshakes = 0;
    };

    static AsioNetworkManager& GetInstance();
    AsioNetworkManager();
    explicit AsioNetworkManager(Config config);
    ~AsioNetworkManager();
    AsioNetworkManager(const AsioNetworkManager&) = delete;
    AsioNetworkManager& operator=(const AsioNetworkManager&) = delete;

    // Owner/game-thread API. Callbacks run only inside Update, never on the IO
    // thread. Shutdown is idempotent and callback-free, including destruction.
    // bindAddress: empty = all IPv4 interfaces (unchanged default); otherwise a numeric IPv4 address (e.g.
    // 127.0.0.1). A non-numeric or invalid address fails before any socket is opened.
    bool Initialize(uint16_t port, const std::string& bindAddress = std::string());
    // Owner/game thread. Configure before Initialize; unavailable TLS builds
    // reject explicitly. Only admitted streams become visible to callbacks.
    bool ConfigureGatewayIngress(const mmo::net::GatewayIngressConfig& config);
    // Owner/game thread, before Initialize (refused afterwards). Disabled (default) = legacy framing unchanged;
    // DevelopmentFeaturesV1 adds only C2S 55/5 B and 59/12 B receive syntax (net.dev_features_v1.enabled).
    bool ConfigureDevelopmentFeatureProfile(DevelopmentFeatureProfile::Profile profile);
    // DevelopmentDungeonV1 receive syntax (Server/Net/DungeonDevProfile.h), same rule. Default Disabled.
    bool ConfigureDungeonProfile(DungeonDevProfile::Profile profile);
    // DevelopmentTownV1 receive syntax (Server/Net/TownDevProfile.h), same rule. Default Disabled.
    bool ConfigureTownProfile(TownDevProfile::Profile profile);
    // DevelopmentTownV2 receive syntax (Server/Net/TownAdvDevProfile.h, lane server6), same rule. Default Disabled.
    bool ConfigureTownAdvProfile(TownAdvDevProfile::Profile profile);
    void PublishGatewayAuthority(const mmo::net::GatewayAuthoritySnapshot& snapshot);
    void ClearGatewayAuthority();
    void Update();
    // Wait for activity since Update began, or for timeout; never dispatches callbacks.
    void WaitForEvents(uint32_t timeoutMs);
    void Shutdown();
    void Broadcast(const void* data, size_t size, uint32_t excludeId = 0);
    void SendTo(uint32_t sessionId, const void* data, size_t size);
    std::shared_ptr<AsioNetworkSession> GetSession(uint32_t sessionId);
    uint16_t BoundPort() const;
    std::string BoundAddress() const;  // acceptor.local_endpoint() address; empty before Initialize
    Metrics GetMetrics() const;

    std::function<void(std::shared_ptr<AsioNetworkSession>)> onConnect;
    std::function<void(std::shared_ptr<AsioNetworkSession>, PacketType, const char*, size_t)> onReceive;
    std::function<void(std::shared_ptr<AsioNetworkSession>)> onDisconnect;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
