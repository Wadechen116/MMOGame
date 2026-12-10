#pragma once

#include "RegistrySession.h" // transport/deployment-derived AuthenticatedPeer
#include "PartyAuthorityCodec.h"
#include <functional>

namespace mmo::services {

struct PartyAuthorityRequestId { uint64_t hi = 0,lo = 0; };
struct PartyAuthorityAcl {
    bool allowMutation = false,allowCurrentGrant = false,allowAuthorizeDelivery = false;
};
struct PartyAuthoritySessionConfig {
    uint64_t localNode = 0,localBoot = 0,world = 0;
    AuthenticatedPeer peer;
    PartyAuthorityAcl acl;
    // Local conservative health only; this cannot authorize a remote principal
    // or replace the provider's per-call transaction/lease checks below.
    std::function<bool()> authorityUsable = {};
};

// Injected authority boundary, not a production Store wrapper. A provider must
// outlive the session and bound its own I/O on this dedicated owner worker.
// Every Map mutation, including a replay, MUST atomically check current node
// registration, character lease/presence, actorLeaseEpoch and sessionGeneration
// against peer.node/boot BEFORE durable dedupe or mutation in that transaction.
// A separate PresenceOf followed by Mutate is NOT an implementation of this
// contract. Social calls instead authorize the trusted Social service principal
// and read/recheck the current Map-owned membership/presence/lease state; the
// Social peer's node MUST NOT be equated with the sender's Map owner.
// CurrentGrant returns a candidate snapshot, never an authorization capability.
// Only AuthorizeDelivery's domain Result::Ok means the check passed at that
// query instant; delivery/retries require another current check.
class IPartyAuthorityBackend {
public:
    virtual ~IPartyAuthorityBackend() = default;
    virtual PartyMutationResult Mutate(const AuthenticatedPeer&,const PartyAuthorityRequestId&,const PartyMutation&) = 0;
    virtual PartyGrantResult CurrentGrant(const AuthenticatedPeer&,const PartyAuthorityRequestId&,const PartyGrantRequest&) = 0;
    virtual PartyAuthorizeResult AuthorizeDelivery(const AuthenticatedPeer&,const PartyAuthorityRequestId&,const PartyAuthorizeRequest&) = 0;
};

// One owner, synchronous and stateless with respect to authority/dedupe. The
// only retained state is protocol ordering and the fail-closed dispatch guard.
// Character-level Unauthorized/Unavailable replies do not revoke the channel.
// A ControlError is a protocol failure: the connection adapter sends it once
// and closes. Identity violations, unexpected opcodes and reentrancy close here.
class PartyAuthoritySession {
public:
    PartyAuthoritySession(PartyAuthoritySessionConfig config,IPartyAuthorityBackend* backend)
        : config_(std::move(config)),backend_(backend)
    {
        if (!config_.localNode || !config_.localBoot || !config_.peer.node || !config_.peer.boot ||
            (config_.peer.role != ControlRole::Map && config_.peer.role != ControlRole::Social) ||
            !ValidPartyRpc(PartyRpcMessage(PartyGrantRequest{config_.world,1,1})))
            throw std::invalid_argument("party authority session: valid world and trusted Map/Social identity required");
    }
    bool IsClosed() const { return closed_; }
    bool HelloAccepted() const { return !closed_ && hello_; }
    void Close() { closed_ = true; hello_ = false; }

    std::optional<Frame> Dispatch(const Frame& request)
    {
        if (closed_) return std::nullopt;
        if (dispatching_) { Close(); return std::nullopt; }
        if (!(request.requestHi | request.requestLo) || request.sourceNode != config_.peer.node ||
            request.sourceBoot != config_.peer.boot) { Close(); return std::nullopt; }
        if (request.type != uint16_t(ControlType::NodeHello) && request.type != uint16_t(PartyRpcType::Mutation) &&
            request.type != uint16_t(PartyRpcType::CurrentGrant) && request.type != uint16_t(PartyRpcType::AuthorizeDelivery)) {
            Close(); return std::nullopt;
        }
        struct Guard {
            bool& active;
            explicit Guard(bool& value) : active(value) { active = true; }
            ~Guard() { active = false; }
        } guard(dispatching_);
        if (request.type == uint16_t(ControlType::NodeHello)) {
            ControlMessage decoded;
            if (!DecodeControl(request.type,request.payload,decoded))
                return ReplyControl(request,ControlError{WireStatus::InvalidInput});
            if (std::get<NodeHello>(decoded).role != config_.peer.role) {
                Close(); return ReplyControl(request,NodeHelloResult{WireStatus::Unauthorized});
            }
            hello_ = true;
            return ReplyControl(request,NodeHelloResult{WireStatus::Ok});
        }
        PartyRpcMessage decoded;
        if (!DecodePartyRpc(request.type,request.payload,decoded))
            return ReplyControl(request,ControlError{WireStatus::InvalidInput});
        if (const auto* mutation = std::get_if<PartyMutation>(&decoded)) {
            return Call<PartyMutationResult>(request,*mutation,
                config_.peer.role == ControlRole::Map && config_.acl.allowMutation,
                [](IPartyAuthorityBackend& backend,const AuthenticatedPeer& peer,const PartyAuthorityRequestId& id,const PartyMutation& value) {
                    return backend.Mutate(peer,id,value);
                },[](const PartyMutationResult& result,const PartyMutation& value) { return SamePartyMutation(result.mutation,value); });
        }
        if (const auto* query = std::get_if<PartyGrantRequest>(&decoded)) {
            return Call<PartyGrantResult>(request,*query,
                config_.peer.role == ControlRole::Social && config_.acl.allowCurrentGrant,
                [](IPartyAuthorityBackend& backend,const AuthenticatedPeer& peer,const PartyAuthorityRequestId& id,const PartyGrantRequest& value) {
                    return backend.CurrentGrant(peer,id,value);
                },[](const PartyGrantResult& result,const PartyGrantRequest& value) { return SamePartyGrantRequest(result.query,value); });
        }
        const auto& authorization = std::get<PartyAuthorizeRequest>(decoded);
        return Call<PartyAuthorizeResult>(request,authorization,
            config_.peer.role == ControlRole::Social && config_.acl.allowAuthorizeDelivery,
            [](IPartyAuthorityBackend& backend,const AuthenticatedPeer& peer,const PartyAuthorityRequestId& id,const PartyAuthorizeRequest& value) {
                return backend.AuthorizeDelivery(peer,id,value);
            },[](const PartyAuthorizeResult& result,const PartyAuthorizeRequest& value) {
                return SamePartyAuthorizeRequest(result.authorization,value);
            });
    }

private:
    Frame Envelope(const Frame& request) const
    {
        Frame reply; reply.requestHi = request.requestHi; reply.requestLo = request.requestLo;
        reply.sourceNode = config_.localNode; reply.sourceBoot = config_.localBoot;
        return reply;
    }
    template<class T> Frame ReplyControl(const Frame& request,const T& value) const
    {
        const ControlMessage message(value); auto reply = Envelope(request);
        reply.type = MessageTypeOf(message); reply.payload = EncodeControl(message); return reply;
    }
    template<class T> Frame ReplyRpc(const Frame& request,const T& value) const
    {
        const PartyRpcMessage message(value); auto reply = Envelope(request);
        reply.type = PartyRpcTypeOf(message); reply.payload = EncodePartyRpc(message); return reply;
    }
    bool Usable() const
    {
        try { return !config_.authorityUsable || config_.authorityUsable(); }
        catch (...) { return false; }
    }
    template<class Result,class Request,class Invoke,class Same>
    std::optional<Frame> Call(const Frame& frame,const Request& request,bool allowed,Invoke invoke,Same same)
    {
        const auto refuse = [&](PartyRpcStatus status) { return ReplyRpc(frame,Result{status,request,std::nullopt}); };
        if (!hello_ || !allowed || request.world != config_.world) return refuse(PartyRpcStatus::Unauthorized);
        if (!backend_ || !Usable()) {
            if (closed_) return std::nullopt;
            return refuse(PartyRpcStatus::Unavailable);
        }
        if (closed_) return std::nullopt; // A health callback may have reentered.
        try {
            const auto result = invoke(*backend_,config_.peer,PartyAuthorityRequestId{frame.requestHi,frame.requestLo},request);
            if (closed_) return std::nullopt;
            const bool usable = Usable();
            if (closed_) return std::nullopt;
            if (!usable || !same(result,request) || !ValidPartyRpc(PartyRpcMessage(result)))
                return refuse(PartyRpcStatus::Unavailable);
            return ReplyRpc(frame,result);
        } catch (...) {
            if (closed_) return std::nullopt;
            return refuse(PartyRpcStatus::Unavailable);
        }
    }
    PartyAuthoritySessionConfig config_;
    IPartyAuthorityBackend* backend_ = nullptr;
    bool closed_ = false,hello_ = false,dispatching_ = false;
};

} // namespace mmo::services
