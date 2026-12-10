#include "PartyAuthoritySession.h"
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace mmo::services;
namespace pa = mmo::core::partyauth;
namespace {
unsigned checks = 0;
#define CHECK(value) do { ++checks; if (!(value)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #value); } while (false)

PartyAuthoritySessionConfig Config(ControlRole role = ControlRole::Map)
{ return {1,100,7,{2,200,role},{true,true,true},{}}; }
PartyMutation Mutation()
{
    PartyMutation value; value.world = 7; value.actorLeaseEpoch = UINT64_C(0xf000000000000077);
    value.request = {101,UINT64_C(0xe000000000000031),UINT64_C(0xd000000000000041)};
    value.body = {pa::Op::Create,0,0,0}; return value;
}
PartyGrantRequest Query() { return {7,101,102}; }
pa::Grant Grant()
{ return {11,19,{101,UINT64_C(0xf000000000000009),UINT64_C(0xe000000000000031)},{102,10,32}}; }
PartyAuthorizeRequest Authorization() { return {7,Grant()}; }
PartyMutationSummary Summary()
{
    PartyMutationSummary value; value.party = 11; value.generation = 19; value.epoch = 9;
    value.invitationsChanged = true; return value;
}
Frame Hello(ControlRole role = ControlRole::Map)
{
    const ControlMessage value = NodeHello{role};
    return {MessageTypeOf(value),UINT64_C(0xf123456789abcdef),1,2,200,EncodeControl(value)};
}
Frame Request(const PartyRpcMessage& value,uint64_t number = 2)
{ return {PartyRpcTypeOf(value),UINT64_C(0xf123456789abcdef),number,2,200,EncodePartyRpc(value)}; }
void Envelope(const Frame& reply,const Frame& request)
{
    CHECK(reply.requestHi == request.requestHi && reply.requestLo == request.requestLo);
    CHECK(reply.sourceNode == 1 && reply.sourceBoot == 100);
}
template<class T> T Rpc(const std::optional<Frame>& reply,const Frame& request)
{
    CHECK(reply); Envelope(*reply,request); PartyRpcMessage decoded;
    CHECK(DecodePartyRpc(reply->type,reply->payload,decoded)); CHECK(std::holds_alternative<T>(decoded));
    return std::get<T>(decoded);
}
template<class T> T Control(const std::optional<Frame>& reply,const Frame& request)
{
    CHECK(reply); Envelope(*reply,request); ControlMessage decoded;
    CHECK(DecodeControl(reply->type,reply->payload,decoded)); CHECK(std::holds_alternative<T>(decoded));
    return std::get<T>(decoded);
}
void Enter(PartyAuthoritySession& session,ControlRole role = ControlRole::Map)
{
    const auto hello = Hello(role);
    CHECK(Control<NodeHelloResult>(session.Dispatch(hello),hello).status == WireStatus::Ok);
    CHECK(session.HelloAccepted() && !session.IsClosed());
}
class Backend : public IPartyAuthorityBackend {
public:
    unsigned mutations = 0,grants = 0,authorizations = 0;
    AuthenticatedPeer peer;
    PartyAuthorityRequestId correlation;
    PartyMutation lastMutation;
    std::function<PartyMutationResult(const PartyMutation&)> mutation;
    std::function<PartyGrantResult(const PartyGrantRequest&)> grant;
    std::function<PartyAuthorizeResult(const PartyAuthorizeRequest&)> authorize;
    PartyMutationResult Mutate(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id,const PartyMutation& value) override
    {
        ++mutations; peer = p; correlation = id; lastMutation = value;
        return mutation ? mutation(value) : PartyMutationResult{PartyRpcStatus::Ok,value,Summary()};
    }
    PartyGrantResult CurrentGrant(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id,const PartyGrantRequest& value) override
    {
        ++grants; peer = p; correlation = id;
        auto candidate = Grant(); candidate.sender.id = value.sender; candidate.recipient.id = value.recipient;
        return grant ? grant(value) : PartyGrantResult{PartyRpcStatus::Ok,value,candidate};
    }
    PartyAuthorizeResult AuthorizeDelivery(const AuthenticatedPeer& p,const PartyAuthorityRequestId& id,const PartyAuthorizeRequest& value) override
    {
        ++authorizations; peer = p; correlation = id;
        return authorize ? authorize(value) : PartyAuthorizeResult{PartyRpcStatus::Ok,value,
            value.grant.party ? pa::Result::Ok : pa::Result::NoSuchParty};
    }
};
void ConfigurationAndProtocolIdentity()
{
    for (unsigned bad = 0; bad < 9; ++bad) {
        auto config = Config();
        if (bad == 0) config.localNode = 0;
        if (bad == 1) config.localBoot = 0;
        if (bad == 2) config.peer.node = 0;
        if (bad == 3) config.peer.boot = 0;
        if (bad == 4) config.world = 0;
        if (bad == 5) config.world = UINT64_MAX;
        if (bad == 6) config.peer.role = ControlRole::Registry;
        if (bad == 7) config.peer.role = ControlRole::Gateway;
        if (bad == 8) config.peer.role = ControlRole(255);
        bool threw = false;
        try { PartyAuthoritySession session(config,nullptr); } catch (const std::invalid_argument&) { threw = true; }
        CHECK(threw);
    }
    for (unsigned bad = 0; bad < 5; ++bad) {
        Backend backend; PartyAuthoritySession session(Config(),&backend); Enter(session);
        auto frame = Request(Mutation());
        if (bad == 0) frame.sourceNode = 0;
        if (bad == 1) frame.sourceNode = 3;
        if (bad == 2) frame.sourceBoot = 0;
        if (bad == 3) frame.sourceBoot = 201;
        if (bad == 4) frame.requestHi = frame.requestLo = 0;
        CHECK(!session.Dispatch(frame)); CHECK(session.IsClosed() && !session.HelloAccepted());
        CHECK(!session.Dispatch(Hello())); CHECK(backend.mutations == 0);
    }
    for (const auto role : {ControlRole::Map,ControlRole::Social}) {
        for (const auto claimed : {ControlRole::Registry,ControlRole::Gateway,ControlRole::Map,ControlRole::Social}) {
            if (claimed == role) continue;
            Backend backend; PartyAuthoritySession session(Config(role),&backend); Enter(session,role);
            const auto hello = Hello(claimed);
            CHECK(Control<NodeHelloResult>(session.Dispatch(hello),hello).status == WireStatus::Unauthorized);
            CHECK(session.IsClosed() && !session.HelloAccepted());
        }
    }
    for (const auto type : {uint16_t(0),uint16_t(201),uint16_t(203),uint16_t(205),uint16_t(65535),uint16_t(999)}) {
        Backend backend; PartyAuthoritySession session(Config(),&backend); Enter(session);
        auto frame = Request(Mutation()); frame.type = type;
        CHECK(!session.Dispatch(frame) && session.IsClosed()); CHECK(backend.mutations == 0);
    }
}
void RolesAclsHelloWorldAndNoCache()
{
    for (const auto role : {ControlRole::Map,ControlRole::Social}) {
        for (unsigned mask = 0; mask < 8; ++mask) {
            Backend backend; auto config = Config(role);
            config.acl = {bool(mask&1),bool(mask&2),bool(mask&4)};
            PartyAuthoritySession session(config,&backend);
            const auto mutation = Request(Mutation()),query = Request(Query(),3),authorization = Request(Authorization(),4);
            CHECK(Rpc<PartyMutationResult>(session.Dispatch(mutation),mutation).status == PartyRpcStatus::Unauthorized);
            CHECK(Rpc<PartyGrantResult>(session.Dispatch(query),query).status == PartyRpcStatus::Unauthorized);
            CHECK(Rpc<PartyAuthorizeResult>(session.Dispatch(authorization),authorization).status == PartyRpcStatus::Unauthorized);
            CHECK(!backend.mutations && !backend.grants && !backend.authorizations);
            Enter(session,role);
            const bool mutate = role == ControlRole::Map && (mask&1);
            const bool grant = role == ControlRole::Social && (mask&2);
            const bool authorize = role == ControlRole::Social && (mask&4);
            CHECK(Rpc<PartyMutationResult>(session.Dispatch(mutation),mutation).status == (mutate ? PartyRpcStatus::Ok : PartyRpcStatus::Unauthorized));
            CHECK(Rpc<PartyGrantResult>(session.Dispatch(query),query).status == (grant ? PartyRpcStatus::Ok : PartyRpcStatus::Unauthorized));
            CHECK(Rpc<PartyAuthorizeResult>(session.Dispatch(authorization),authorization).status == (authorize ? PartyRpcStatus::Ok : PartyRpcStatus::Unauthorized));
            CHECK(backend.mutations == unsigned(mutate) && backend.grants == unsigned(grant) && backend.authorizations == unsigned(authorize));
            CHECK(!session.IsClosed());
        }
    }
    for (const auto role : {ControlRole::Map,ControlRole::Social}) {
        Backend backend; PartyAuthoritySession session(Config(role),&backend); Enter(session,role);
        auto mutation = Mutation(); mutation.world = 8; const auto m = Request(mutation);
        auto query = Query(); query.world = 8; const auto q = Request(query);
        auto authorization = Authorization(); authorization.world = 8; const auto a = Request(authorization);
        CHECK(Rpc<PartyMutationResult>(session.Dispatch(m),m).status == PartyRpcStatus::Unauthorized);
        CHECK(Rpc<PartyGrantResult>(session.Dispatch(q),q).status == PartyRpcStatus::Unauthorized);
        CHECK(Rpc<PartyAuthorizeResult>(session.Dispatch(a),a).status == PartyRpcStatus::Unauthorized);
        CHECK(!backend.mutations && !backend.grants && !backend.authorizations);
    }
    {
        Backend backend;
        backend.mutation = [&](const PartyMutation& value) {
            if (backend.mutations == 2) return PartyMutationResult{PartyRpcStatus::Unauthorized,value,std::nullopt};
            auto summary = Summary(); summary.replayed = backend.mutations == 3;
            return PartyMutationResult{PartyRpcStatus::Ok,value,summary};
        };
        PartyAuthoritySession session(Config(),&backend); Enter(session);
        const auto request = Request(Mutation());
        CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Ok);
        CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unauthorized);
        const auto replay = Rpc<PartyMutationResult>(session.Dispatch(request),request);
        CHECK(replay.status == PartyRpcStatus::Ok && replay.outcome && replay.outcome->replayed);
        CHECK(backend.mutations == 3 && SamePartyMutation(backend.lastMutation,Mutation()));
        CHECK(backend.lastMutation.actorLeaseEpoch != backend.lastMutation.request.sessionGeneration);
        CHECK(backend.correlation.hi == request.requestHi && backend.correlation.lo == request.requestLo);
        CHECK(backend.correlation.lo != backend.lastMutation.request.requestId);
        CHECK(backend.peer.node == 2 && backend.peer.boot == 200 && backend.peer.role == ControlRole::Map);
    }
}
void MalformedBodiesAndUntrustedProviderReplies()
{
    const PartyRpcMessage operations[] = {Mutation(),Query(),Authorization()};
    for (const auto& operation : operations) {
        Backend backend; PartyAuthoritySession session(Config(),&backend); Enter(session);
        auto request = Request(operation); request.payload.pop_back();
        CHECK(Control<ControlError>(session.Dispatch(request),request).status == WireStatus::InvalidInput);
        CHECK(!backend.mutations && !backend.grants && !backend.authorizations);
    }
    {
        PartyAuthoritySession session(Config(),nullptr); auto hello = Hello(); hello.payload.clear();
        CHECK(Control<ControlError>(session.Dispatch(hello),hello).status == WireStatus::InvalidInput);
        CHECK(!session.HelloAccepted());
        auto request = Request(Mutation()); request.payload.resize(1025);
        CHECK(Control<ControlError>(session.Dispatch(request),request).status == WireStatus::InvalidInput);
    }
    for (unsigned defect = 0; defect < 10; ++defect) {
        Backend backend;
        backend.mutation = [defect](const PartyMutation& value) {
            PartyMutationResult result{PartyRpcStatus::Ok,value,Summary()};
            if (defect == 0) ++result.mutation.actorLeaseEpoch;
            if (defect == 1) ++result.mutation.world;
            if (defect == 2) ++result.mutation.request.actor;
            if (defect == 3) ++result.mutation.request.sessionGeneration;
            if (defect == 4) ++result.mutation.request.requestId;
            if (defect == 5) ++result.mutation.body.expectedGeneration;
            if (defect == 6) result.outcome.reset();
            if (defect == 7) result.outcome->result = pa::Result(255);
            if (defect == 8) result.outcome->party = -1;
            if (defect == 9) result.status = PartyRpcStatus::Unauthorized; // forbidden attached payload
            return result;
        };
        PartyAuthoritySession session(Config(),&backend); Enter(session); const auto request = Request(Mutation());
        const auto reply = Rpc<PartyMutationResult>(session.Dispatch(request),request);
        CHECK(reply.status == PartyRpcStatus::Unavailable && !reply.outcome && SamePartyMutation(reply.mutation,Mutation()));
        CHECK(!session.IsClosed() && backend.mutations == 1);
    }
    for (unsigned defect = 0; defect < 4; ++defect) {
        Backend backend;
        backend.grant = [defect](const PartyGrantRequest& value) {
            PartyGrantResult result{PartyRpcStatus::Ok,value,Grant()};
            if (defect == 0) ++result.query.recipient;
            if (defect == 1) ++result.grant->sender.id;
            if (defect == 2) result.status = PartyRpcStatus(255);
            if (defect == 3) result.grant.reset();
            return result;
        };
        PartyAuthoritySession session(Config(ControlRole::Social),&backend); Enter(session,ControlRole::Social);
        const auto request = Request(Query()); const auto reply = Rpc<PartyGrantResult>(session.Dispatch(request),request);
        CHECK(reply.status == PartyRpcStatus::Unavailable && !reply.grant && SamePartyGrantRequest(reply.query,Query()));
    }
    for (unsigned defect = 0; defect < 4; ++defect) {
        Backend backend;
        backend.authorize = [defect](const PartyAuthorizeRequest& value) {
            PartyAuthorizeResult result{PartyRpcStatus::Ok,value,pa::Result::Ok};
            if (defect == 0) ++result.authorization.grant.recipient.membershipEpoch;
            if (defect == 1) ++result.authorization.world;
            if (defect == 2) result.result = pa::Result(255);
            if (defect == 3) result.result.reset();
            return result;
        };
        PartyAuthoritySession session(Config(ControlRole::Social),&backend); Enter(session,ControlRole::Social);
        const auto request = Request(Authorization()); const auto reply = Rpc<PartyAuthorizeResult>(session.Dispatch(request),request);
        CHECK(reply.status == PartyRpcStatus::Unavailable && !reply.result && SamePartyAuthorizeRequest(reply.authorization,Authorization()));
    }
}
void ProviderHealthExceptionsAndReentrancy()
{
    for (const auto role : {ControlRole::Map,ControlRole::Social}) {
        PartyAuthoritySession session(Config(role),nullptr); Enter(session,role);
        if (role == ControlRole::Map) {
            const auto request = Request(Mutation()); CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable);
        } else {
            const auto query = Request(Query()),authorization = Request(Authorization());
            CHECK(Rpc<PartyGrantResult>(session.Dispatch(query),query).status == PartyRpcStatus::Unavailable);
            CHECK(Rpc<PartyAuthorizeResult>(session.Dispatch(authorization),authorization).status == PartyRpcStatus::Unavailable);
        }
    }
    {
        Backend backend; auto config = Config(); bool healthy = false;
        config.authorityUsable = [&] { return healthy; };
        PartyAuthoritySession session(config,&backend); Enter(session); const auto request = Request(Mutation());
        CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable);
        CHECK(backend.mutations == 0); healthy = true;
        backend.mutation = [&](const PartyMutation& value) { healthy = false; return PartyMutationResult{PartyRpcStatus::Ok,value,Summary()}; };
        CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable);
        CHECK(backend.mutations == 1 && !session.IsClosed());
    }
    {
        Backend backend; auto config = Config(); config.authorityUsable = []() -> bool { throw 7; };
        PartyAuthoritySession session(config,&backend); Enter(session); const auto request = Request(Mutation());
        CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable);
        CHECK(backend.mutations == 0);
    }
    for (unsigned operation = 0; operation < 3; ++operation) {
        Backend backend;
        backend.mutation = [](const PartyMutation&) -> PartyMutationResult { throw 7; };
        backend.grant = [](const PartyGrantRequest&) -> PartyGrantResult { throw std::runtime_error("fixture unavailable"); };
        backend.authorize = [](const PartyAuthorizeRequest&) -> PartyAuthorizeResult { throw 7; };
        const auto role = operation == 0 ? ControlRole::Map : ControlRole::Social;
        PartyAuthoritySession session(Config(role),&backend); Enter(session,role);
        if (operation == 0) { const auto request = Request(Mutation()); CHECK(Rpc<PartyMutationResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable); }
        if (operation == 1) { const auto request = Request(Query()); CHECK(Rpc<PartyGrantResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable); }
        if (operation == 2) { const auto request = Request(Authorization()); CHECK(Rpc<PartyAuthorizeResult>(session.Dispatch(request),request).status == PartyRpcStatus::Unavailable); }
        CHECK(!session.IsClosed());
    }
    {
        Backend backend; PartyAuthoritySession session(Config(),&backend); Enter(session);
        backend.mutation = [&](const PartyMutation& value) { CHECK(!session.Dispatch(Hello())); return PartyMutationResult{PartyRpcStatus::Ok,value,Summary()}; };
        CHECK(!session.Dispatch(Request(Mutation()))); CHECK(session.IsClosed() && backend.mutations == 1);
    }
    {
        Backend backend; PartyAuthoritySession* active = nullptr; auto config = Config();
        config.authorityUsable = [&] { CHECK(active); CHECK(!active->Dispatch(Hello())); return true; };
        PartyAuthoritySession session(config,&backend); active = &session; Enter(session);
        CHECK(!session.Dispatch(Request(Mutation()))); CHECK(session.IsClosed() && backend.mutations == 0);
    }
    {
        Backend backend;
        backend.grant = [](const PartyGrantRequest& value) {
            return PartyGrantResult{PartyRpcStatus::Ok,value,pa::Grant{0,0,{value.sender,0,0},{value.recipient,0,0}}};
        };
        PartyAuthoritySession session(Config(ControlRole::Social),&backend); Enter(session,ControlRole::Social);
        const auto query = Request(Query()); const auto candidate = Rpc<PartyGrantResult>(session.Dispatch(query),query);
        CHECK(candidate.status == PartyRpcStatus::Ok && candidate.grant && candidate.grant->party == 0);
        const PartyAuthorizeRequest value{7,*candidate.grant}; const auto request = Request(value);
        CHECK(Rpc<PartyAuthorizeResult>(session.Dispatch(request),request).result == pa::Result::NoSuchParty);
    }
}
}
int main()
{
    try {
        ConfigurationAndProtocolIdentity(); RolesAclsHelloWorldAndNoCache();
        MalformedBodiesAndUntrustedProviderReplies(); ProviderHealthExceptionsAndReentrancy();
        std::printf("party_authority_session_tests: %u checks PASS (injected provider; no Store authorization integration)\n",checks);
        return 0;
    } catch (const std::exception& error) { std::fprintf(stderr,"party_authority_session_tests: %s\n",error.what()); return 1; }
}
