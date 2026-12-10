#include "PartyAuthorityConnection.h"
#include "SocialTlsFixture.h"
#include <atomic>
#include <cstdio>
#include <functional>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

using namespace mmo::services;
using mmo_test::social_tls::Fixtures;
namespace pa = mmo::core::partyauth;
namespace {
std::atomic<unsigned> checks{0};
#define CHECK(value) do { ++checks; if (!(value)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #value); } while (false)

PartyAuthorityConnectionConfig Config(uint32_t limit,ControlRole role = ControlRole::Map)
{ return {{1,100,7,{2,200,role},{true,true,true},{}},limit,{}}; }
PartyMutation Mutation()
{
    PartyMutation value; value.world = 7; value.actorLeaseEpoch = 77;
    value.request = {101,31,41}; value.body = {pa::Op::Create,0,0,0}; return value;
}
PartyGrantRequest Query() { return {7,101,102}; }
pa::Grant Grant() { return {11,19,{101,9,31},{102,10,32}}; }
PartyAuthorizeRequest Authorization() { return {7,Grant()}; }
PartyMutationSummary Summary()
{
    PartyMutationSummary value; value.party = 11; value.generation = 19; value.epoch = 9;
    value.invitationsChanged = true; return value;
}
Frame Hello(ControlRole role = ControlRole::Map)
{
    const ControlMessage message = NodeHello{role};
    return {MessageTypeOf(message),UINT64_C(0xf123456789abcdef),1,2,200,EncodeControl(message)};
}
Frame Request(const PartyRpcMessage& value,uint64_t number = 2)
{ return {PartyRpcTypeOf(value),UINT64_C(0xf123456789abcdef),number,2,200,EncodePartyRpc(value)}; }
Frame Exchange(NodeChannel& client,const Frame& request)
{
    CHECK(client.SendFrame(request)); Frame reply; CHECK(client.ReceiveFrame(reply));
    CHECK(reply.sourceNode == 1 && reply.sourceBoot == 100);
    CHECK(reply.requestHi == request.requestHi && reply.requestLo == request.requestLo);
    return reply;
}
template<class T> T Rpc(NodeChannel& client,const Frame& request)
{
    const auto reply = Exchange(client,request); PartyRpcMessage decoded;
    CHECK(DecodePartyRpc(reply.type,reply.payload,decoded) && std::holds_alternative<T>(decoded));
    return std::get<T>(decoded);
}
template<class T> T Control(NodeChannel& client,const Frame& request)
{
    const auto reply = Exchange(client,request); ControlMessage decoded;
    CHECK(DecodeControl(reply.type,reply.payload,decoded) && std::holds_alternative<T>(decoded));
    return std::get<T>(decoded);
}
void Enter(NodeChannel& client,ControlRole role = ControlRole::Map)
{ CHECK(Control<NodeHelloResult>(client,Hello(role)).status == WireStatus::Ok); }
void NoMore(NodeChannel& client)
{ Frame reply; CHECK(!client.ReceiveFrame(reply)); CHECK(!client.IsOpen()); }

// Mock authority only. These tests establish the actual TLS/session boundary,
// not the future provider's same-transaction registration/character admission.
class Backend : public IPartyAuthorityBackend {
public:
    unsigned mutations = 0,grants = 0,authorizations = 0;
    std::thread::id expectedOwner;
    bool ownerMatched = true;
    NodeChannel* channel = nullptr;
    AuthenticatedPeer peer;
    PartyAuthorityRequestId correlation;
    PartyMutation lastMutation;
    std::function<PartyMutationResult(const PartyMutation&)> mutate;
    std::function<PartyGrantResult(const PartyGrantRequest&)> grant;
    std::function<PartyAuthorizeResult(const PartyAuthorizeRequest&)> authorize;
    void Record(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id)
    { ownerMatched = ownerMatched && expectedOwner == std::this_thread::get_id(); peer = p; correlation = id; }
    PartyMutationResult Mutate(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id,const PartyMutation& value) override
    {
        Record(p,id); ++mutations; lastMutation = value;
        return mutate ? mutate(value) : PartyMutationResult{PartyRpcStatus::Ok,value,Summary()};
    }
    PartyGrantResult CurrentGrant(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id,const PartyGrantRequest& value) override
    {
        Record(p,id); ++grants;
        return grant ? grant(value) : PartyGrantResult{PartyRpcStatus::Ok,value,Grant()};
    }
    PartyAuthorizeResult AuthorizeDelivery(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id,const PartyAuthorizeRequest& value) override
    {
        Record(p,id); ++authorizations;
        return authorize ? authorize(value) : PartyAuthorizeResult{PartyRpcStatus::Ok,value,
            value.grant.party ? pa::Result::Ok : pa::Result::NoSuchParty};
    }
};
template<class Client>
PartyAuthorityConnectionResult Run(Fixtures& fixtures,PartyAuthorityConnectionConfig config,Backend& backend,
    Client clientWork,uint32_t timeout = 2500,const std::atomic<bool>* stopping = nullptr,
    std::function<void(Frame&)> corruptPrefetched = {})
{
    NodeListener listener(fixtures.Tls(1,timeout)); CHECK(listener.Listen()); const auto port = listener.BoundPort();
    CHECK(port != 0 && port != 19001);
    auto server = std::async(std::launch::async,[&] {
        auto channel = listener.Accept(); CHECK(channel);
        backend.expectedOwner = std::this_thread::get_id(); backend.channel = channel.get();
        std::optional<Frame> prefetched;
        if (corruptPrefetched) {
            Frame frame; CHECK(channel->ReceiveFrame(frame)); corruptPrefetched(frame); prefetched = std::move(frame);
        }
        const auto result = RunPartyAuthorityConnection(*channel,config,&backend,std::move(prefetched),stopping);
        CHECK(!channel->IsOpen()); backend.channel = nullptr;
        return result;
    });
    auto client = NodeChannel::Connect(fixtures.Tls(2),"127.0.0.1",port); CHECK(client);
    clientWork(*client); client->Close(); const auto result = server.get();
    CHECK(backend.ownerMatched && backend.expectedOwner != std::this_thread::get_id()); return result;
}

void OrderingRolesAclAndEcho(Fixtures& fixtures)
{
    Backend map;
    const auto result = Run(fixtures,Config(6),map,[](NodeChannel& client) {
        const auto request = Request(Mutation());
        auto reply = Rpc<PartyMutationResult>(client,request);
        CHECK(reply.status == PartyRpcStatus::Unauthorized && !reply.outcome && SamePartyMutation(reply.mutation,Mutation()));
        Enter(client);
        auto wrongWorld = Mutation(); wrongWorld.world = 8;
        CHECK(Rpc<PartyMutationResult>(client,Request(wrongWorld,3)).status == PartyRpcStatus::Unauthorized);
        CHECK(Rpc<PartyMutationResult>(client,Request(Mutation(),4)).status == PartyRpcStatus::Ok);
        CHECK(Rpc<PartyGrantResult>(client,Request(Query(),5)).status == PartyRpcStatus::Unauthorized);
        CHECK(Rpc<PartyAuthorizeResult>(client,Request(Authorization(),6)).status == PartyRpcStatus::Unauthorized);
        NoMore(client);
    });
    CHECK(result.finish == PartyAuthorityConnectionFinish::RequestLimit);
    CHECK(result.received == 6 && result.dispatched == 6 && result.replies == 6);
    CHECK(map.mutations == 1 && map.grants == 0 && map.authorizations == 0);
    CHECK(map.peer.node == 2 && map.peer.boot == 200 && map.peer.role == ControlRole::Map);
    CHECK(map.correlation.hi == UINT64_C(0xf123456789abcdef) && map.correlation.lo == 4);
    CHECK(SamePartyMutation(map.lastMutation,Mutation()) && map.lastMutation.actorLeaseEpoch != map.lastMutation.request.sessionGeneration);

    Backend social;
    social.grant = [&](const PartyGrantRequest& value) {
        auto candidate = Grant();
        if (social.grants == 2) candidate = {0,0,{value.sender,0,0},{value.recipient,0,0}};
        return PartyGrantResult{PartyRpcStatus::Ok,value,candidate};
    };
    const auto queried = Run(fixtures,Config(6,ControlRole::Social),social,[](NodeChannel& client) {
        Enter(client,ControlRole::Social);
        CHECK(Rpc<PartyMutationResult>(client,Request(Mutation(),2)).status == PartyRpcStatus::Unauthorized);
        const auto query = Rpc<PartyGrantResult>(client,Request(Query(),3)); CHECK(query.status == PartyRpcStatus::Ok && query.grant);
        CHECK(Rpc<PartyAuthorizeResult>(client,Request(Authorization(),4)).result == pa::Result::Ok);
        const auto empty = Rpc<PartyGrantResult>(client,Request(Query(),5));
        CHECK(empty.status == PartyRpcStatus::Ok && empty.grant && empty.grant->party == 0);
        const PartyAuthorizeRequest value{7,*empty.grant};
        CHECK(Rpc<PartyAuthorizeResult>(client,Request(value,6)).result == pa::Result::NoSuchParty);
        NoMore(client);
    });
    CHECK(queried.finish == PartyAuthorityConnectionFinish::RequestLimit && queried.replies == 6);
    CHECK(social.mutations == 0 && social.grants == 2 && social.authorizations == 2);
    CHECK(social.peer.role == ControlRole::Social);
    {
        Backend denied; auto config = Config(4); config.session.acl = {};
        const auto noAcl = Run(fixtures,config,denied,[](NodeChannel& client) {
            Enter(client);
            CHECK(Rpc<PartyMutationResult>(client,Request(Mutation())).status == PartyRpcStatus::Unauthorized);
            CHECK(Rpc<PartyGrantResult>(client,Request(Query(),3)).status == PartyRpcStatus::Unauthorized);
            CHECK(Rpc<PartyAuthorizeResult>(client,Request(Authorization(),4)).status == PartyRpcStatus::Unauthorized);
            NoMore(client);
        });
        CHECK(noAcl.finish == PartyAuthorityConnectionFinish::RequestLimit && noAcl.replies == 4);
        CHECK(!denied.mutations && !denied.grants && !denied.authorizations);
    }
}
void ProviderFaultsAndNoAuthorityCache(Fixtures& fixtures)
{
    Backend backend;
    backend.mutate = [&](const PartyMutation& value) {
        if (backend.mutations == 1) throw std::runtime_error("fixture backend unavailable");
        if (backend.mutations == 3) return PartyMutationResult{PartyRpcStatus::Unauthorized,value,std::nullopt};
        PartyMutationResult result{PartyRpcStatus::Ok,value,Summary()};
        if (backend.mutations == 2) ++result.mutation.actorLeaseEpoch;
        result.outcome->replayed = backend.mutations == 4;
        return result;
    };
    const auto result = Run(fixtures,Config(5),backend,[](NodeChannel& client) {
        Enter(client); const auto request = Request(Mutation());
        for (const auto status : {PartyRpcStatus::Unavailable,PartyRpcStatus::Unavailable,PartyRpcStatus::Unauthorized,PartyRpcStatus::Ok}) {
            const auto reply = Rpc<PartyMutationResult>(client,request);
            CHECK(reply.status == status && SamePartyMutation(reply.mutation,Mutation()));
            CHECK(status == PartyRpcStatus::Ok ? reply.outcome && reply.outcome->replayed : !reply.outcome);
        }
        NoMore(client);
    });
    CHECK(result.finish == PartyAuthorityConnectionFinish::RequestLimit && result.replies == 5 && backend.mutations == 4);
}
void IdentityProtocolLimitsAndDeadline(Fixtures& fixtures)
{
    for (unsigned bad = 0; bad < 2; ++bad) {
        Backend backend; auto config = Config(8);
        if (bad == 0) config.session.peer.node = 3; else config.session.peer.boot = 201;
        const auto result = Run(fixtures,config,backend,[bad](NodeChannel& client) {
            if (bad == 1) CHECK(client.SendFrame(Hello()));
            NoMore(client);
        });
        CHECK(result.finish == PartyAuthorityConnectionFinish::PeerIdentity && result.dispatched == 0 && result.replies == 0);
        CHECK(!backend.mutations && !backend.grants && !backend.authorizations);
    }
    {
        Backend backend;
        const auto result = Run(fixtures,Config(8),backend,[](NodeChannel& client) {
            CHECK(Control<NodeHelloResult>(client,Hello(ControlRole::Social)).status == WireStatus::Unauthorized);
            NoMore(client);
        });
        CHECK(result.finish == PartyAuthorityConnectionFinish::SessionClosed && result.replies == 1);
    }
    {
        Backend backend; auto config = Config(8); config.session.localBoot = 101;
        const auto result = Run(fixtures,config,backend,[](NodeChannel& client) { CHECK(client.SendFrame(Hello())); NoMore(client); });
        CHECK(result.finish == PartyAuthorityConnectionFinish::SendFailed && result.channelError == ChannelError::PeerIdentity);
    }
    for (const uint32_t limit : {0u,4097u}) {
        Backend backend; const auto result = Run(fixtures,Config(limit),backend,[](NodeChannel& client) { NoMore(client); });
        CHECK(result.finish == PartyAuthorityConnectionFinish::InvalidConfig && result.received == 0 && result.replies == 0);
    }
    for (unsigned defect = 0; defect < 2; ++defect) {
        Backend backend; auto config = Config(8);
        if (defect == 0) config.session.world = 0; else config.session.peer.role = ControlRole::Registry;
        const auto result = Run(fixtures,config,backend,[](NodeChannel& client) { NoMore(client); });
        CHECK(result.finish == PartyAuthorityConnectionFinish::InvalidConfig);
    }
    {
        Backend backend;
        const auto result = Run(fixtures,Config(1),backend,[](NodeChannel& client) { Enter(client); NoMore(client); });
        CHECK(result.finish == PartyAuthorityConnectionFinish::RequestLimit && result.received == 1 && result.replies == 1 && !backend.mutations);
    }
    {
        Backend backend;
        const auto result = Run(fixtures,Config(4096),backend,[](NodeChannel& client) { Enter(client); client.Close(); });
        CHECK(result.finish == PartyAuthorityConnectionFinish::ReceiveFailed && result.received == 1 && result.replies == 1);
    }
    {
        Backend backend;
        const auto result = Run(fixtures,Config(8),backend,[](NodeChannel& client) { NoMore(client); },250);
        CHECK(result.finish == PartyAuthorityConnectionFinish::ReceiveFailed && result.channelError == ChannelError::Timeout);
        CHECK(result.received == 0 && result.dispatched == 0 && result.replies == 0);
    }
    for (unsigned operation = 0; operation < 4; ++operation) {
        Backend backend; const auto role = operation == 0 || operation == 3 ? ControlRole::Map : ControlRole::Social;
        const auto result = Run(fixtures,Config(8,role),backend,[operation,role](NodeChannel& client) {
            if (operation != 3) Enter(client,role);
            Frame malformed = operation == 0 ? Request(Mutation()) : operation == 1 ? Request(Query()) :
                operation == 2 ? Request(Authorization()) : Hello();
            malformed.payload.pop_back();
            CHECK(Control<ControlError>(client,malformed).status == WireStatus::InvalidInput);
            NoMore(client);
        });
        CHECK(result.finish == PartyAuthorityConnectionFinish::ProtocolError && result.replies == (operation == 3 ? 1u : 2u));
        CHECK(!backend.mutations && !backend.grants && !backend.authorizations);
    }
    for (const auto type : {uint16_t(65000),uint16_t(201),uint16_t(203),uint16_t(205),uint16_t(65535)}) {
        Backend backend; const auto result = Run(fixtures,Config(8),backend,[type](NodeChannel& client) {
            Enter(client); auto unexpected = Request(Mutation()); unexpected.type = type;
            CHECK(client.SendFrame(unexpected)); NoMore(client);
        });
        CHECK(result.finish == PartyAuthorityConnectionFinish::SessionClosed && result.replies == 1 && !backend.mutations);
    }
    // Honest NodeChannel already rejects zero correlation in its framer. Here a
    // valid TLS-prefetched Hello is corrupted at the adapter seam to verify that
    // passing a prefetched application Frame never bypasses session identity.
    for (unsigned defect = 0; defect < 3; ++defect) {
        Backend backend;
        const auto result = Run(fixtures,Config(8),backend,[](NodeChannel& client) { CHECK(client.SendFrame(Hello())); NoMore(client); },
            2500,nullptr,[defect](Frame& frame) {
                if (defect == 0) frame.requestHi = frame.requestLo = 0;
                if (defect == 1) frame.sourceNode = 3;
                if (defect == 2) frame.sourceBoot = 201;
            });
        CHECK(result.finish == (defect == 0 ? PartyAuthorityConnectionFinish::SessionClosed : PartyAuthorityConnectionFinish::PeerIdentity));
        CHECK(result.replies == 0 && !backend.mutations);
    }
    {
        Backend backend; const auto result = Run(fixtures,Config(1),backend,[](NodeChannel& client) { Enter(client); NoMore(client); },
            2500,nullptr,[](Frame&) {});
        CHECK(result.finish == PartyAuthorityConnectionFinish::RequestLimit && result.received == 1 && result.replies == 1);
    }
}
void LocalHealthStopAndReentrancy(Fixtures& fixtures)
{
    for (unsigned phase = 0; phase < 3; ++phase) {
        Backend backend; std::atomic<bool> healthy{phase != 0}; auto config = Config(8);
        config.authorityUsable = [&] { return healthy.load(); };
        if (phase == 2) backend.mutate = [&](const PartyMutation& value) { healthy = false; return PartyMutationResult{PartyRpcStatus::Ok,value,Summary()}; };
        const auto result = Run(fixtures,config,backend,[&](NodeChannel& client) {
            if (phase == 0) { NoMore(client); return; }
            Enter(client); if (phase == 1) healthy = false;
            // Phase 1 may correctly fail closed before the client can send.
            CHECK(client.SendFrame(Request(Mutation())) || phase == 1); NoMore(client);
        });
        CHECK(result.finish == PartyAuthorityConnectionFinish::AuthorityLost);
        CHECK(result.replies == (phase == 0 ? 0u : 1u)); CHECK(backend.mutations == (phase == 2 ? 1u : 0u));
    }
    {
        Backend backend; auto config = Config(8); config.authorityUsable = []() -> bool { throw 7; };
        const auto result = Run(fixtures,config,backend,[](NodeChannel& client) { NoMore(client); });
        CHECK(result.finish == PartyAuthorityConnectionFinish::AuthorityLost && !result.received);
    }
    {
        Backend backend; auto config = Config(2); config.session.authorityUsable = [] { return false; };
        const auto result = Run(fixtures,config,backend,[](NodeChannel& client) {
            Enter(client); CHECK(Rpc<PartyMutationResult>(client,Request(Mutation())).status == PartyRpcStatus::Unavailable); NoMore(client);
        });
        CHECK(result.finish == PartyAuthorityConnectionFinish::RequestLimit && !backend.mutations && result.replies == 2);
    }
    for (const bool beforeReceive : {false,true}) {
        Backend backend; std::atomic<bool> stopping{beforeReceive};
        backend.mutate = [&](const PartyMutation& value) { stopping = true; return PartyMutationResult{PartyRpcStatus::Ok,value,Summary()}; };
        const auto result = Run(fixtures,Config(8),backend,[&](NodeChannel& client) {
            if (!beforeReceive) { Enter(client); CHECK(client.SendFrame(Request(Mutation()))); }
            NoMore(client);
        },2500,&stopping);
        CHECK(result.finish == PartyAuthorityConnectionFinish::Stopped && result.replies == (beforeReceive ? 0u : 1u));
        CHECK(backend.mutations == (beforeReceive ? 0u : 1u));
    }
    {
        Backend backend; const auto config = Config(8); bool nestedRefused = false;
        backend.mutate = [&](const PartyMutation& value) {
            const auto nested = RunPartyAuthorityConnection(*backend.channel,config,&backend);
            nestedRefused = nested.finish == PartyAuthorityConnectionFinish::SessionClosed && nested.received == 0;
            return PartyMutationResult{PartyRpcStatus::Ok,value,Summary()};
        };
        const auto result = Run(fixtures,config,backend,[](NodeChannel& client) {
            Enter(client); CHECK(client.SendFrame(Request(Mutation()))); NoMore(client);
        });
        CHECK(nestedRefused && result.finish == PartyAuthorityConnectionFinish::SessionClosed && result.replies == 1 && backend.mutations == 1);
    }
}
}
int main()
{
    try {
        Fixtures fixtures;
        OrderingRolesAclAndEcho(fixtures); ProviderFaultsAndNoAuthorityCache(fixtures);
        IdentityProtocolLimitsAndDeadline(fixtures); LocalHealthStopAndReentrancy(fixtures);
        std::printf("party_authority_connection_tests: %u checks PASS actual loopback mTLS (injected provider; no durable/production authority adapter)\n",checks.load());
        return 0;
    } catch (const std::exception& error) { std::fprintf(stderr,"party_authority_connection_tests: %s\n",error.what()); return 1; }
}
