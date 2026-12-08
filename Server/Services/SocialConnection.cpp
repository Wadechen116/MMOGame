#include "SocialConnection.h"

namespace mmo::services {
namespace {

enum class ReplyKind { Invalid, Hello, Social, ProtocolError };

ReplyKind ValidateReply(const Frame& reply)
{
    if (reply.type == static_cast<uint16_t>(ControlType::NodeHelloResult) ||
        reply.type == static_cast<uint16_t>(ControlType::Error))
    {
        ControlMessage message;
        if (!DecodeControl(reply.type, reply.payload, message)) return ReplyKind::Invalid;
        if (std::holds_alternative<NodeHelloResult>(message)) return ReplyKind::Hello;
        if (std::holds_alternative<ControlError>(message)) return ReplyKind::ProtocolError;
        return ReplyKind::Invalid;
    }
    if (reply.type == static_cast<uint16_t>(SocialType::Receipt) ||
        reply.type == static_cast<uint16_t>(SocialType::AckResult) ||
        reply.type == static_cast<uint16_t>(SocialType::PollResult) ||
        reply.type == static_cast<uint16_t>(SocialType::AcceptResult))
    {
        SocialMessage message;
        if (!DecodeSocial(reply.type, reply.payload, message)) return ReplyKind::Invalid;
        if (std::holds_alternative<SocialReceipt>(message) || std::holds_alternative<SocialAckResult>(message) ||
            std::holds_alternative<SocialPollResult>(message) || std::holds_alternative<SocialAcceptResult>(message))
            return ReplyKind::Social;
    }
    return ReplyKind::Invalid;
}

} // namespace

SocialConnectionResult RunSocialConnection(NodeChannel& channel,
    const SocialConnectionConfig& config, ISocialBackend* backend,
    std::optional<Frame> prefetchedHello, const std::atomic<bool>* stopping)
{
    struct CloseChannel {
        NodeChannel& channel;
        ~CloseChannel() { channel.Close(); }
    } close{channel};
    SocialConnectionResult result;
    if (!config.maxRequests || config.maxRequests > 4096) return result;
    std::optional<SocialSession> session;
    try { session.emplace(config.session, backend); }
    catch (const std::invalid_argument&) { return result; }
    const auto usable = [&] {
        if (stopping && stopping->load()) { result.finish = SocialConnectionFinish::Stopped; return false; }
        try {
            if (config.authorityUsable && !config.authorityUsable()) {
                result.finish = SocialConnectionFinish::AuthorityLost; return false;
            }
        } catch (...) { result.finish = SocialConnectionFinish::AuthorityLost; return false; }
        return true;
    };

    while (result.received < config.maxRequests)
    {
        if (!usable()) return result;
        Frame request;
        if (prefetchedHello) { request = std::move(*prefetchedHello); prefetchedHello.reset(); }
        else if (!channel.ReceiveFrame(request))
        {
            result.channelError = channel.Error();
            result.finish = result.channelError == ChannelError::PeerIdentity
                ? SocialConnectionFinish::PeerIdentity
                : result.channelError == ChannelError::InvalidFrame
                    ? SocialConnectionFinish::ProtocolError : SocialConnectionFinish::ReceiveFailed;
            return result;
        }
        if (!usable()) return result;
        ++result.received;
        // TLS already verifies SAN/sourceNode and pins the first boot. Bind
        // those verified fields to the deployment's session before any backend
        // call; neither Hello role nor a claimed sender grants authority.
        if (request.sourceNode != config.session.peer.node || request.sourceBoot != config.session.peer.boot ||
            channel.PeerBoot() != config.session.peer.boot)
        {
            result.finish = SocialConnectionFinish::PeerIdentity;
            return result;
        }
        ++result.dispatched;
        const auto reply = session->Dispatch(request);
        if (!reply)
        {
            result.finish = session->IsClosed() ? SocialConnectionFinish::SessionClosed
                                                : SocialConnectionFinish::ProtocolError;
            return result;
        }
        const auto kind = ValidateReply(*reply);
        if (kind == ReplyKind::Invalid)
        {
            result.finish = SocialConnectionFinish::ProtocolError;
            return result;
        }
        if (!usable()) return result;
        if (!channel.SendFrame(*reply))
        {
            result.finish = SocialConnectionFinish::SendFailed;
            result.channelError = channel.Error();
            return result;
        }
        ++result.replies;
        if (kind == ReplyKind::ProtocolError)
        {
            result.finish = SocialConnectionFinish::ProtocolError;
            return result;
        }
        if (session->IsClosed())
        {
            result.finish = SocialConnectionFinish::SessionClosed;
            return result;
        }
        // Do not interpret SocialStatus Unauthorized/NotOwner/StaleEpoch/
        // ExpiredLease as a transport-wide revocation: they name one operation.
    }
    result.finish = SocialConnectionFinish::RequestLimit;
    return result;
}

} // namespace mmo::services
