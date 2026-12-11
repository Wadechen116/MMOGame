#pragma once

#include "NodeChannel.h"
#include "PartyAuthorityBoundSession.h"
#include <atomic>
#include <functional>

namespace mmo::services {

struct PartyAuthorityBoundConnectionConfig {
    PartyAuthorityBoundSessionConfig session;
    uint32_t maxRequests = 64; // 1..4096, including Hello, capabilities and all operation refusals
    // Optional in direct fixtures. This foundation has no production listener;
    // a future listener must require current local registration health. Remote
    // peer/character authority still belongs to the backend's same transaction.
    std::function<bool()> authorityUsable = {};
};
enum class PartyAuthorityBoundConnectionFinish {
    InvalidConfig,RequestLimit,ProtocolError,PeerIdentity,SessionClosed,
    ReceiveFailed,SendFailed,Stopped,AuthorityLost
};
struct PartyAuthorityBoundConnectionResult {
    PartyAuthorityBoundConnectionFinish finish = PartyAuthorityBoundConnectionFinish::InvalidConfig;
    uint32_t received = 0,dispatched = 0,replies = 0;
    ChannelError channelError = ChannelError::None;
};

// Dedicated single-owner worker; no listener, queue, background thread or
// authority/dedupe cache. Mixing legacy and bound protocol runners on one
// channel is unsupported; the caller must assign exactly one protocol owner.
// The same-thread reentrancy guard covers bound runners only. Each successful frame acquisition counts as received;
// dispatch and successful sends have separate counters. NodeChannel supplies
// bounded I/O deadlines; stop/health are checked between operations, so a stop
// cannot preempt a pending receive before that deadline. All exits close.
PartyAuthorityBoundConnectionResult RunPartyAuthorityBoundConnection(NodeChannel& channel,
    const PartyAuthorityBoundConnectionConfig& config,IPartyAuthorityBoundBackend* backend,
    std::optional<Frame> prefetchedHello = std::nullopt,const std::atomic<bool>* stopping = nullptr);

} // namespace mmo::services
