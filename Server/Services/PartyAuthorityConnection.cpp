#include "PartyAuthorityConnection.h"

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
ReplyKind ValidateReply(const Frame& reply,const Frame& request,const PartyAuthoritySessionConfig& config)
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
    uint16_t expected = 0;
    if (request.type == uint16_t(PartyRpcType::Mutation)) expected = uint16_t(PartyRpcType::MutationResult);
    else if (request.type == uint16_t(PartyRpcType::CurrentGrant)) expected = uint16_t(PartyRpcType::CurrentGrantResult);
    else if (request.type == uint16_t(PartyRpcType::AuthorizeDelivery)) expected = uint16_t(PartyRpcType::AuthorizeDeliveryResult);
    PartyRpcMessage decoded;
    return expected && reply.type == expected && DecodePartyRpc(reply.type,reply.payload,decoded)
        ? ReplyKind::Rpc : ReplyKind::Invalid;
}
}

PartyAuthorityConnectionResult RunPartyAuthorityConnection(NodeChannel& channel,
    const PartyAuthorityConnectionConfig& config,IPartyAuthorityBackend* backend,
    std::optional<Frame> prefetchedHello,const std::atomic<bool>* stopping)
{
    struct CloseChannel { NodeChannel& channel; ~CloseChannel() { channel.Close(); } } close{channel};
    PartyAuthorityConnectionResult result;
    for (auto* active = activeConnections; active; active = active->previous) {
        if (active->channel == &channel) {
            active->reentered = true;
            result.finish = PartyAuthorityConnectionFinish::SessionClosed;
            return result;
        }
    }
    ActiveConnection state{&channel,activeConnections,false};
    struct OwnerGuard {
        explicit OwnerGuard(ActiveConnection& value) { activeConnections = &value; }
        ~OwnerGuard() { activeConnections = activeConnections->previous; }
    } owner(state);
    if (!config.maxRequests || config.maxRequests > 4096) return result;
    std::optional<PartyAuthoritySession> session;
    try { session.emplace(config.session,backend); } catch (...) { return result; }
    const auto usable = [&] {
        if (stopping && stopping->load()) { result.finish = PartyAuthorityConnectionFinish::Stopped; return false; }
        try {
            if (config.authorityUsable && !config.authorityUsable()) {
                result.finish = PartyAuthorityConnectionFinish::AuthorityLost; return false;
            }
        } catch (...) { result.finish = PartyAuthorityConnectionFinish::AuthorityLost; return false; }
        return true;
    };
    const auto peerMatches = [&] {
        return channel.PeerNode() == config.session.peer.node && channel.PeerBoot() == config.session.peer.boot;
    };
    if (channel.PeerNode() != config.session.peer.node) {
        result.finish = PartyAuthorityConnectionFinish::PeerIdentity; return result;
    }
    while (result.received < config.maxRequests) {
        if (!usable()) return result;
        Frame request;
        if (prefetchedHello) { request = std::move(*prefetchedHello); prefetchedHello.reset(); }
        else if (!channel.ReceiveFrame(request)) {
            result.channelError = channel.Error();
            result.finish = result.channelError == ChannelError::PeerIdentity ? PartyAuthorityConnectionFinish::PeerIdentity :
                result.channelError == ChannelError::InvalidFrame ? PartyAuthorityConnectionFinish::ProtocolError :
                PartyAuthorityConnectionFinish::ReceiveFailed;
            return result;
        }
        ++result.received;
        if (!usable()) return result;
        if (!peerMatches() || request.sourceNode != config.session.peer.node || request.sourceBoot != config.session.peer.boot) {
            result.finish = PartyAuthorityConnectionFinish::PeerIdentity; return result;
        }
        ++result.dispatched;
        std::optional<Frame> reply;
        try { reply = session->Dispatch(request); }
        catch (...) { result.finish = PartyAuthorityConnectionFinish::ProtocolError; return result; }
        if (state.reentered || !reply) {
            result.finish = state.reentered || session->IsClosed() ? PartyAuthorityConnectionFinish::SessionClosed :
                PartyAuthorityConnectionFinish::ProtocolError;
            return result;
        }
        const auto kind = ValidateReply(*reply,request,config.session);
        if (kind == ReplyKind::Invalid) { result.finish = PartyAuthorityConnectionFinish::ProtocolError; return result; }
        if (!usable()) return result;
        if (!peerMatches()) { result.finish = PartyAuthorityConnectionFinish::PeerIdentity; return result; }
        if (!channel.SendFrame(*reply)) {
            result.finish = PartyAuthorityConnectionFinish::SendFailed; result.channelError = channel.Error(); return result;
        }
        ++result.replies;
        if (kind == ReplyKind::ProtocolError) { result.finish = PartyAuthorityConnectionFinish::ProtocolError; return result; }
        if (session->IsClosed()) { result.finish = PartyAuthorityConnectionFinish::SessionClosed; return result; }
    }
    result.finish = PartyAuthorityConnectionFinish::RequestLimit;
    return result;
}

} // namespace mmo::services
