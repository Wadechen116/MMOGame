#pragma once

#include "NodeChannel.h"
#include "PartyAuthorityBoundSession.h"

namespace mmo::services {
enum class PartyBoundClientError {
    None, InvalidInput, WrongWorld, WrongRole, NotNegotiated, RequestLimit,
    CorrelationExhausted, Closed, Transport, Protocol, PeerIdentity, AuthorityLost, Reentrant
};
template<class T> struct PartyBoundClientReply {
    PartyBoundClientError clientError = PartyBoundClientError::None;
    std::optional<T> response;
    bool unconfirmedWrite = false;
};
struct PartyAuthorityBoundClientConfig {
    uint64_t localNode = 0, localBoot = 0, world = 0;
    ControlRole ownRole = ControlRole::Map;
    uint64_t peerNode = 0, peerBoot = 0;
    uint32_t maxRequests = 64;
    PartyBoundRequestId firstCorrelation;
    std::function<bool()> authorityUsable = {};
};

// One caller-owned, already TLS-connected NodeChannel, exclusively owned by
// this client until Close/destruction. The channel must outlive the client.
// No connect, listener, worker, retry, durable-intent cache or DAL adapter.
// Cross-thread calls and mixing protocol runners on this channel are unsupported.
// Reentry on this client fails closed. I/O uses NodeChannel's per-operation
// deadlines, not a single overall deadline or interruptible receive guarantee.
// None means valid wire, not domain success. unconfirmedWrite concerns only this
// invocation: later success cannot erase a previous unknown durable intent.
// The last permitted frame completes normally. The next frame attempt detects
// budget/correlation exhaustion, sends nothing, and closes/reset this client.
class PartyAuthorityBoundClient {
public:
    PartyAuthorityBoundClient(PartyAuthorityBoundClientConfig config, NodeChannel& channel);
    ~PartyAuthorityBoundClient();
    PartyAuthorityBoundClient(const PartyAuthorityBoundClient&) = delete;
    PartyAuthorityBoundClient& operator=(const PartyAuthorityBoundClient&) = delete;
    PartyAuthorityBoundClient(PartyAuthorityBoundClient&&) = delete;
    PartyAuthorityBoundClient& operator=(PartyAuthorityBoundClient&&) = delete;
    bool IsClosed() const { return closed_; }
    bool HelloAccepted() const { return !closed_ && hello_; }
    uint16_t SelectedSchema() const { return closed_ ? 0 : selected_; }
    uint32_t RequestsUsed() const { return used_; }
    void Close();
    PartyBoundClientReply<PartyCapabilityResult> Negotiate();
    PartyBoundClientReply<PartyCapabilityResult> Negotiate(const PartyCapabilityRequest& request);
    PartyBoundClientReply<partybound::MutationResult> Mutate(const partybound::Mutation& request);
    PartyBoundClientReply<partybound::GrantResult> AuthorizeGrant(const partybound::GrantRequest& request);
    PartyBoundClientReply<partybound::AuthorizeResult> AuthorizeDelivery(const partybound::AuthorizeRequest& request);
    PartyBoundClientReply<partybound::PresenceResult> FinalizePresence(const partybound::PresenceClaim& request);
private:
    struct ExchangeResult {
        PartyBoundClientError error = PartyBoundClientError::None;
        std::optional<Frame> reply;
        bool attempted = false;
    };
    bool Enter();
    void Fail(PartyBoundClientError error);
    bool Healthy();
    ExchangeResult Exchange(uint16_t type, std::vector<uint8_t> payload);
    template<class Result,class Request,class Same>
    PartyBoundClientReply<Result> Call(const Request&, ControlRole role, bool write, Same same);
    PartyAuthorityBoundClientConfig config_;
    NodeChannel& channel_;
    PartyBoundRequestId next_;
    uint32_t used_ = 0;
    bool closed_ = false, hello_ = false, active_ = false, correlationExhausted_ = false;
    uint16_t selected_ = 0;
    PartyBoundClientError fatal_ = PartyBoundClientError::Closed;
};
} // namespace mmo::services
