#include "PartyAuthorityBoundConnection.h"

namespace mmo::services {
namespace {

// Stack-only same-worker reentrancy bookkeeping, not an authority cache. It
// prevents a provider recursively starting another connection loop on the same
// channel, including A -> B -> A nesting. Cross-thread ownership remains the
// caller's NodeChannel contract and is not made safe by this guard.
struct ActiveConnection {
    NodeChannel* channel;
    ActiveConnection* previous;
    bool reentered = false;
};
thread_local ActiveConnection* activeConnections = nullptr;

enum class ReplyKind { Invalid,Hello,Rpc,ProtocolError };
ReplyKind ValidateReply(const Frame& reply,const Frame& request,const PartyAuthorityBoundSessionConfig& config)
{
    if (reply.requestHi != request.requestHi || reply.requestLo != request.requestLo ||
        reply.sourceNode != config.localNode || reply.sourceBoot != config.localBoot) return ReplyKind::Invalid;
    if (reply.type == uint16_t(ControlType::Error)) {
        ControlMessage decoded;
        if (!DecodeControl(reply.type,reply.payload,decoded) || !std::holds_alternative<ControlError>(decoded) ||
            std::get<ControlError>(decoded).status != WireStatus::InvalidInput) return ReplyKind::Invalid;
        return ReplyKind::ProtocolError;
    }
    if (request.type == uint16_t(ControlType::NodeHello)) {
        ControlMessage decoded;
        return reply.type == uint16_t(ControlType::NodeHelloResult) && DecodeControl(reply.type,reply.payload,decoded) &&
            std::holds_alternative<NodeHelloResult>(decoded) ? ReplyKind::Hello : ReplyKind::Invalid;
    }
    if (request.type == uint16_t(PartyCapabilityType::Request)) {
        PartyCapabilityMessage query,result;
        if (reply.type != uint16_t(PartyCapabilityType::Result) ||
            !DecodePartyCapability(request.type,request.payload,query) ||
            !DecodePartyCapability(reply.type,reply.payload,result)) return ReplyKind::Invalid;
        return SamePartyCapabilityRequest(std::get<PartyCapabilityRequest>(query),
            std::get<PartyCapabilityResult>(result).request) ? ReplyKind::Rpc : ReplyKind::Invalid;
    }
    if (request.type >= 208 && request.type <= 214 && request.type % 2 == 0) {
        namespace pb = partybound;
        pb::Message query,result;
        if (reply.type != request.type + 1 || !pb::Decode(request.type,request.payload,query) ||
            !pb::Decode(reply.type,reply.payload,result)) return ReplyKind::Invalid;
        bool same = false;
        switch (static_cast<pb::Type>(request.type)) {
        case pb::Type::Mutation: same = pb::SameMutation(std::get<pb::Mutation>(query),std::get<pb::MutationResult>(result).mutation); break;
        case pb::Type::AuthorizeGrant: same = pb::SameGrantRequest(std::get<pb::GrantRequest>(query),std::get<pb::GrantResult>(result).query); break;
        case pb::Type::AuthorizeDelivery: same = pb::SameAuthorizeRequest(std::get<pb::AuthorizeRequest>(query),std::get<pb::AuthorizeResult>(result).authorization); break;
        case pb::Type::FinalizePresence: same = pb::SamePresenceClaim(std::get<pb::PresenceClaim>(query),std::get<pb::PresenceResult>(result).claim); break;
        default: break;
        }
        return same ? ReplyKind::Rpc : ReplyKind::Invalid;
    }
    // A legacy request is parsed only to return its typed refusal, never to
    // select a format or authorize a provider call.
    if (request.type == 200 || request.type == 202 || request.type == 204) {
        PartyRpcMessage query,result;
        if (reply.type != request.type + 1 || !DecodePartyRpc(request.type,request.payload,query) ||
            !DecodePartyRpc(reply.type,reply.payload,result)) return ReplyKind::Invalid;
        bool same = false;
        if (request.type == 200) {
            const auto& value = std::get<PartyMutationResult>(result);
            same = value.status == PartyRpcStatus::Unauthorized && SamePartyMutation(std::get<PartyMutation>(query),value.mutation);
        } else if (request.type == 202) {
            const auto& value = std::get<PartyGrantResult>(result);
            same = value.status == PartyRpcStatus::Unauthorized && SamePartyGrantRequest(std::get<PartyGrantRequest>(query),value.query);
        } else {
            const auto& value = std::get<PartyAuthorizeResult>(result);
            same = value.status == PartyRpcStatus::Unauthorized && SamePartyAuthorizeRequest(std::get<PartyAuthorizeRequest>(query),value.authorization);
        }
        return same ? ReplyKind::Rpc : ReplyKind::Invalid;
    }
    return ReplyKind::Invalid;
}
}

PartyAuthorityBoundConnectionResult RunPartyAuthorityBoundConnection(NodeChannel& channel,
    const PartyAuthorityBoundConnectionConfig& config,IPartyAuthorityBoundBackend* backend,
    std::optional<Frame> prefetchedHello,const std::atomic<bool>* stopping)
{
    struct CloseChannel { NodeChannel& channel; ~CloseChannel() { channel.Close(); } } close{channel};
    PartyAuthorityBoundConnectionResult result;
    for (auto* active = activeConnections; active; active = active->previous) {
        if (active->channel == &channel) {
            active->reentered = true;
            result.finish = PartyAuthorityBoundConnectionFinish::SessionClosed;
            return result;
        }
    }
    ActiveConnection state{&channel,activeConnections,false};
    struct OwnerGuard {
        explicit OwnerGuard(ActiveConnection& value) { activeConnections = &value; }
        ~OwnerGuard() { activeConnections = activeConnections->previous; }
    } owner(state);
    if (!config.maxRequests || config.maxRequests > 4096) return result;
    std::optional<PartyAuthorityBoundSession> session;
    try { session.emplace(config.session,backend); } catch (...) { return result; }
    const auto usable = [&] {
        if (stopping && stopping->load()) { result.finish = PartyAuthorityBoundConnectionFinish::Stopped; return false; }
        try {
            const bool healthy = !config.authorityUsable || config.authorityUsable();
            if (state.reentered) { result.finish = PartyAuthorityBoundConnectionFinish::SessionClosed; return false; }
            if (!healthy) {
                result.finish = PartyAuthorityBoundConnectionFinish::AuthorityLost; return false;
            }
        } catch (...) { result.finish = PartyAuthorityBoundConnectionFinish::AuthorityLost; return false; }
        return true;
    };
    const auto peerMatches = [&] {
        return channel.PeerNode() == config.session.peer.node && channel.PeerBoot() == config.session.peer.boot;
    };
    if (channel.PeerNode() != config.session.peer.node) {
        result.finish = PartyAuthorityBoundConnectionFinish::PeerIdentity; return result;
    }
    while (result.received < config.maxRequests) {
        if (!usable()) return result;
        Frame request;
        if (prefetchedHello && prefetchedHello->type != uint16_t(ControlType::NodeHello)) {
            result.finish = PartyAuthorityBoundConnectionFinish::ProtocolError; return result;
        }
        if (prefetchedHello) { request = std::move(*prefetchedHello); prefetchedHello.reset(); }
        else if (!channel.ReceiveFrame(request)) {
            result.channelError = channel.Error();
            result.finish = result.channelError == ChannelError::PeerIdentity ? PartyAuthorityBoundConnectionFinish::PeerIdentity :
                result.channelError == ChannelError::InvalidFrame ? PartyAuthorityBoundConnectionFinish::ProtocolError :
                PartyAuthorityBoundConnectionFinish::ReceiveFailed;
            return result;
        }
        ++result.received;
        if (!usable()) return result;
        if (!peerMatches() || request.sourceNode != config.session.peer.node || request.sourceBoot != config.session.peer.boot) {
            result.finish = PartyAuthorityBoundConnectionFinish::PeerIdentity; return result;
        }
        ++result.dispatched;
        std::optional<Frame> reply;
        try { reply = session->Dispatch(request); }
        catch (...) { result.finish = PartyAuthorityBoundConnectionFinish::ProtocolError; return result; }
        if (state.reentered || !reply) {
            result.finish = state.reentered || session->IsClosed() ? PartyAuthorityBoundConnectionFinish::SessionClosed :
                PartyAuthorityBoundConnectionFinish::ProtocolError;
            return result;
        }
        const auto kind = ValidateReply(*reply,request,config.session);
        if (kind == ReplyKind::Invalid) { result.finish = PartyAuthorityBoundConnectionFinish::ProtocolError; return result; }
        if (!usable()) return result;
        if (!peerMatches()) { result.finish = PartyAuthorityBoundConnectionFinish::PeerIdentity; return result; }
        if (!channel.SendFrame(*reply)) {
            result.finish = PartyAuthorityBoundConnectionFinish::SendFailed; result.channelError = channel.Error(); return result;
        }
        ++result.replies;
        if (kind == ReplyKind::ProtocolError) { result.finish = PartyAuthorityBoundConnectionFinish::ProtocolError; return result; }
        if (session->IsClosed()) { result.finish = PartyAuthorityBoundConnectionFinish::SessionClosed; return result; }
    }
    result.finish = PartyAuthorityBoundConnectionFinish::RequestLimit;
    return result;
}

} // namespace mmo::services
