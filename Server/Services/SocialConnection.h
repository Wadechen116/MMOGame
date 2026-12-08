#pragma once

#include "NodeChannel.h"
#include "SocialSession.h"
#include <atomic>
#include <functional>

namespace mmo::services {

struct SocialConnectionConfig {
    // Trusted deployment identity/role/ACL, never derived from Hello/payload.
    SocialSessionConfig session;
    uint32_t maxRequests = 64; // 1..4096; includes Hello and operation refusals
    // Optional for direct fixtures; the daemon requires a live registration
    // health check and invokes it before each receive/dispatch/send.
    std::function<bool()> authorityUsable = {};
};
enum class SocialConnectionFinish {
    InvalidConfig, RequestLimit, ProtocolError, PeerIdentity,
    SessionClosed, ReceiveFailed, SendFailed, Stopped, AuthorityLost
};
struct SocialConnectionResult {
    SocialConnectionFinish finish = SocialConnectionFinish::InvalidConfig;
    uint32_t received = 0, dispatched = 0, replies = 0;
    ChannelError channelError = ChannelError::None;
};

// Synchronous dedicated-worker adapter. Caller exclusively owns channel and
// backend throughout; backend outlives this call and enforces its own bounded DB
// timeout. No listener, queue, thread or authorization/dedup cache is created.
// NodeChannel supplies bounded I/O deadlines. All exits close the channel.
// Character-level SocialReceipt/AckResult refusals NEVER close the Map channel;
// session/protocol failure, malformed input, quota and transport failure do.
// A final session/protocol reply is sent before closing when one is available.
SocialConnectionResult RunSocialConnection(NodeChannel& channel,
    const SocialConnectionConfig& config, ISocialBackend* backend,
    std::optional<Frame> prefetchedHello = std::nullopt, const std::atomic<bool>* stopping = nullptr);

} // namespace mmo::services
