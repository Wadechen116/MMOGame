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
    const RegistryConnectionConfig& config, IRegistryBackend* backend)
{
    struct CloseChannel {
        NodeChannel& channel;
        ~CloseChannel() { channel.Close(); }
    } close{channel};
    RegistryConnectionResult result;
    if (!config.maxRequests || config.maxRequests > 4096) return result;
    std::optional<RegistrySession> session;
    try { session.emplace(config.session, backend); }
    catch (const std::invalid_argument&) { return result; }

    while (result.received < config.maxRequests)
    {
        Frame request;
        if (!channel.ReceiveFrame(request))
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
        if (request.sourceNode != config.session.peer.node ||
            request.sourceBoot != config.session.peer.boot ||
            channel.PeerBoot() != config.session.peer.boot)
        {
            result.finish = RegistryConnectionFinish::PeerIdentity;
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
