#pragma once

#include "ControlCodec.h"
#include "ServiceFrame.h"
#include <optional>
#include <stdexcept>

namespace mmo::services {

// These values come from an authenticated transport and deployment allowlist,
// never from the peer's Hello payload. The backend must outlive the session.
struct AuthenticatedPeer {
    uint64_t node = 0, boot = 0;
    ControlRole role = ControlRole::Registry;
};
struct RegistryRequestId { uint64_t hi = 0, lo = 0; };
struct RegistryAcl {
    bool allowRegister = false, allowHeartbeat = false, allowResolve = false;
};
struct RegistrySessionConfig {
    uint64_t localNode = 0, localBoot = 0;
    AuthenticatedPeer peer;
    RegistryAcl acl;
};

// Storage/authority adapter contract, NOT an in-memory Registry implementation.
// Implementations must validate the currently active boot/registration in shared
// storage, persist request fingerprints and heartbeat counters across connections,
// and obtain region-specific trusted readiness/lease proofs for Resolve. Returning
// historical registration success alone must not reactivate a revoked boot.
// Every invocation, including an identical RequestId retry, must check the
// caller's current registration before accepting historical success. Resolve
// retains fingerprint/conflict checks but reads current owner/readiness and
// computes current remaining TTLs; stored response bytes are not a route cache.
// Unauthorized or StaleEpoch from ANY method means the caller's authorization/
// registration is revoked; the connection is closed and must authenticate again.
// Resolve NotOwner concerns the requested region, not caller registration.
class IRegistryBackend {
public:
    virtual ~IRegistryBackend() = default;
    virtual RegisterNodeResult Register(const AuthenticatedPeer&, const RegistryRequestId&, const RegisterNode&) = 0;
    virtual HeartbeatResult Heartbeat(const AuthenticatedPeer&, const RegistryRequestId&, const mmo::services::Heartbeat&) = 0;
    virtual ResolveRegionResult Resolve(const AuthenticatedPeer&, const RegistryRequestId&, uint64_t registrationEpoch,
                                        const ResolveRegion&) = 0;
};

// One authenticated connection, serialized by its owner. Dispatch neither does
// TLS nor opens sockets. A null reply with IsClosed() means close the transport.
// Backend calls are synchronous: production adapters must schedule this work off
// the game tick/IO thread when it can block. Reentrant dispatch is fail-closed.
class RegistrySession {
public:
    // Invalid local/peer IDs or deployment role throw std::invalid_argument.
    // Config records a transport/allowlist decision; it does not prove TLS.
    RegistrySession(RegistrySessionConfig config, IRegistryBackend* backend)
        : config_(config), backend_(backend)
    {
        if (!config.localNode || !config.localBoot || !config.peer.node || !config.peer.boot)
            throw std::invalid_argument("registry session: nonzero authenticated identities required");
        // Reuse the public codec's role validation without depending on internals.
        static_cast<void>(EncodeControl(NodeHello{config.peer.role}));
    }

    bool IsClosed() const { return closed_; }
    bool HelloAccepted() const { return !closed_ && hello_; }
    bool IsRegistered() const { return !closed_ && registrationEpoch_ != 0; }
    uint64_t RegistrationEpoch() const { return IsRegistered() ? registrationEpoch_ : 0; }
    void Close() { closed_ = true; hello_ = false; registrationEpoch_ = 0; }

    std::optional<Frame> Dispatch(const Frame& request)
    {
        if (closed_) return std::nullopt;
        if (dispatching_) { Close(); return std::nullopt; }
        if (!request.type || !(request.requestHi | request.requestLo) ||
            request.sourceNode != config_.peer.node || request.sourceBoot != config_.peer.boot)
        {
            Close();
            return std::nullopt;
        }
        // Do not answer Error packets, including malformed Error payloads. Server
        // result types are never valid requests on a Registry-side connection.
        switch (static_cast<ControlType>(request.type))
        {
        case ControlType::NodeHello: case ControlType::RegisterNode:
        case ControlType::Heartbeat: case ControlType::ResolveRegion: break;
        default: Close(); return std::nullopt;
        }
        struct Guard {
            bool& active;
            explicit Guard(bool& flag) : active(flag) { active = true; }
            ~Guard() { active = false; }
        } guard(dispatching_);
        ControlMessage message;
        if (!DecodeControl(request.type, request.payload, message))
            return Reply(request, ControlError{WireStatus::InvalidInput});

        const RegistryRequestId id{request.requestHi, request.requestLo};
        if (const auto* hello = std::get_if<NodeHello>(&message))
        {
            if (hello->role != config_.peer.role)
            {
                Close();
                return Reply(request, NodeHelloResult{WireStatus::Unauthorized});
            }
            auto reply = Reply(request, NodeHelloResult{WireStatus::Ok});
            hello_ = true; // A repeated valid Hello does not reset registration.
            return reply;
        }
        if (const auto* registration = std::get_if<RegisterNode>(&message))
            return Register(request, id, *registration);
        if (const auto* heartbeat = std::get_if<mmo::services::Heartbeat>(&message))
            return HeartbeatRequest(request, id, *heartbeat);
        return Resolve(request, id, std::get<ResolveRegion>(message));
    }

private:
    static bool CallerRevoked(WireStatus status)
    {
        return status == WireStatus::Unauthorized || status == WireStatus::StaleEpoch;
    }

    template <class Message>
    Frame Reply(const Frame& request, const Message& value) const
    {
        ControlMessage message(value);
        Frame reply;
        reply.type = MessageTypeOf(message);
        reply.requestHi = request.requestHi;
        reply.requestLo = request.requestLo;
        reply.sourceNode = config_.localNode;
        reply.sourceBoot = config_.localBoot;
        reply.payload = EncodeControl(message); // Validate ALL provider output.
        return reply;
    }

    Frame Register(const Frame& request, const RegistryRequestId& id, const RegisterNode& value)
    {
        if (value.role != config_.peer.role)
        {
            Close();
            return Reply(request, RegisterNodeResult{WireStatus::Unauthorized, std::nullopt});
        }
        if (!hello_ || !config_.acl.allowRegister)
            return Reply(request, RegisterNodeResult{WireStatus::Unauthorized, std::nullopt});
        RegisterNodeResult result{WireStatus::RetryLater, std::nullopt};
        try
        {
            if (backend_) result = backend_->Register(config_.peer, id, value);
            if (closed_) return Reply(request, RegisterNodeResult{WireStatus::RetryLater, std::nullopt});
            if (CallerRevoked(result.status))
            {
                Close();
                return Reply(request, result);
            }
            // Codec validation precedes privilege increases and epoch access.
            // Revocations remain fail-closed even if the provider also supplied
            // malformed fields (the catch sanitizes the reply to RetryLater).
            auto reply = Reply(request, result);
            if (result.status == WireStatus::Ok)
            {
                if (registrationEpoch_ && registrationEpoch_ != *result.registrationEpoch)
                {
                    Close();
                    return Reply(request, RegisterNodeResult{WireStatus::StaleEpoch, std::nullopt});
                }
                registrationEpoch_ = *result.registrationEpoch;
            }
            return reply;
        }
        catch (...) { return Reply(request, RegisterNodeResult{WireStatus::RetryLater, std::nullopt}); }
    }

    Frame HeartbeatRequest(const Frame& request, const RegistryRequestId& id, const mmo::services::Heartbeat& value)
    {
        if (!IsRegistered() || !config_.acl.allowHeartbeat)
            return Reply(request, HeartbeatResult{WireStatus::Unauthorized});
        if (value.registrationEpoch != registrationEpoch_)
            return Reply(request, HeartbeatResult{WireStatus::StaleEpoch});
        try
        {
            auto result = backend_ ? backend_->Heartbeat(config_.peer, id, value)
                                   : HeartbeatResult{WireStatus::RetryLater};
            if (closed_) return Reply(request, HeartbeatResult{WireStatus::RetryLater});
            if (CallerRevoked(result.status)) Close();
            return Reply(request, result);
        }
        catch (...) { return Reply(request, HeartbeatResult{WireStatus::RetryLater}); }
    }

    Frame Resolve(const Frame& request, const RegistryRequestId& id, const ResolveRegion& value)
    {
        const auto refusal = [&](WireStatus status) {
            ResolveRegionResult result;
            result.status = status;
            result.region = value.region;
            return Reply(request, result);
        };
        if (!IsRegistered() || !config_.acl.allowResolve) return refusal(WireStatus::Unauthorized);
        try
        {
            if (!backend_) return refusal(WireStatus::RetryLater);
            const auto result = backend_->Resolve(config_.peer, id, registrationEpoch_, value);
            if (closed_) return refusal(WireStatus::RetryLater);
            if (CallerRevoked(result.status)) Close();
            if (result.region.world != value.region.world || result.region.map != value.region.map ||
                result.region.region != value.region.region) return refusal(WireStatus::RetryLater);
            return Reply(request, result); // Ok requires complete, ready, nonzero-TTL proof.
        }
        catch (...) { return refusal(WireStatus::RetryLater); }
    }

    RegistrySessionConfig config_;
    IRegistryBackend* backend_;
    bool hello_ = false, closed_ = false, dispatching_ = false;
    uint64_t registrationEpoch_ = 0;
};

} // namespace mmo::services
