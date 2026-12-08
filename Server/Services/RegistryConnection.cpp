#include "RegistryConnection.h"

namespace mmo::services {
namespace {

std::optional<WireStatus> ReplyStatus(const Frame& reply)
{
    ControlMessage message;
    if (!DecodeControl(reply.type, reply.payload, message)) return std::nullopt;
    if (const auto* value = std::get_if<NodeHelloResult>(&message)) return value->status;
    if (const auto* value = std::get_if<RegisterNodeResult>(&message)) return value->status;
    if (const auto* value = std::get_if<HeartbeatResult>(&message)) return value->status;
    if (const auto* value = std::get_if<ResolveRegionResult>(&message)) return value->status;
    if (const auto* value = std::get_if<ControlError>(&message)) return value->status;
    return std::nullopt;
}

} // namespace

RegistryConnectionResult RunRegistryConnection(NodeChannel& channel,
    const RegistryConnectionConfig& config, IRegistryBackend* backend,
    std::optional<Frame> initialFrame, const std::atomic<bool>* stopRequested)
{
    struct CloseChannel {
        NodeChannel& channel;
        ~CloseChannel() { channel.Close(); }
    } close{channel};
    RegistryConnectionResult result;
    if (!config.maxRequests || config.maxRequests > 4096) return result;
    if (!channel.IsOpen()) {
        result.finish = RegistryConnectionFinish::ReceiveFailed;
        result.channelError = ChannelError::Closed;
        return result;
    }
    if (initialFrame && (!channel.PeerNode() || !channel.PeerBoot() ||
        initialFrame->sourceNode != channel.PeerNode() || initialFrame->sourceBoot != channel.PeerBoot())) {
        result.finish = RegistryConnectionFinish::PeerIdentity;
        return result;
    }
    std::optional<RegistrySession> session;
    try { session.emplace(config.session, backend); }
    catch (const std::invalid_argument&) { return result; }

    while (result.received < config.maxRequests)
    {
        if (stopRequested && stopRequested->load()) {
            result.finish = RegistryConnectionFinish::StopRequested;
            return result;
        }
        Frame request;
        const bool supplied = initialFrame.has_value();
        if (supplied) { request = std::move(*initialFrame); initialFrame.reset(); }
        if (!supplied && !channel.ReceiveFrame(request))
        {
            result.channelError = channel.Error();
            result.finish = result.channelError == ChannelError::PeerIdentity
                ? RegistryConnectionFinish::PeerIdentity
                : result.channelError == ChannelError::InvalidFrame
                    ? RegistryConnectionFinish::ProtocolError : RegistryConnectionFinish::ReceiveFailed;
            return result;
        }
        ++result.received;
        // NodeChannel verified SAN/sourceNode and pins the first boot. The
        // adapter additionally binds them to the trusted deployment/session
        // config before invoking any provider or accepting a claimed role.
        if (channel.PeerNode() != config.session.peer.node ||
            request.sourceNode != config.session.peer.node ||
            request.sourceBoot != config.session.peer.boot ||
            channel.PeerBoot() != config.session.peer.boot)
        {
            result.finish = RegistryConnectionFinish::PeerIdentity;
            return result;
        }
        if (stopRequested && stopRequested->load()) {
            result.finish = RegistryConnectionFinish::StopRequested;
            return result;
        }
        ++result.dispatched;
        const auto reply = session->Dispatch(request);
        if (!reply)
        {
            result.finish = session->IsClosed() ? RegistryConnectionFinish::SessionClosed
                                                : RegistryConnectionFinish::ProtocolError;
            return result;
        }
        const auto status = ReplyStatus(*reply);
        if (!status)
        {
            result.finish = RegistryConnectionFinish::ProtocolError;
            return result;
        }
        if (!channel.SendFrame(*reply))
        {
            result.finish = RegistryConnectionFinish::SendFailed;
            result.channelError = channel.Error();
            return result;
        }
        ++result.replies;
        if (*status == WireStatus::Unauthorized || *status == WireStatus::StaleEpoch)
        {
            result.finish = RegistryConnectionFinish::AuthorizationDenied;
            return result;
        }
        if (*status == WireStatus::InvalidInput)
        {
            result.finish = RegistryConnectionFinish::ProtocolError;
            return result;
        }
        if (session->IsClosed())
        {
            result.finish = RegistryConnectionFinish::SessionClosed;
            return result;
        }
    }
    result.finish = RegistryConnectionFinish::RequestLimit;
    return result;
}

} // namespace mmo::services
