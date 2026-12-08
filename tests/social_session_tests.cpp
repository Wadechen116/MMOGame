#include "SocialSession.h"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace mmo::services;
static unsigned checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

static SocialSessionConfig Config() { return {100, 200, {10, 20, ControlRole::Map}, {true, true}}; }
static SocialPublish Publication() { return {1, 2, 3, {4, 5}, ChatScope::Whisper, 6, "hello"}; }
static SocialAck Acknowledgement() { return {1, 6, 7, {8, 9}, 10}; }
static SocialReceipt Receipt(const SocialPublish& request, SocialStatus status = SocialStatus::Ok)
{
    SocialReceipt result{status, request.world, request.sender, request.client, std::nullopt, std::nullopt};
    if (status == SocialStatus::Ok) { result.server = ChatId{70, 80}; result.recipientCount = 2; }
    return result;
}
static Frame SocialRequest(const SocialMessage& value, uint64_t number = 2)
{ return {SocialTypeOf(value), UINT64_C(0xf123456789abcdef), number, 10, 20, EncodeSocial(value)}; }
static Frame Hello(ControlRole role = ControlRole::Map)
{
    const ControlMessage message = NodeHello{role};
    return {MessageTypeOf(message), UINT64_C(0xf123456789abcdef), 1, 10, 20, EncodeControl(message)};
}
static void CheckEnvelope(const Frame& reply, const Frame& request)
{
    CHECK(reply.requestHi == request.requestHi && reply.requestLo == request.requestLo);
    CHECK(reply.sourceNode == 100 && reply.sourceBoot == 200);
}
template <typename T>
static T SocialResponse(const std::optional<Frame>& frame, const Frame& request)
{
    CHECK(frame);
    CheckEnvelope(*frame, request);
    SocialMessage decoded;
    CHECK(DecodeSocial(frame->type, frame->payload, decoded));
    CHECK(std::holds_alternative<T>(decoded));
    CHECK(frame->type == SocialTypeOf(SocialMessage(T{})));
    return std::get<T>(decoded);
}
template <typename T>
static T ControlResponse(const std::optional<Frame>& frame, const Frame& request)
{
    CHECK(frame);
    CheckEnvelope(*frame, request);
    ControlMessage decoded;
    CHECK(DecodeControl(frame->type, frame->payload, decoded));
    CHECK(std::holds_alternative<T>(decoded));
    return std::get<T>(decoded);
}
static void Enter(SocialSession& session)
{
    const auto hello = Hello();
    CHECK(ControlResponse<NodeHelloResult>(session.Dispatch(hello), hello).status == WireStatus::Ok);
    CHECK(session.HelloAccepted() && !session.IsClosed());
}
static void CheckReceiptEcho(const SocialReceipt& reply, const SocialPublish& request)
{
    CHECK(reply.world == request.world && reply.sender == request.sender && reply.client == request.client);
}
static void CheckAckEcho(const SocialAckResult& reply, const SocialAck& request)
{ CHECK(EncodeSocial(reply.ack) == EncodeSocial(request)); }

// Only records transport-derived identity and simulates provider outcomes. This
// does NOT implement character authorization, durable dedup/outbox or delivery.
class MockBackend : public ISocialBackend {
public:
    unsigned publishes = 0, acks = 0, polls = 0, accepts = 0;
    AuthenticatedPeer lastPeer;
    SocialRequestId lastRequest;
    SocialPublish lastPublish;
    SocialAck lastAck;
    std::function<SocialReceipt(const SocialPublish&)> onPublish;
    std::function<SocialAckResult(const SocialAck&)> onAck;
    std::function<SocialPollResult(const SocialPoll&)> onPoll;
    std::function<SocialAcceptResult(const SocialAccept&)> onAccept;
    SocialReceipt Publish(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialPublish& value) override
    {
        ++publishes; lastPeer = peer; lastRequest = id; lastPublish = value;
        return onPublish ? onPublish(value) : Receipt(value);
    }
    SocialAckResult Ack(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialAck& value) override
    {
        ++acks; lastPeer = peer; lastRequest = id; lastAck = value;
        return onAck ? onAck(value) : SocialAckResult{SocialStatus::Ok, value};
    }
    SocialPollResult Poll(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialPoll& value) override
    {
        ++polls; lastPeer = peer; lastRequest = id;
        return onPoll ? onPoll(value) : SocialPollResult{SocialStatus::Ok,value,std::nullopt};
    }
    SocialAcceptResult Accept(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialAccept& value) override
    {
        ++accepts; lastPeer = peer; lastRequest = id;
        const auto& d = value.delivery;
        return onAccept ? onAccept(value) : SocialAcceptResult{SocialStatus::Ok,
            {d.world,d.recipient,d.recipientLeaseEpoch,d.server,d.recipientSequence},SocialAcceptOutcome::Accepted};
    }
};
static void CheckForwarded(const MockBackend& backend, const Frame& request)
{
    CHECK(backend.lastPeer.node == 10 && backend.lastPeer.boot == 20 && backend.lastPeer.role == ControlRole::Map);
    CHECK(backend.lastRequest.hi == request.requestHi && backend.lastRequest.lo == request.requestLo);
}

static void OrderingIdentityRoleAndAcl()
{
    for (unsigned mutation = 0; mutation < 8; ++mutation)
    {
        auto config = Config();
        switch (mutation)
        {
        case 0: config.localNode = 0; break; case 1: config.localBoot = 0; break;
        case 2: config.peer.node = 0; break; case 3: config.peer.boot = 0; break;
        case 4: config.peer.role = ControlRole::Registry; break; case 5: config.peer.role = ControlRole::Gateway; break;
        case 6: config.peer.role = ControlRole::Social; break; case 7: config.peer.role = static_cast<ControlRole>(255); break;
        }
        bool rejected = false;
        try { static_cast<void>(SocialSession(config, nullptr)); }
        catch (const std::invalid_argument&) { rejected = true; }
        CHECK(rejected);
    }
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        const auto publication = SocialRequest(Publication());
        auto denied = SocialResponse<SocialReceipt>(session.Dispatch(publication), publication);
        CHECK(denied.status == SocialStatus::Unauthorized && !denied.server);
        CheckReceiptEcho(denied, Publication());
        const auto ack = SocialRequest(Acknowledgement(), 3);
        const auto noHello = SocialResponse<SocialAckResult>(session.Dispatch(ack), ack);
        CHECK(noHello.status == SocialStatus::Unauthorized);
        CheckAckEcho(noHello, Acknowledgement());
        CHECK(backend.publishes == 0 && backend.acks == 0 && !session.HelloAccepted());
        Enter(session);
        CHECK(SocialResponse<SocialReceipt>(session.Dispatch(publication), publication).status == SocialStatus::Ok);
        CheckForwarded(backend, publication);
        CHECK(EncodeSocial(backend.lastPublish) == publication.payload);
        CHECK(SocialResponse<SocialAckResult>(session.Dispatch(ack), ack).status == SocialStatus::Ok);
        CheckForwarded(backend, ack);
        CHECK(EncodeSocial(backend.lastAck) == ack.payload);
        CHECK(backend.publishes == 1 && backend.acks == 1);
    }
    for (unsigned mutation = 0; mutation < 5; ++mutation)
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        auto frame = Hello();
        switch (mutation)
        {
        case 0: frame.sourceNode = 11; break; case 1: frame.sourceBoot = 21; break;
        case 2: frame.sourceNode = 0; break; case 3: frame.sourceBoot = 0; break;
        case 4: frame.requestHi = frame.requestLo = 0; break;
        }
        CHECK(!session.Dispatch(frame) && session.IsClosed() && !session.HelloAccepted());
        CHECK(backend.publishes == 0 && backend.acks == 0);
        CHECK(!session.Dispatch(Hello()));
    }
    for (const auto role : {ControlRole::Registry, ControlRole::Gateway, ControlRole::Social})
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        const auto hello = Hello(role);
        CHECK(ControlResponse<NodeHelloResult>(session.Dispatch(hello), hello).status == WireStatus::Unauthorized);
        CHECK(session.IsClosed() && !session.HelloAccepted() && backend.publishes == 0);
    }
    for (unsigned denied = 0; denied < 2; ++denied)
    {
        MockBackend backend;
        auto config = Config();
        config.acl.allowPublish = denied != 0;
        config.acl.allowAck = denied == 0;
        SocialSession session(config, &backend);
        Enter(session);
        const auto publication = SocialRequest(Publication());
        const auto ack = SocialRequest(Acknowledgement(), 3);
        CHECK(SocialResponse<SocialReceipt>(session.Dispatch(publication), publication).status ==
              (config.acl.allowPublish ? SocialStatus::Ok : SocialStatus::Unauthorized));
        CHECK(SocialResponse<SocialAckResult>(session.Dispatch(ack), ack).status ==
              (config.acl.allowAck ? SocialStatus::Ok : SocialStatus::Unauthorized));
        CHECK(backend.publishes == (config.acl.allowPublish ? 1u : 0u));
        CHECK(backend.acks == (config.acl.allowAck ? 1u : 0u));
        CHECK(session.HelloAccepted() && !session.IsClosed());
    }
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        Enter(session);
        auto request = SocialRequest(Publication()); request.sourceBoot = 21;
        CHECK(!session.Dispatch(request) && session.IsClosed() && backend.publishes == 0);
    }
}

static void UnsupportedPartyAndRepeatedAuthorityChecks()
{
    MockBackend backend;
    SocialSession session(Config(), &backend);
    Enter(session);
    auto party = Publication(); party.scope = ChatScope::Party;
    const auto request = SocialRequest(party);
    for (unsigned repeat = 0; repeat < 2; ++repeat)
    {
        const auto receipt = SocialResponse<SocialReceipt>(session.Dispatch(request), request);
        CHECK(receipt.status == SocialStatus::Unsupported && !receipt.server && !receipt.recipientCount);
        CheckReceiptEcho(receipt, party);
        CHECK(backend.publishes == 0 && session.HelloAccepted() && !session.IsClosed());
    }
    const auto publish = SocialRequest(Publication());
    const auto original = SocialResponse<SocialReceipt>(session.Dispatch(publish), publish);
    CHECK(original.status == SocialStatus::Ok && backend.publishes == 1);
    backend.onPublish = [](const SocialPublish& value) { return Receipt(value, SocialStatus::Unauthorized); };
    const auto revokedCharacter = SocialResponse<SocialReceipt>(session.Dispatch(publish), publish);
    CHECK(revokedCharacter.status == SocialStatus::Unauthorized && backend.publishes == 2);
    CheckForwarded(backend, publish);
    CHECK(session.HelloAccepted() && !session.IsClosed());
    backend.onPublish = {};
    auto nextLease = Publication(); nextLease.senderLeaseEpoch = 4;
    const auto retried = SocialRequest(nextLease, 22);
    const auto recovered = SocialResponse<SocialReceipt>(session.Dispatch(retried), retried);
    CHECK(recovered.status == SocialStatus::Ok && recovered.server == original.server && backend.publishes == 3);
    CHECK(backend.lastPublish.senderLeaseEpoch == 4 && backend.lastPublish.client == Publication().client);
    CheckForwarded(backend, retried);

    backend.onAck = [](const SocialAck& ack) {
        return SocialAckResult{ack.recipientLeaseEpoch == 7 ? SocialStatus::NotOwner : SocialStatus::Ok, ack};
    };
    auto oldAck = Acknowledgement();
    const auto old = SocialRequest(oldAck, 31);
    const auto oldReply = SocialResponse<SocialAckResult>(session.Dispatch(old), old);
    CHECK(oldReply.status == SocialStatus::NotOwner && backend.acks == 1);
    CheckAckEcho(oldReply, oldAck);
    CHECK(!session.IsClosed());
    auto newAck = oldAck; newAck.recipientLeaseEpoch = 8;
    const auto current = SocialRequest(newAck, 32);
    const auto currentReply = SocialResponse<SocialAckResult>(session.Dispatch(current), current);
    CHECK(currentReply.status == SocialStatus::Ok && backend.acks == 2);
    CheckAckEcho(currentReply, newAck);
    CheckForwarded(backend, current);
    CHECK(backend.lastAck.recipientLeaseEpoch == 8 && backend.lastAck.server == oldAck.server);
    backend.onAck = [](const SocialAck& ack) { return SocialAckResult{SocialStatus::ExpiredLease, ack}; };
    CHECK(SocialResponse<SocialAckResult>(session.Dispatch(current), current).status == SocialStatus::ExpiredLease);
    CHECK(backend.acks == 3 && session.HelloAccepted() && !session.IsClosed());
}

static void ProviderCorrelationAndFailures()
{
    for (unsigned mutation = 0; mutation < 11; ++mutation)
    {
        MockBackend backend;
        backend.onPublish = [mutation](const SocialPublish& value) -> SocialReceipt {
            auto result = Receipt(value);
            switch (mutation)
            {
            case 0: ++result.world; break; case 1: ++result.sender; break;
            case 2: ++result.client.hi; break; case 3: ++result.client.lo; break;
            case 4: result.server = ChatId{}; break; case 5: result.server.reset(); break;
            case 6: result.recipientCount.reset(); break; case 7: result.recipientCount = SocialMaxRecipients + 1; break;
            case 8: result.status = SocialStatus::Conflict; break; // success-only fields retained
            case 9: result.status = static_cast<SocialStatus>(16); break;
            case 10: throw std::runtime_error("provider unavailable");
            }
            return result;
        };
        SocialSession session(Config(), &backend);
        Enter(session);
        const auto request = SocialRequest(Publication());
        const auto reply = SocialResponse<SocialReceipt>(session.Dispatch(request), request);
        CHECK(reply.status == SocialStatus::RetryLater && !reply.server && !reply.recipientCount);
        CheckReceiptEcho(reply, Publication());
        CHECK(backend.publishes == 1 && session.HelloAccepted() && !session.IsClosed());
    }
    for (unsigned mutation = 0; mutation < 8; ++mutation)
    {
        MockBackend backend;
        backend.onAck = [mutation](const SocialAck& value) -> SocialAckResult {
            SocialAckResult result{SocialStatus::Ok, value};
            switch (mutation)
            {
            case 0: ++result.ack.world; break; case 1: ++result.ack.recipient; break;
            case 2: ++result.ack.recipientLeaseEpoch; break; case 3: ++result.ack.server.hi; break;
            case 4: ++result.ack.server.lo; break; case 5: ++result.ack.recipientSequence; break;
            case 6: result.status = static_cast<SocialStatus>(16); break;
            case 7: throw 99;
            }
            return result;
        };
        SocialSession session(Config(), &backend);
        Enter(session);
        const auto request = SocialRequest(Acknowledgement(), 3);
        const auto reply = SocialResponse<SocialAckResult>(session.Dispatch(request), request);
        CHECK(reply.status == SocialStatus::RetryLater);
        CheckAckEcho(reply, Acknowledgement());
        CHECK(backend.acks == 1 && session.HelloAccepted() && !session.IsClosed());
    }
    {
        SocialSession session(Config(), nullptr);
        Enter(session);
        const auto request = SocialRequest(Publication());
        const auto receipt = SocialResponse<SocialReceipt>(session.Dispatch(request), request);
        CHECK(receipt.status == SocialStatus::RetryLater);
        CheckReceiptEcho(receipt, Publication());
        const auto ack = SocialRequest(Acknowledgement(), 3);
        const auto result = SocialResponse<SocialAckResult>(session.Dispatch(ack), ack);
        CHECK(result.status == SocialStatus::RetryLater);
        CheckAckEcho(result, Acknowledgement());
    }
    for (const auto status : {SocialStatus::Unauthorized, SocialStatus::NotOwner, SocialStatus::ExpiredLease,
         SocialStatus::StaleEpoch, SocialStatus::Conflict, SocialStatus::Overloaded})
    {
        MockBackend backend;
        backend.onPublish = [status](const SocialPublish& value) { return Receipt(value, status); };
        backend.onAck = [status](const SocialAck& value) { return SocialAckResult{status, value}; };
        SocialSession session(Config(), &backend);
        Enter(session);
        const auto request = SocialRequest(Publication());
        CHECK(SocialResponse<SocialReceipt>(session.Dispatch(request), request).status == status);
        const auto ack = SocialRequest(Acknowledgement(), 3);
        CHECK(SocialResponse<SocialAckResult>(session.Dispatch(ack), ack).status == status);
        CHECK(session.HelloAccepted() && !session.IsClosed());
    }
}

static void MailboxOperations()
{
    MockBackend backend;
    const SocialPoll poll{1,3,4};
    const SocialAccept accept{{1,2,3,4,{5,6},{7,8},ChatScope::Whisper,3,9,"hello"}};
    const auto pollRequest = SocialRequest(poll, 50);
    const auto acceptRequest = SocialRequest(accept, 51);
    SocialSession denied(Config(), &backend);
    Enter(denied);
    CHECK(SocialResponse<SocialPollResult>(denied.Dispatch(pollRequest),pollRequest).status == SocialStatus::Unauthorized);
    CHECK(SocialResponse<SocialAcceptResult>(denied.Dispatch(acceptRequest),acceptRequest).status == SocialStatus::Unauthorized);
    CHECK(backend.polls == 0 && backend.accepts == 0);
    auto config = Config(); config.acl.allowPoll = config.acl.allowAccept = true;
    SocialSession session(config, &backend);
    CHECK(SocialResponse<SocialPollResult>(session.Dispatch(pollRequest),pollRequest).status == SocialStatus::Unauthorized);
    CHECK(backend.polls == 0);
    Enter(session);
    CHECK(SocialResponse<SocialPollResult>(session.Dispatch(pollRequest),pollRequest).status == SocialStatus::Ok);
    CheckForwarded(backend,pollRequest);
    backend.onPoll = [&](const SocialPoll& p) { return SocialPollResult{SocialStatus::Ok,p,accept.delivery}; };
    CHECK(SocialResponse<SocialPollResult>(session.Dispatch(pollRequest),pollRequest).candidate.has_value());
    for (int mutation = 0; mutation < 5; ++mutation) {
        backend.onPoll = [&](const SocialPoll& p) {
            SocialPollResult result{SocialStatus::Ok,p,accept.delivery};
            if (mutation == 0) ++result.poll.world;
            if (mutation == 1) ++result.poll.recipient;
            if (mutation == 2) ++result.poll.recipientLeaseEpoch;
            if (mutation == 3) ++result.candidate->recipientLeaseEpoch;
            if (mutation == 4) result.status = SocialStatus::Unauthorized; // cannot attach a candidate on refusal
            return result;
        };
        const auto response = SocialResponse<SocialPollResult>(session.Dispatch(pollRequest),pollRequest);
        CHECK(response.status == SocialStatus::RetryLater && !response.candidate && !session.IsClosed());
    }
    backend.onPoll = [](const SocialPoll&) -> SocialPollResult { throw std::runtime_error("provider failure"); };
    CHECK(SocialResponse<SocialPollResult>(session.Dispatch(pollRequest),pollRequest).status == SocialStatus::RetryLater);
    for (const auto outcome : {SocialAcceptOutcome::Accepted,SocialAcceptOutcome::Duplicate,SocialAcceptOutcome::Cancelled}) {
        backend.onAccept = [&](const SocialAccept& a) {
            const auto& d = a.delivery;
            return SocialAcceptResult{SocialStatus::Ok,{d.world,d.recipient,d.recipientLeaseEpoch,d.server,d.recipientSequence},outcome};
        };
        CHECK(SocialResponse<SocialAcceptResult>(session.Dispatch(acceptRequest),acceptRequest).outcome == outcome);
        CheckForwarded(backend,acceptRequest);
    }
    for (int mutation = 0; mutation < 5; ++mutation) {
        backend.onAccept = [&](const SocialAccept& a) {
            const auto& d = a.delivery;
            SocialAcceptResult result{SocialStatus::Ok,{d.world,d.recipient,d.recipientLeaseEpoch,d.server,d.recipientSequence},SocialAcceptOutcome::Accepted};
            if (mutation == 0) ++result.identity.recipient;
            if (mutation == 1) ++result.identity.recipientLeaseEpoch;
            if (mutation == 2) ++result.identity.server.lo;
            if (mutation == 3) ++result.identity.recipientSequence;
            if (mutation == 4) result.outcome = SocialAcceptOutcome::Unknown;
            return result;
        };
        const auto response = SocialResponse<SocialAcceptResult>(session.Dispatch(acceptRequest),acceptRequest);
        CHECK(response.status == SocialStatus::RetryLater && response.outcome == SocialAcceptOutcome::Unknown && !session.IsClosed());
    }
    backend.onAccept = [](const SocialAccept&) -> SocialAcceptResult { throw std::runtime_error("provider failure"); };
    CHECK(SocialResponse<SocialAcceptResult>(session.Dispatch(acceptRequest),acceptRequest).status == SocialStatus::RetryLater);
}

static void ProtocolMalformedAndReentrancy()
{
    for (const uint16_t type : {uint16_t{0}, uint16_t{2}, uint16_t{10}, uint16_t{12}, uint16_t{20},
        uint16_t{101}, uint16_t{102}, uint16_t{104}, uint16_t{106}, uint16_t{108}, uint16_t{109}, uint16_t{65535}})
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        Enter(session);
        auto request = SocialRequest(Publication()); request.type = type;
        CHECK(!session.Dispatch(request) && session.IsClosed() && !session.HelloAccepted());
        CHECK(backend.publishes == 0 && backend.acks == 0);
    }
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        auto hello = Hello(); hello.payload.pop_back();
        CHECK(ControlResponse<ControlError>(session.Dispatch(hello), hello).status == WireStatus::InvalidInput);
        CHECK(!session.HelloAccepted() && !session.IsClosed());
        Enter(session);
        for (unsigned mutation = 0; mutation < 3; ++mutation)
        {
            auto request = mutation == 2 ? SocialRequest(Acknowledgement(), 3) : SocialRequest(Publication());
            if (mutation == 0) request.payload.back() = 0;
            else if (mutation == 1) request.payload.resize(SocialMaxPayloadBytes + 1);
            else request.payload.pop_back();
            CHECK(ControlResponse<ControlError>(session.Dispatch(request), request).status == WireStatus::InvalidInput);
            CHECK(backend.publishes == 0 && backend.acks == 0 && !session.IsClosed() && session.HelloAccepted());
        }
        auto helloHiOnly = Hello(); helloHiOnly.requestLo = 0;
        CHECK(ControlResponse<NodeHelloResult>(session.Dispatch(helloHiOnly), helloHiOnly).status == WireStatus::Ok);
        auto helloLoOnly = Hello(); helloLoOnly.requestHi = 0;
        CHECK(ControlResponse<NodeHelloResult>(session.Dispatch(helloLoOnly), helloLoOnly).status == WireStatus::Ok);
    }
    for (unsigned method = 0; method < 2; ++method)
    {
        MockBackend backend;
        SocialSession session(Config(), &backend);
        Enter(session);
        std::optional<Frame> nested;
        backend.onPublish = [&](const SocialPublish& value) {
            nested = session.Dispatch(SocialRequest(Acknowledgement(), 3)); return Receipt(value);
        };
        backend.onAck = [&](const SocialAck& value) {
            nested = session.Dispatch(SocialRequest(Publication())); return SocialAckResult{SocialStatus::Ok, value};
        };
        if (method == 0)
        {
            const auto request = SocialRequest(Publication());
            CHECK(SocialResponse<SocialReceipt>(session.Dispatch(request), request).status == SocialStatus::RetryLater);
            CHECK(backend.publishes == 1 && backend.acks == 0);
        }
        else
        {
            const auto request = SocialRequest(Acknowledgement(), 3);
            CHECK(SocialResponse<SocialAckResult>(session.Dispatch(request), request).status == SocialStatus::RetryLater);
            CHECK(backend.publishes == 0 && backend.acks == 1);
        }
        CHECK(!nested && session.IsClosed() && !session.HelloAccepted());
        CHECK(!session.Dispatch(Hello()));
    }
}

int main()
{
    try
    {
        OrderingIdentityRoleAndAcl();
        UnsupportedPartyAndRepeatedAuthorityChecks();
        ProviderCorrelationAndFailures();
        MailboxOperations();
        ProtocolMalformedAndReentrancy();
        std::printf("social_session_tests: %u checks passed (mock provider only; no durable/cross-PC delivery)\n", checks);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "social_session_tests: %s\n", error.what());
        return 1;
    }
}
