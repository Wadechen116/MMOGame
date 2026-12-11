#pragma once

#include "RegistrySession.h"
#include "PartyAuthorityBoundCodec.h"
#include "PartyAuthorityCapabilities.h"
#include <functional>

namespace mmo::services {
struct PartyBoundRequestId { uint64_t hi = 0, lo = 0; };
struct PartyAuthorityBoundAcl {
    bool allowMutation = false, allowGrant = false, allowAuthorize = false, allowLifecycle = false;
};
struct PartyAuthorityBoundSessionConfig {
    uint64_t localNode = 0, localBoot = 0, world = 0;
    AuthenticatedPeer peer;
    PartyAuthorityBoundAcl acl;
    std::function<bool()> authorityUsable = {};
};

// Injected boundary only, not a production DAL adapter. Every call, including
// replay, MUST check peer registration/policy and the current character lease,
// presence and sequence BEFORE durable dedupe, in the SAME transaction. Local
// session generation, lease epoch and presence sequence are distinct fences.
// Social principal identity is not the sender's Map owner: grant/delivery must
// authenticate Social and separately check each current Map-owned binding.
// FinalizePresence must use the approved login composite: lease party marker,
// presence, membership and election commit atomically on one owner connection.
// The backend outlives this session, bounds its own synchronous I/O, and runs on
// this dedicated owner worker, never the game tick or a shared I/O thread.
class IPartyAuthorityBoundBackend {
public:
    virtual ~IPartyAuthorityBoundBackend() = default;
    virtual partybound::MutationResult Mutate(const AuthenticatedPeer&, const PartyBoundRequestId&, const partybound::Mutation&) = 0;
    virtual partybound::GrantResult AuthorizeGrant(const AuthenticatedPeer&, const PartyBoundRequestId&, const partybound::GrantRequest&) = 0;
    virtual partybound::AuthorizeResult AuthorizeDelivery(const AuthenticatedPeer&, const PartyBoundRequestId&, const partybound::AuthorizeRequest&) = 0;
    virtual partybound::PresenceResult FinalizePresence(const AuthenticatedPeer&, const PartyBoundRequestId&, const partybound::PresenceClaim&) = 0;
};

// Single serialized owner. Selected schema is format negotiation, not an
// authority/dedupe cache. Each permitted request invokes the backend anew.
// A returned ControlError is sent once before the adapter closes; identity,
// direction, unknown-type and reentry violations close without a reply.
class PartyAuthorityBoundSession {
public:
    PartyAuthorityBoundSession(PartyAuthorityBoundSessionConfig config, IPartyAuthorityBoundBackend* backend)
        : config_(std::move(config)), backend_(backend)
    {
        if (!config_.localNode || !config_.localBoot || !config_.peer.node || !config_.peer.boot ||
            !partybound::ValidWorld(config_.world) ||
            (config_.peer.role != ControlRole::Map && config_.peer.role != ControlRole::Social))
            throw std::invalid_argument("bound session requires valid world and trusted Map/Social identities");
    }
    bool IsClosed() const { return closed_; }
    bool HelloAccepted() const { return !closed_ && hello_; }
    uint16_t SelectedSchema() const { return closed_ ? 0 : selected_; }
    void Close() { closed_ = true; hello_ = false; selected_ = 0; }

    std::optional<Frame> Dispatch(const Frame& frame)
    {
        if (closed_) return std::nullopt;
        if (dispatching_) { Close(); return std::nullopt; }
        if (!(frame.requestHi | frame.requestLo) || frame.sourceNode != config_.peer.node || frame.sourceBoot != config_.peer.boot) {
            Close(); return std::nullopt;
        }
        struct Guard {
            bool& active;
            explicit Guard(bool& value) : active(value) { active = true; }
            ~Guard() { active = false; }
        } guard(dispatching_);
        if (frame.type == static_cast<uint16_t>(ControlType::NodeHello)) {
            if (hello_) { Close(); return std::nullopt; }
            ControlMessage decoded;
            if (!DecodeControl(frame.type,frame.payload,decoded)) return Malformed(frame);
            if (std::get<NodeHello>(decoded).role != config_.peer.role) {
                Close(); return ControlReply(frame,NodeHelloResult{WireStatus::Unauthorized});
            }
            hello_ = true;
            return ControlReply(frame,NodeHelloResult{WireStatus::Ok});
        }
        if (frame.type == static_cast<uint16_t>(PartyCapabilityType::Request)) {
            PartyCapabilityMessage decoded;
            if (!DecodePartyCapability(frame.type,frame.payload,decoded)) return Malformed(frame);
            const auto& request=std::get<PartyCapabilityRequest>(decoded);
            PartyCapabilityResult result{request,PartyRpcStatus::Unauthorized,0};
            if (hello_) {
                // Avoid health callbacks until the world/range admission gate.
                const bool candidate=request.world == config_.world && request.minSchema <= 2 && request.maxSchema >= 2;
                const bool usable=candidate && Usable();
                if (closed_) return std::nullopt;
                result=ChoosePartyCapability(request,config_.world,usable);
            }
            selected_=result.status == PartyRpcStatus::Ok ? result.selectedSchema : 0;
            auto reply=Envelope(frame); reply.type=static_cast<uint16_t>(PartyCapabilityType::Result);
            reply.payload=EncodePartyCapability(result); return reply;
        }
        if (frame.type == 200 || frame.type == 202 || frame.type == 204) {
            PartyRpcMessage old;
            if (!DecodePartyRpc(frame.type,frame.payload,old)) return Malformed(frame);
            PartyRpcMessage refusal;
            if (const auto* mutation=std::get_if<PartyMutation>(&old)) refusal=PartyMutationResult{PartyRpcStatus::Unauthorized,*mutation,{}};
            else if (const auto* query=std::get_if<PartyGrantRequest>(&old)) refusal=PartyGrantResult{PartyRpcStatus::Unauthorized,*query,{}};
            else refusal=PartyAuthorizeResult{PartyRpcStatus::Unauthorized,std::get<PartyAuthorizeRequest>(old),{}};
            auto reply=Envelope(frame); reply.type=PartyRpcTypeOf(refusal); reply.payload=EncodePartyRpc(refusal); return reply;
        }
        if (frame.type != 208 && frame.type != 210 && frame.type != 212 && frame.type != 214) {
            Close(); return std::nullopt;
        }
        partybound::Message decoded;
        if (!partybound::Decode(frame.type,frame.payload,decoded)) return Malformed(frame);
        if (const auto* v=std::get_if<partybound::Mutation>(&decoded)) {
            return Call<partybound::MutationResult>(frame,*v,config_.peer.role == ControlRole::Map && config_.acl.allowMutation,
                [](auto& backend,const auto& peer,const auto& id,const auto& request) { return backend.Mutate(peer,id,request); },
                [](const auto& result,const auto& request) { return partybound::SameMutation(result.mutation,request); });
        }
        if (const auto* v=std::get_if<partybound::GrantRequest>(&decoded)) {
            return Call<partybound::GrantResult>(frame,*v,config_.peer.role == ControlRole::Social && config_.acl.allowGrant,
                [](auto& backend,const auto& peer,const auto& id,const auto& request) { return backend.AuthorizeGrant(peer,id,request); },
                [](const auto& result,const auto& request) { return partybound::SameGrantRequest(result.query,request); });
        }
        if (const auto* v=std::get_if<partybound::AuthorizeRequest>(&decoded)) {
            return Call<partybound::AuthorizeResult>(frame,*v,config_.peer.role == ControlRole::Social && config_.acl.allowAuthorize,
                [](auto& backend,const auto& peer,const auto& id,const auto& request) { return backend.AuthorizeDelivery(peer,id,request); },
                [](const auto& result,const auto& request) { return partybound::SameAuthorizeRequest(result.authorization,request); });
        }
        const auto& v=std::get<partybound::PresenceClaim>(decoded);
        return Call<partybound::PresenceResult>(frame,v,config_.peer.role == ControlRole::Map && config_.acl.allowLifecycle,
            [](auto& backend,const auto& peer,const auto& id,const auto& request) { return backend.FinalizePresence(peer,id,request); },
            [](const auto& result,const auto& request) { return partybound::SamePresenceClaim(result.claim,request); });
    }

private:
    Frame Envelope(const Frame& request) const
    {
        Frame frame; frame.requestHi=request.requestHi; frame.requestLo=request.requestLo;
        frame.sourceNode=config_.localNode; frame.sourceBoot=config_.localBoot; return frame;
    }
    template<class T> Frame ControlReply(const Frame& frame,const T& value) const
    {
        const ControlMessage message(value); auto reply=Envelope(frame);
        reply.type=MessageTypeOf(message); reply.payload=EncodeControl(message); return reply;
    }
    Frame Malformed(const Frame& frame)
    { Close(); return ControlReply(frame,ControlError{WireStatus::InvalidInput}); }
    template<class T> Frame BoundReply(const Frame& frame,const T& result) const
    {
        const partybound::Message message(result); auto reply=Envelope(frame);
        reply.type=partybound::TypeOf(message); reply.payload=partybound::Encode(message); return reply;
    }
    bool Usable() const
    {
        try { return !config_.authorityUsable || config_.authorityUsable(); }
        catch (...) { return false; }
    }
    template<class Result,class Request,class Invoke,class Same>
    std::optional<Frame> Call(const Frame& frame,const Request& request,bool allowed,Invoke invoke,Same same)
    {
        Result refusal; refusal.status=PartyRpcStatus::Unauthorized;
        if constexpr (std::is_same_v<Result,partybound::MutationResult>) refusal.mutation=request;
        else if constexpr (std::is_same_v<Result,partybound::GrantResult>) refusal.query=request;
        else if constexpr (std::is_same_v<Result,partybound::AuthorizeResult>) refusal.authorization=request;
        else refusal.claim=request;
        if (!hello_ || selected_ != 2 || !allowed || request.world != config_.world) return BoundReply(frame,refusal);
        refusal.status=PartyRpcStatus::Unavailable;
        if (!backend_) return BoundReply(frame,refusal);
        const bool before=Usable();
        if (closed_) return std::nullopt;
        if (!before) return BoundReply(frame,refusal);
        try {
            const auto result=invoke(*backend_,config_.peer,PartyBoundRequestId{frame.requestHi,frame.requestLo},request);
            if (closed_) return std::nullopt;
            const bool after=Usable();
            if (closed_) return std::nullopt;
            if (!after || !same(result,request) || !partybound::Valid(result)) return BoundReply(frame,refusal);
            return BoundReply(frame,result);
        } catch (...) {
            if (closed_) return std::nullopt;
            return BoundReply(frame,refusal);
        }
    }
    PartyAuthorityBoundSessionConfig config_;
    IPartyAuthorityBoundBackend* backend_ = nullptr;
    bool closed_ = false, hello_ = false, dispatching_ = false;
    uint16_t selected_ = 0;
};
} // namespace mmo::services
