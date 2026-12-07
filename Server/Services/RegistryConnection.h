#pragma once

#include "NodeChannel.h"
#include "RegistrySession.h"

namespace mmo::services {

struct RegistryConnectionConfig {
    // Trusted deployment configuration. Role/ACL must never come from Hello.
    // The first authenticated frame must match this node AND boot identity.
    RegistrySessionConfig session;
    uint32_t maxRequests = 64; // 1..4096; includes Hello and rejected requests
};

enum class RegistryConnectionFinish {
    InvalidConfig, RequestLimit, AuthorizationDenied, ProtocolError,
    PeerIdentity, SessionClosed, ReceiveFailed, SendFailed
};

struct RegistryConnectionResult {
    RegistryConnectionFinish finish = RegistryConnectionFinish::InvalidConfig;
    uint32_t received = 0, dispatched = 0, replies = 0;
    ChannelError channelError = ChannelError::None;
};

// Run ONLY on a dedicated worker owning the channel and backend for this call.
// This synchronous adapter creates no threads/queue/listener. Channel I/O uses
// NodeChannel's deadlines; backend work must provide its own bounded DB timeout.
// All exits close the channel. Auth denial/revocation and malformed requests send
// their final session reply before closing when a valid reply is available.
// RetryLater and ordinary business refusals may be retried within maxRequests.
// Backend lifetime must cover the call. This is not a durable Registry provider.
RegistryConnectionResult RunRegistryConnection(NodeChannel& channel,
    const RegistryConnectionConfig& config, IRegistryBackend* backend);

} // namespace mmo::services
