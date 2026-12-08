#pragma once

#include "NodeChannel.h"
#include "RegistrySession.h"
#include "../Core/RegistrationGate.h"

#include <chrono>
#include <memory>

namespace mmo::services {

struct RegistryControlClientConfig {
    NodeTlsConfig tls; // one nonzero expected Registry node; local node/boot are immutable
    std::string numericAddress = "127.0.0.1";
    uint16_t port = 0;
    RegisterNode registration;
    uint64_t requestNamespaceHi = 0; // trusted unique namespace for this client's lifetime/boot
    uint32_t rpcTimeoutMs = 3000; // 1..60000, whole RPC including reconnect/Hello/Register
};

// Persistent synchronous worker-only client: no thread, queue or automatic
// retry loop. Startup owner may transfer it to the heartbeat worker between
// calls; never use it concurrently. TLS/DB registration is repeated on each new
// connection with the SAME registration RequestId and immutable payload.
//
// Correlated authenticated Unauthorized/StaleEpoch is sticky for this instance.
// Unknown heartbeat outcomes retain exactly one payload/counter/RequestId across
// reconnect; changing that pending payload returns Conflict without sending it.
// No ReadyProof wire operation exists; readiness is published separately by DAL.
class RegistryControlClient final : public mmo::core::IMapRegistrar {
public:
    using Config = RegistryControlClientConfig;
    using Clock = std::chrono::steady_clock;
    using Deadline = Clock::time_point;

    explicit RegistryControlClient(Config config);
    ~RegistryControlClient() override;
    RegistryControlClient(const RegistryControlClient&) = delete;
    RegistryControlClient& operator=(const RegistryControlClient&) = delete;

    // An explicit deadline can shorten, never extend, the configured RPC budget.
    RegisterNodeResult Register(Deadline deadline = Deadline::max());
    HeartbeatResult Heartbeat(const mmo::services::Heartbeat&, Deadline deadline = Deadline::max());
    ResolveRegionResult Resolve(const ResolveRegion&, Deadline deadline = Deadline::max());
    // Worker-only provenance for the most recent Resolve call. False for local
    // unknown outcomes and synthesized registration/IO/deadline failures; true
    // only for an exactly correlated authenticated ResolveRegionResult.
    bool LastResolveAuthenticated() const;

    // Core adapter checks node/boot/advertisement/capacity equal immutable config.
    mmo::core::RegResult Register(uint64_t node, uint64_t boot,
        const mmo::core::RegistrarEndpoint& advertised, uint32_t capacity) override;
    // A startup gate's remaining budget can shorten, never extend, the RPC cap.
    mmo::core::RegResult RegisterWithBudget(uint64_t node, uint64_t boot,
        const mmo::core::RegistrarEndpoint& advertised, uint32_t capacity, uint32_t remainingMs) override;
    // Generates increasing counters; an unknown outcome retries its exact body.
    // ready=true is only a node telemetry hint: DAL region proof is still required.
    mmo::core::RegResult Heartbeat() override;

    uint64_t RegistrationEpoch() const; // last observed epoch, not a grant of current authority
    // Local steady-clock references of the latest CONFIRMED successful logical
    // operations. Unknown/failed attempts do not mint a new freshness origin;
    // same-counter replays retain the first origin even after a known success.
    // These getters do not themselves prove current authority or freshness.
    std::optional<uint64_t> LastHeartbeatFreshnessReferenceMs() const;
    std::optional<uint64_t> LastRegistrationFreshnessReferenceMs() const;
    bool IsRefused() const;
    bool IsConnected() const;
    void Close(); // transport only; preserves pinned epoch, sticky refusal and pending heartbeat

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mmo::services
