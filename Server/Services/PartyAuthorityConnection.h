#pragma once

#include "NodeChannel.h"
#include "PartyAuthoritySession.h"
#include <atomic>
#include <functional>

namespace mmo::services {

struct PartyAuthorityConnectionConfig {
    PartyAuthoritySessionConfig session;
    uint32_t maxRequests = 64; // 1..4096, including Hello and operation refusals
    // Optional in direct fixtures. This foundation has no production listener;
    // a future listener must require current local registration health. Remote
    // peer/character authority still belongs to the backend's same transaction.
    std::function<bool()> authorityUsable = {};
};
enum class PartyAuthorityConnectionFinish {
    InvalidConfig,RequestLimit,ProtocolError,PeerIdentity,SessionClosed,
    ReceiveFailed,SendFailed,Stopped,AuthorityLost
};
struct PartyAuthorityConnectionResult {
    PartyAuthorityConnectionFinish finish = PartyAuthorityConnectionFinish::InvalidConfig;
    uint32_t received = 0,dispatched = 0,replies = 0;
    ChannelError channelError = ChannelError::None;
};

// Dedicated single-owner worker; no listener, queue, background thread or
// authority/dedupe cache. Each successful frame acquisition counts as received;
// dispatch and successful sends have separate counters. NodeChannel supplies
// bounded I/O deadlines; stop/health are checked between operations, so a stop
// cannot preempt a pending receive before that deadline. All exits close.
PartyAuthorityConnectionResult RunPartyAuthorityConnection(NodeChannel& channel,
    const PartyAuthorityConnectionConfig& config,IPartyAuthorityBackend* backend,
    std::optional<Frame> prefetchedHello = std::nullopt,const std::atomic<bool>* stopping = nullptr);

} // namespace mmo::services
