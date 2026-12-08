#pragma once

#include "RegistrySession.h" // AuthenticatedPeer: trusted transport/deployment identity
#include "SocialCodec.h"

namespace mmo::services {

struct SocialRequestId { uint64_t hi = 0, lo = 0; };
struct SocialAcl { bool allowPublish = false, allowAck = false, allowPoll = false, allowAccept = false; };
struct SocialSessionConfig {
    uint64_t localNode = 0, localBoot = 0;
    AuthenticatedPeer peer;
    SocialAcl acl;
};

// Persistent authority adapter, not an in-memory chat implementation. One
// instance/connection belongs to one worker and must outlive its SocialSession.
// Every call (including identical RequestId retries) MUST validate current node
// policy/registration and character lease against authenticated peer.node/boot.
// sender/recipient in payloads are untrusted claims, not proven session identity.
// Publish also validates current membership/rate/mailbox limits atomically with
// durable outbox creation. Logical dedup excludes changing lease/transport IDs,
// but authorization must precede replay. Ack verifies recipient lease + complete
// message identity/sequence and commits outbox state before answering success.
class ISocialBackend {
public:
    virtual ~ISocialBackend() = default;
    virtual SocialReceipt Publish(const AuthenticatedPeer&, const SocialRequestId&, const SocialPublish&) = 0;
    virtual SocialAckResult Ack(const AuthenticatedPeer&, const SocialRequestId&, const SocialAck&) = 0;
    // Optional mailbox operations. Old providers fail closed until explicitly wired.
    virtual SocialPollResult Poll(const AuthenticatedPeer&, const SocialRequestId&, const SocialPoll& p)
    { return {SocialStatus::Unsupported, p, std::nullopt}; }
    virtual SocialAcceptResult Accept(const AuthenticatedPeer&, const SocialRequestId&, const SocialAccept& a)
    {
        const auto& d = a.delivery;
        return {SocialStatus::Unsupported, {d.world, d.recipient, d.recipientLeaseEpoch, d.server, d.recipientSequence},
                SocialAcceptOutcome::Unknown};
    }
};

// Single owner, synchronous dispatch only. No socket, queue, background thread
// or local authorization/dedup cache. Blocking providers run on a dedicated
// worker with bounded DB timeouts, never the game tick or network IO thread.
// Social operation refusals concern one character/message and do not revoke the
// whole Map channel. Identity/protocol violations and reentrancy close it.
class SocialSession {
public:
    // Role and ACL are trusted deployment decisions, not taken from Hello.
    explicit SocialSession(SocialSessionConfig config, ISocialBackend* backend)
        : config_(config), backend_(backend)
    {
        if (!config.localNode || !config.localBoot || !config.peer.node || !config.peer.boot ||
            config.peer.role != ControlRole::Map)
            throw std::invalid_argument("social session: nonzero authenticated IDs and Map deployment role required");
    }

    bool IsClosed() const { return closed_; }
    bool HelloAccepted() const { return !closed_ && hello_; }
    void Close() { closed_ = true; hello_ = false; }

    std::optional<Frame> Dispatch(const Frame& request)
    {
        if (closed_) return std::nullopt;
        if (dispatching_) { Close(); return std::nullopt; }
        if (!(request.requestHi | request.requestLo) || request.sourceNode != config_.peer.node ||
            request.sourceBoot != config_.peer.boot)
        {
            Close();
            return std::nullopt;
        }
        if (request.type != static_cast<uint16_t>(ControlType::NodeHello) &&
            request.type != static_cast<uint16_t>(SocialType::Publish) &&
            request.type != static_cast<uint16_t>(SocialType::Ack) &&
            request.type != static_cast<uint16_t>(SocialType::Poll) &&
            request.type != static_cast<uint16_t>(SocialType::Accept))
        {
            Close();
            return std::nullopt; // Never answer a server response or Error frame.
        }
        struct Guard {
            bool& active;
            explicit Guard(bool& value) : active(value) { active = true; }
            ~Guard() { active = false; }
        } guard(dispatching_);
        if (request.type == static_cast<uint16_t>(ControlType::NodeHello))
        {
            ControlMessage message;
            if (!DecodeControl(request.type, request.payload, message))
                return ReplyControl(request, ControlError{WireStatus::InvalidInput});
            if (std::get<NodeHello>(message).role != ControlRole::Map)
            {
                Close();
                return ReplyControl(request, NodeHelloResult{WireStatus::Unauthorized});
            }
            auto reply = ReplyControl(request, NodeHelloResult{WireStatus::Ok});
            hello_ = true;
            return reply;
        }
        SocialMessage message;
        if (!DecodeSocial(request.type, request.payload, message))
            return ReplyControl(request, ControlError{WireStatus::InvalidInput});
        const SocialRequestId id{request.requestHi, request.requestLo};
        if (const auto* publish = std::get_if<SocialPublish>(&message)) return Publish(request, id, *publish);
        if (const auto* poll = std::get_if<SocialPoll>(&message)) return Poll(request, id, *poll);
        if (const auto* accept = std::get_if<SocialAccept>(&message)) return Accept(request, id, *accept);
        return Ack(request, id, std::get<SocialAck>(message));
    }

private:
    Frame Envelope(const Frame& request) const
    {
        Frame result;
        result.requestHi = request.requestHi; result.requestLo = request.requestLo;
        result.sourceNode = config_.localNode; result.sourceBoot = config_.localBoot;
        return result;
    }
    template <typename Message>
    Frame ReplyControl(const Frame& request, const Message& value) const
    {
        const ControlMessage message(value);
        auto result = Envelope(request);
        result.type = MessageTypeOf(message); result.payload = EncodeControl(message);
        return result;
    }
    template <typename Message>
    Frame ReplySocial(const Frame& request, const Message& value) const
    {
        const SocialMessage message(value);
        auto result = Envelope(request);
        result.type = SocialTypeOf(message); result.payload = EncodeSocial(message);
        return result;
    }
    static SocialReceipt Receipt(const SocialPublish& request, SocialStatus status)
    { return {status, request.world, request.sender, request.client, std::nullopt, std::nullopt}; }
    static bool SameAck(const SocialAck& a, const SocialAck& b)
    {
        return a.world == b.world && a.recipient == b.recipient && a.recipientLeaseEpoch == b.recipientLeaseEpoch &&
            a.server == b.server && a.recipientSequence == b.recipientSequence;
    }
    Frame Publish(const Frame& frame, const SocialRequestId& id, const SocialPublish& request)
    {
        const auto refuse = [&](SocialStatus status) { return ReplySocial(frame, Receipt(request, status)); };
        if (!hello_ || !config_.acl.allowPublish) return refuse(SocialStatus::Unauthorized);
        if (request.scope == ChatScope::Party) return refuse(SocialStatus::Unsupported);
        try
        {
            const auto result = backend_ ? backend_->Publish(config_.peer, id, request)
                                         : Receipt(request, SocialStatus::RetryLater);
            if (closed_) return refuse(SocialStatus::RetryLater);
            if (result.world != request.world || result.sender != request.sender || !(result.client == request.client))
                return refuse(SocialStatus::RetryLater);
            return ReplySocial(frame, result); // validates all provider fields/status
        }
        catch (...) { return refuse(SocialStatus::RetryLater); }
    }
    Frame Ack(const Frame& frame, const SocialRequestId& id, const SocialAck& request)
    {
        const auto refuse = [&](SocialStatus status) { return ReplySocial(frame, SocialAckResult{status, request}); };
        if (!hello_ || !config_.acl.allowAck) return refuse(SocialStatus::Unauthorized);
        try
        {
            const auto result = backend_ ? backend_->Ack(config_.peer, id, request)
                                         : SocialAckResult{SocialStatus::RetryLater, request};
            if (closed_ || !SameAck(result.ack, request)) return refuse(SocialStatus::RetryLater);
            return ReplySocial(frame, result);
        }
        catch (...) { return refuse(SocialStatus::RetryLater); }
    }
    Frame Poll(const Frame& frame, const SocialRequestId& id, const SocialPoll& request)
    {
        const auto refuse = [&](SocialStatus status) {
            return ReplySocial(frame, SocialPollResult{status, request, std::nullopt});
        };
        if (!hello_ || !config_.acl.allowPoll) return refuse(SocialStatus::Unauthorized);
        try {
            const auto result = backend_ ? backend_->Poll(config_.peer, id, request)
                                         : SocialPollResult{SocialStatus::RetryLater, request, std::nullopt};
            if (closed_ || result.poll.world != request.world || result.poll.recipient != request.recipient ||
                result.poll.recipientLeaseEpoch != request.recipientLeaseEpoch)
                return refuse(SocialStatus::RetryLater);
            return ReplySocial(frame, result); // codec also checks the candidate's exact mailbox/epoch
        } catch (...) { return refuse(SocialStatus::RetryLater); }
    }
    Frame Accept(const Frame& frame, const SocialRequestId& id, const SocialAccept& request)
    {
        const auto& d = request.delivery;
        const SocialAck identity{d.world, d.recipient, d.recipientLeaseEpoch, d.server, d.recipientSequence};
        const auto refuse = [&](SocialStatus status) {
            return ReplySocial(frame, SocialAcceptResult{status, identity, SocialAcceptOutcome::Unknown});
        };
        if (!hello_ || !config_.acl.allowAccept) return refuse(SocialStatus::Unauthorized);
        try {
            const auto result = backend_ ? backend_->Accept(config_.peer, id, request)
                                         : SocialAcceptResult{SocialStatus::RetryLater, identity, SocialAcceptOutcome::Unknown};
            if (closed_ || !SameAck(result.identity, identity)) return refuse(SocialStatus::RetryLater);
            return ReplySocial(frame, result);
        } catch (...) { return refuse(SocialStatus::RetryLater); }
    }

    SocialSessionConfig config_;
    ISocialBackend* backend_ = nullptr;
    bool closed_ = false, hello_ = false, dispatching_ = false;
};

} // namespace mmo::services
