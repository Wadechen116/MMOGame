#include "SocialConnection.h"
#include "SocialTlsFixture.h"

#include <cstdio>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

using namespace mmo::services;
using mmo_test::social_tls::Fixtures;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

namespace {
SocialConnectionConfig Config(uint32_t limit)
{ return {{1, 100, {2, 200, ControlRole::Map}, {true, true}}, limit}; }
SocialPublish Publication() { return {1, 2, 3, {4, 5}, ChatScope::Whisper, 6, "hello"}; }
SocialAck Acknowledgement() { return {1, 6, 7, {70, 80}, 11}; }
SocialReceipt Receipt(const SocialPublish& request, SocialStatus status = SocialStatus::Ok)
{
    SocialReceipt result{status, request.world, request.sender, request.client, std::nullopt, std::nullopt};
    if (status == SocialStatus::Ok) { result.server = ChatId{70, 80}; result.recipientCount = 1; }
    return result;
}
Frame Hello(ControlRole role = ControlRole::Map)
{
    const ControlMessage message = NodeHello{role};
    return {MessageTypeOf(message), 9, 1, 2, 200, EncodeControl(message)};
}
Frame Request(const SocialMessage& value, uint64_t number)
{ return {SocialTypeOf(value), 9, number, 2, 200, EncodeSocial(value)}; }
Frame Exchange(NodeChannel& client, const Frame& request)
{
    CHECK(client.SendFrame(request));
    Frame reply;
    CHECK(client.ReceiveFrame(reply));
    CHECK(reply.sourceNode == 1 && reply.sourceBoot == 100);
    CHECK(reply.requestHi == request.requestHi && reply.requestLo == request.requestLo);
    return reply;
}
template <typename T>
T SocialExchange(NodeChannel& client, const Frame& request)
{
    const auto reply = Exchange(client, request);
    SocialMessage message;
    CHECK(DecodeSocial(reply.type, reply.payload, message) && std::holds_alternative<T>(message));
    return std::get<T>(message);
}
template <typename T>
T ControlExchange(NodeChannel& client, const Frame& request)
{
    const auto reply = Exchange(client, request);
    ControlMessage message;
    CHECK(DecodeControl(reply.type, reply.payload, message) && std::holds_alternative<T>(message));
    return std::get<T>(message);
}
void Enter(NodeChannel& client)
{ CHECK(ControlExchange<NodeHelloResult>(client, Hello()).status == WireStatus::Ok); }
void NoMoreReplies(NodeChannel& client)
{
    Frame reply;
    CHECK(!client.ReceiveFrame(reply));
    CHECK(!client.IsOpen());
}

// Mock authority only. Real TLS/session dispatch does not establish durable
// outbox/inbox, membership enforcement or actual cross-PC delivery guarantees.
class Backend : public ISocialBackend {
public:
    unsigned publishes = 0, acks = 0;
    std::thread::id expectedOwner;
    bool ownerMatched = true;
    AuthenticatedPeer lastPeer;
    SocialRequestId lastRequest;
    SocialPublish lastPublish;
    SocialAck lastAck;
    std::function<SocialReceipt(const SocialPublish&)> onPublish;
    std::function<SocialAckResult(const SocialAck&)> onAck;
    SocialReceipt Publish(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialPublish& value) override
    {
        Record(peer, id); ++publishes; lastPublish = value;
        return onPublish ? onPublish(value) : Receipt(value);
    }
    SocialAckResult Ack(const AuthenticatedPeer& peer, const SocialRequestId& id, const SocialAck& value) override
    {
        Record(peer, id); ++acks; lastAck = value;
        return onAck ? onAck(value) : SocialAckResult{SocialStatus::Ok, value};
    }
private:
    void Record(const AuthenticatedPeer& peer, const SocialRequestId& id)
    {
        ownerMatched = ownerMatched && expectedOwner == std::this_thread::get_id();
        lastPeer = peer; lastRequest = id;
    }
};

template <typename Client>
SocialConnectionResult Run(Fixtures& fixtures, SocialConnectionConfig config,
    Backend& backend, Client clientWork, uint32_t serverTimeoutMs = 2500)
{
    NodeListener listener(fixtures.Tls(1, serverTimeoutMs));
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    auto server = std::async(std::launch::async, [&] {
        auto channel = listener.Accept();
        CHECK(channel);
        backend.expectedOwner = std::this_thread::get_id();
        const auto result = RunSocialConnection(*channel, config, &backend);
        CHECK(!channel->IsOpen());
        return result;
    });
    auto client = NodeChannel::Connect(fixtures.Tls(2), "127.0.0.1", port);
    CHECK(client);
    clientWork(*client);
    client->Close();
    const auto result = server.get();
    CHECK(backend.ownerMatched && backend.expectedOwner != std::this_thread::get_id());
    return result;
}

void OperationDenialsDoNotCloseMapChannel(Fixtures& fixtures)
{
    Backend backend;
    backend.onPublish = [&](const SocialPublish& value) {
        return Receipt(value, backend.publishes == 2 ? SocialStatus::Unauthorized : SocialStatus::Ok);
    };
    const auto result = Run(fixtures, Config(6), backend, [](NodeChannel& client) {
        Enter(client);
        const auto request = Request(Publication(), 2);
        CHECK(SocialExchange<SocialReceipt>(client, request).status == SocialStatus::Ok);
        const auto denied = SocialExchange<SocialReceipt>(client, request);
        CHECK(denied.status == SocialStatus::Unauthorized && !denied.server && denied.client == Publication().client);
        auto another = Publication(); another.sender = 55; another.client = {56, 57};
        CHECK(SocialExchange<SocialReceipt>(client, Request(another, 4)).status == SocialStatus::Ok);
        CHECK(SocialExchange<SocialAckResult>(client, Request(Acknowledgement(), 5)).status == SocialStatus::Ok);
        auto party = Publication(); party.scope = ChatScope::Party;
        CHECK(SocialExchange<SocialReceipt>(client, Request(party, 6)).status == SocialStatus::Unsupported);
        NoMoreReplies(client);
    });
    CHECK(result.finish == SocialConnectionFinish::RequestLimit);
    CHECK(result.received == 6 && result.dispatched == 6 && result.replies == 6);
    CHECK(backend.publishes == 3 && backend.acks == 1); // Party never reached provider.
    CHECK(backend.lastPublish.sender == 55 && backend.lastPublish.client == (ChatId{56, 57}));
    CHECK(backend.lastPeer.node == 2 && backend.lastPeer.boot == 200 && backend.lastPeer.role == ControlRole::Map);
    CHECK(backend.lastRequest.hi == 9 && backend.lastRequest.lo == 5);

    Backend deniedAck;
    deniedAck.onAck = [&](const SocialAck& value) {
        const auto status = deniedAck.acks == 1 ? SocialStatus::NotOwner
            : deniedAck.acks == 2 ? SocialStatus::StaleEpoch
            : deniedAck.acks == 3 ? SocialStatus::ExpiredLease : SocialStatus::Ok;
        return SocialAckResult{status, value};
    };
    const auto ackResult = Run(fixtures, Config(5), deniedAck, [](NodeChannel& client) {
        Enter(client);
        uint64_t number = 2;
        for (const auto status : {SocialStatus::NotOwner, SocialStatus::StaleEpoch, SocialStatus::ExpiredLease, SocialStatus::Ok})
        {
            const auto reply = SocialExchange<SocialAckResult>(client, Request(Acknowledgement(), number++));
            CHECK(reply.status == status && EncodeSocial(reply.ack) == EncodeSocial(Acknowledgement()));
        }
        NoMoreReplies(client);
    });
    CHECK(ackResult.finish == SocialConnectionFinish::RequestLimit && ackResult.replies == 5 && deniedAck.acks == 4);
}

void DeploymentBindingRoleAndAcl(Fixtures& fixtures)
{
    for (unsigned mutation = 0; mutation < 2; ++mutation)
    {
        Backend backend;
        auto config = Config(8);
        if (mutation == 0) config.session.peer.node = 3;
        else config.session.peer.boot = 201;
        const auto result = Run(fixtures, config, backend, [](NodeChannel& client) {
            CHECK(client.SendFrame(Hello()));
            NoMoreReplies(client);
        });
        CHECK(result.finish == SocialConnectionFinish::PeerIdentity);
        CHECK(result.received == 1 && result.dispatched == 0 && result.replies == 0);
        CHECK(backend.publishes == 0 && backend.acks == 0);
    }
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend, [](NodeChannel& client) {
            CHECK(ControlExchange<NodeHelloResult>(client, Hello(ControlRole::Social)).status == WireStatus::Unauthorized);
            NoMoreReplies(client);
        });
        CHECK(result.finish == SocialConnectionFinish::SessionClosed && result.replies == 1);
        CHECK(backend.publishes == 0 && backend.acks == 0);
    }
    for (unsigned denied = 0; denied < 2; ++denied)
    {
        Backend backend;
        auto config = Config(3);
        config.session.acl.allowPublish = denied != 0;
        config.session.acl.allowAck = denied == 0;
        const auto result = Run(fixtures, config, backend, [denied](NodeChannel& client) {
            Enter(client);
            const auto publication = SocialExchange<SocialReceipt>(client, Request(Publication(), 2));
            CHECK(publication.status == (denied == 0 ? SocialStatus::Unauthorized : SocialStatus::Ok));
            const auto ack = SocialExchange<SocialAckResult>(client, Request(Acknowledgement(), 3));
            CHECK(ack.status == (denied == 1 ? SocialStatus::Unauthorized : SocialStatus::Ok));
            NoMoreReplies(client);
        });
        CHECK(result.finish == SocialConnectionFinish::RequestLimit && result.replies == 3);
        CHECK(backend.publishes == (denied == 0 ? 0u : 1u) && backend.acks == (denied == 1 ? 0u : 1u));
    }
    {
        Backend backend;
        auto config = Config(8); config.session.peer.role = ControlRole::Gateway;
        const auto result = Run(fixtures, config, backend, [](NodeChannel& client) { NoMoreReplies(client); });
        CHECK(result.finish == SocialConnectionFinish::InvalidConfig && result.received == 0);
    }
}

void MalformedExceptionsLimitsAndTimeout(Fixtures& fixtures)
{
    for (unsigned kind = 0; kind < 2; ++kind)
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend, [kind](NodeChannel& client) {
            Enter(client);
            auto request = kind == 0 ? Request(Publication(), 2) : Request(Acknowledgement(), 2);
            request.payload.pop_back();
            CHECK(ControlExchange<ControlError>(client, request).status == WireStatus::InvalidInput);
            NoMoreReplies(client); // final protocol error is delivered before EOF
        });
        CHECK(result.finish == SocialConnectionFinish::ProtocolError && result.replies == 2);
        CHECK(result.received == 2 && result.dispatched == 2 && backend.publishes == 0 && backend.acks == 0);
    }
    {
        Backend backend;
        backend.onPublish = [&](const SocialPublish& request) -> SocialReceipt {
            if (backend.publishes == 1) throw 42;
            return Receipt(request);
        };
        backend.onAck = [&](const SocialAck& request) -> SocialAckResult {
            if (backend.acks == 1) throw std::runtime_error("fixture backend unavailable");
            return {SocialStatus::Ok, request};
        };
        const auto result = Run(fixtures, Config(5), backend, [](NodeChannel& client) {
            Enter(client);
            const auto publication = Request(Publication(), 2);
            const auto failed = SocialExchange<SocialReceipt>(client, publication);
            CHECK(failed.status == SocialStatus::RetryLater && !failed.server && failed.client == Publication().client);
            CHECK(SocialExchange<SocialReceipt>(client, publication).status == SocialStatus::Ok);
            const auto ack = Request(Acknowledgement(), 3);
            CHECK(SocialExchange<SocialAckResult>(client, ack).status == SocialStatus::RetryLater);
            CHECK(SocialExchange<SocialAckResult>(client, ack).status == SocialStatus::Ok);
            NoMoreReplies(client);
        });
        CHECK(result.finish == SocialConnectionFinish::RequestLimit && result.replies == 5);
        CHECK(backend.publishes == 2 && backend.acks == 2);
    }
    for (const uint32_t limit : {0u, 4097u})
    {
        Backend backend;
        const auto result = Run(fixtures, Config(limit), backend, [](NodeChannel& client) { NoMoreReplies(client); });
        CHECK(result.finish == SocialConnectionFinish::InvalidConfig && result.received == 0 && result.replies == 0);
    }
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend,
            [](NodeChannel& client) { NoMoreReplies(client); }, 300);
        CHECK(result.finish == SocialConnectionFinish::ReceiveFailed && result.channelError == ChannelError::Timeout);
        CHECK(result.received == 0 && result.dispatched == 0 && result.replies == 0);
    }
    {
        Backend backend;
        const auto result = Run(fixtures, Config(8), backend, [](NodeChannel& client) {
            Enter(client);
            SocialDelivery unexpected{1,2,6,7,{4,5},{70,80},ChatScope::Whisper,6,11,"hello"};
            CHECK(client.SendFrame(Request(unexpected, 2)));
            NoMoreReplies(client);
        });
        CHECK(result.finish == SocialConnectionFinish::SessionClosed && result.received == 2 && result.replies == 1);
        CHECK(backend.publishes == 0 && backend.acks == 0);
    }
}
void RegistrationHealthGatesDispatchAndReply(Fixtures& fixtures)
{
    for (bool loseDuringProvider : {false,true}) {
        Backend backend;
        std::atomic<bool> healthy{true};
        auto config = Config(8);
        config.authorityUsable = [&] { return healthy.load(); };
        backend.onPublish = [&](const SocialPublish& p) {
            healthy = false;
            return Receipt(p);
        };
        const auto result = Run(fixtures,config,backend,[&](NodeChannel& client) {
            Enter(client);
            if (!loseDuringProvider) healthy = false;
            CHECK(client.SendFrame(Request(Publication(),2)));
            NoMoreReplies(client);
        });
        CHECK(result.finish == SocialConnectionFinish::AuthorityLost);
        CHECK(result.replies == 1 && backend.publishes == (loseDuringProvider ? 1u : 0u));
    }
    {
        Backend backend;
        auto config = Config(8);
        config.authorityUsable = []() -> bool { throw std::runtime_error("health unavailable"); };
        const auto result = Run(fixtures,config,backend,[](NodeChannel& client) { NoMoreReplies(client); });
        CHECK(result.finish == SocialConnectionFinish::AuthorityLost && backend.publishes == 0 && result.received == 0);
    }
}
} // namespace

int main()
{
    try
    {
        Fixtures fixtures;
        OperationDenialsDoNotCloseMapChannel(fixtures);
        DeploymentBindingRoleAndAcl(fixtures);
        MalformedExceptionsLimitsAndTimeout(fixtures);
        RegistrationHealthGatesDispatchAndReply(fixtures);
        std::puts("social_connection_tests: PASS actual loopback mTLS/session adapter (mock provider; no durable/cross-PC delivery)");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "social_connection_tests: %s\n", error.what());
        return 1;
    }
}
