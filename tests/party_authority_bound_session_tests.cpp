#include "PartyAuthorityBoundSession.h"
#include <array>
#include <cstdio>
#include <cstdlib>

using namespace mmo::services;
namespace pb=mmo::services::partybound;
namespace {
unsigned checks=0;
void Check(bool value,int line)
{ ++checks; if (!value) { std::fprintf(stderr,"FAIL bound session line %d\n",line); std::exit(1); } }
#define CHECK(x) Check(bool(x),__LINE__)
template<class Fn> bool Throws(Fn fn)
{ try { fn(); } catch (const std::invalid_argument&) { return true; } return false; }
pb::Mutation Mutation() { return {7,{101,11,12,13},14,{party_rpc_core::Op::Invite,102,0,15}}; }
pb::Grant Grant() { return {20,21,{101,22,30,31,32,33},{102,23,40,41,42,43}}; }
std::array<pb::Message,4> Requests()
{ return {Mutation(),pb::GrantRequest{7,101,102},pb::AuthorizeRequest{7,Grant()},pb::PresenceClaim{7,101,11,12}}; }
PartyAuthorityBoundSessionConfig Config(ControlRole role=ControlRole::Map)
{ return {1,2,7,{3,4,role},{true,true,true,true},{}}; }
Frame Raw(uint16_t type,std::vector<uint8_t> bytes)
{ return {type,5,6,3,4,std::move(bytes)}; }
Frame Request(const pb::Message& value) { return Raw(pb::TypeOf(value),pb::Encode(value)); }
Frame Hello(ControlRole role=ControlRole::Map)
{ const ControlMessage message=NodeHello{role}; return Raw(MessageTypeOf(message),EncodeControl(message)); }
Frame Capability(uint64_t world=7,uint16_t min=1,uint16_t max=2)
{ return Raw(206,EncodePartyCapability(PartyCapabilityRequest{world,min,max})); }
void Envelope(const Frame& reply,const Frame& request)
{ CHECK(reply.requestHi==request.requestHi && reply.requestLo==request.requestLo); CHECK(reply.sourceNode==1 && reply.sourceBoot==2); }
PartyCapabilityResult Cap(PartyAuthorityBoundSession& session,const Frame& request)
{
    const auto reply=session.Dispatch(request); CHECK(reply); Envelope(*reply,request);
    PartyCapabilityMessage value; CHECK(DecodePartyCapability(reply->type,reply->payload,value));
    CHECK(reply->type==207); return std::get<PartyCapabilityResult>(value);
}
pb::Message Bound(PartyAuthorityBoundSession& session,const pb::Message& request)
{
    const auto frame=Request(request); const auto reply=session.Dispatch(frame); CHECK(reply); Envelope(*reply,frame);
    CHECK(reply->type==frame.type+1); pb::Message decoded; CHECK(pb::Decode(reply->type,reply->payload,decoded)); return decoded;
}
PartyRpcStatus Status(const pb::Message& value)
{
    if (const auto* v=std::get_if<pb::MutationResult>(&value)) return v->status;
    if (const auto* v=std::get_if<pb::GrantResult>(&value)) return v->status;
    if (const auto* v=std::get_if<pb::AuthorizeResult>(&value)) return v->status;
    return std::get<pb::PresenceResult>(value).status;
}
void Echo(const pb::Message& response,const pb::Message& request)
{
    if (const auto* mutation=std::get_if<pb::Mutation>(&request)) CHECK(pb::SameMutation(std::get<pb::MutationResult>(response).mutation,*mutation));
    else if (const auto* query=std::get_if<pb::GrantRequest>(&request)) CHECK(pb::SameGrantRequest(std::get<pb::GrantResult>(response).query,*query));
    else if (const auto* authorization=std::get_if<pb::AuthorizeRequest>(&request)) CHECK(pb::SameAuthorizeRequest(std::get<pb::AuthorizeResult>(response).authorization,*authorization));
    else CHECK(pb::SamePresenceClaim(std::get<pb::PresenceResult>(response).claim,std::get<pb::PresenceClaim>(request)));
}
void Enter(PartyAuthorityBoundSession& session,ControlRole role=ControlRole::Map)
{
    const auto request=Hello(role); const auto reply=session.Dispatch(request); CHECK(reply); Envelope(*reply,request);
    ControlMessage decoded; CHECK(DecodeControl(reply->type,reply->payload,decoded));
    CHECK(std::get<NodeHelloResult>(decoded).status==WireStatus::Ok); CHECK(session.HelloAccepted());
    CHECK(Cap(session,Capability()).status==PartyRpcStatus::Ok); CHECK(session.SelectedSchema()==2);
}
class Backend : public IPartyAuthorityBoundBackend {
public:
    unsigned calls=0;
    AuthenticatedPeer peer;
    PartyBoundRequestId id;
    std::function<void()> hook;
    std::function<pb::MutationResult(const pb::Mutation&)> mutation;
    std::function<pb::GrantResult(const pb::GrantRequest&)> grant;
    std::function<pb::AuthorizeResult(const pb::AuthorizeRequest&)> authorize;
    std::function<pb::PresenceResult(const pb::PresenceClaim&)> presence;
    void Record(const AuthenticatedPeer& p,const PartyBoundRequestId& correlation)
    { ++calls; peer=p; id=correlation; if (hook) hook(); }
    pb::MutationResult Mutate(const AuthenticatedPeer& p,const PartyBoundRequestId& c,const pb::Mutation& v) override
    { Record(p,c); return mutation ? mutation(v) : pb::MutationResult{PartyRpcStatus::Ok,v,pb::Summary{}}; }
    pb::GrantResult AuthorizeGrant(const AuthenticatedPeer& p,const PartyBoundRequestId& c,const pb::GrantRequest& v) override
    { Record(p,c); return grant ? grant(v) : pb::GrantResult{PartyRpcStatus::Ok,v,pb::DomainResult::Ok,Grant()}; }
    pb::AuthorizeResult AuthorizeDelivery(const AuthenticatedPeer& p,const PartyBoundRequestId& c,const pb::AuthorizeRequest& v) override
    { Record(p,c); return authorize ? authorize(v) : pb::AuthorizeResult{PartyRpcStatus::Ok,v,pb::DomainResult::Ok}; }
    pb::PresenceResult FinalizePresence(const AuthenticatedPeer& p,const PartyBoundRequestId& c,const pb::PresenceClaim& v) override
    { Record(p,c); return presence ? presence(v) : pb::PresenceResult{PartyRpcStatus::Ok,v,pb::PresenceReceipt{pb::DomainResult::Ok,100,false,true}}; }
};
void ConstructorAndProtocol()
{
    Backend backend;
    for (unsigned field=0;field<7;++field) {
        auto c=Config();
        if (field==0) c.localNode=0;
        if (field==1) c.localBoot=0;
        if (field==2) c.peer.node=0;
        if (field==3) c.peer.boot=0;
        if (field==4) c.world=0;
        if (field==5) c.world=UINT64_MAX;
        if (field==6) c.peer.role=ControlRole::Gateway;
        CHECK(Throws([&] { PartyAuthorityBoundSession session(c,&backend); }));
    }
    for (uint16_t type : {uint16_t{0},uint16_t{2},uint16_t{201},uint16_t{203},uint16_t{205},uint16_t{207},uint16_t{209},uint16_t{211},uint16_t{213},uint16_t{215},uint16_t{216},uint16_t{219},uint16_t{65535}}) {
        PartyAuthorityBoundSession session(Config(),&backend); CHECK(!session.Dispatch(Raw(type,{}))); CHECK(session.IsClosed());
        CHECK(!session.HelloAccepted() && session.SelectedSchema()==0); CHECK(!session.Dispatch(Hello()));
    }
    for (unsigned field=0;field<3;++field) {
        PartyAuthorityBoundSession session(Config(),&backend); auto request=Hello();
        if (field==0) request.sourceNode=30;
        if (field==1) request.sourceBoot=40;
        if (field==2) request.requestHi=request.requestLo=0;
        CHECK(!session.Dispatch(request)); CHECK(session.IsClosed());
    }
    { PartyAuthorityBoundSession session(Config(),&backend); auto request=Hello(); request.requestHi=0; CHECK(session.Dispatch(request)); CHECK(session.HelloAccepted()); }
    { PartyAuthorityBoundSession session(Config(),&backend); CHECK(session.Dispatch(Hello(ControlRole::Social))); CHECK(session.IsClosed()); }
    { PartyAuthorityBoundSession session(Config(),&backend); Enter(session); CHECK(!session.Dispatch(Hello())); CHECK(session.IsClosed()); }
    std::vector<Frame> malformed{Hello(),Capability(),Request(Mutation()),Request(pb::GrantRequest{7,101,102}),Request(pb::AuthorizeRequest{7,Grant()}),Request(pb::PresenceClaim{7,101,11,12})};
    for (uint16_t type : {uint16_t{200},uint16_t{202},uint16_t{204}}) malformed.push_back(Raw(type,{}));
    for (auto request : malformed) {
        request.payload.push_back(0); PartyAuthorityBoundSession session(Config(),&backend);
        const auto reply=session.Dispatch(request); CHECK(reply); CHECK(session.IsClosed()); Envelope(*reply,request);
        ControlMessage decoded; CHECK(DecodeControl(reply->type,reply->payload,decoded));
        CHECK(std::get<ControlError>(decoded).status==WireStatus::InvalidInput); CHECK(!session.Dispatch(request));
    }
    CHECK(backend.calls==0);
}
void NegotiationAndGateMatrix()
{
    Backend backend;
    PartyAuthorityBoundSession session(Config(),&backend);
    CHECK(!session.HelloAccepted() && !session.SelectedSchema() && !session.IsClosed());
    CHECK(Cap(session,Capability()).status==PartyRpcStatus::Unauthorized); CHECK(!session.SelectedSchema());
    for (const auto& request : Requests()) { const auto reply=Bound(session,request); CHECK(Status(reply)==PartyRpcStatus::Unauthorized); Echo(reply,request); }
    CHECK(backend.calls==0); Enter(session);
    for (const auto& request : {Capability(8),Capability(7,3,65535),Capability(7,1,1)}) {
        CHECK(Cap(session,request).status==PartyRpcStatus::Unauthorized); CHECK(session.SelectedSchema()==0);
        CHECK(Status(Bound(session,Mutation()))==PartyRpcStatus::Unauthorized); CHECK(backend.calls==0);
        CHECK(Cap(session,Capability(7,2,65535)).selectedSchema==2);
    }
    for (ControlRole role : {ControlRole::Map,ControlRole::Social}) for (unsigned acl=0;acl<16;++acl) {
        Backend b; auto c=Config(role); c.acl={bool(acl&1),bool(acl&2),bool(acl&4),bool(acl&8)};
        unsigned health=0; c.authorityUsable=[&] { ++health; return true; };
        PartyAuthorityBoundSession s(c,&b); Enter(s,role); CHECK(health==1);
        unsigned expected=0;
        const auto requests=Requests();
        for (unsigned which=0;which<requests.size();++which) {
            const bool allowed=(role==ControlRole::Map ? which==0 || which==3 : which==1 || which==2) && (acl&(1U<<which));
            const auto reply=Bound(s,requests[which]); Echo(reply,requests[which]);
            CHECK(Status(reply)==(allowed ? PartyRpcStatus::Ok : PartyRpcStatus::Unauthorized)); if (allowed) ++expected;
        }
        CHECK(b.calls==expected); CHECK(health==1+2*expected);
        for (auto wrong : requests) {
            std::visit([](auto& v) {
                using T=std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T,pb::Mutation> || std::is_same_v<T,pb::GrantRequest> || std::is_same_v<T,pb::AuthorizeRequest> || std::is_same_v<T,pb::PresenceClaim>) v.world=8;
            },wrong);
            CHECK(Status(Bound(s,wrong))==PartyRpcStatus::Unauthorized);
        }
        CHECK(b.calls==expected); CHECK(health==1+2*expected);
    }
}
void HealthProviderAndEcho()
{
    const auto requests=Requests();
    for (unsigned which=0;which<4;++which) {
        const ControlRole role=which==0 || which==3 ? ControlRole::Map : ControlRole::Social;
        Backend backend; bool usable=true; unsigned health=0;
        auto c=Config(role); c.authorityUsable=[&] { ++health; return usable; };
        PartyAuthorityBoundSession s(c,&backend); Enter(s,role);
        CHECK(Status(Bound(s,requests[which]))==PartyRpcStatus::Ok);
        CHECK(Status(Bound(s,requests[which]))==PartyRpcStatus::Ok); CHECK(backend.calls==2); CHECK(health==5);
        CHECK(backend.peer.node==3 && backend.peer.boot==4 && backend.peer.role==role);
        CHECK(backend.id.hi==5 && backend.id.lo==6); // Neither request nor correlation deduped locally.
        usable=false; CHECK(Status(Bound(s,requests[which]))==PartyRpcStatus::Unavailable); CHECK(backend.calls==2);
        CHECK(s.SelectedSchema()==2); CHECK(Cap(s,Capability()).status==PartyRpcStatus::Unavailable); CHECK(s.SelectedSchema()==0);
        usable=true; CHECK(Cap(s,Capability()).selectedSchema==2);
        backend.hook=[&] { usable=false; };
        CHECK(Status(Bound(s,requests[which]))==PartyRpcStatus::Unavailable); CHECK(backend.calls==3);
        auto nullConfig=Config(role); PartyAuthorityBoundSession missing(nullConfig,nullptr); Enter(missing,role);
        CHECK(Status(Bound(missing,requests[which]))==PartyRpcStatus::Unavailable);
        for (unsigned mode=0;mode<3;++mode) {
            Backend bad; auto config=Config(role); PartyAuthorityBoundSession target(config,&bad); Enter(target,role);
            bad.mutation=[&](const pb::Mutation& v) { if (mode==2) throw 1; auto changed=v; if (mode==0) ++changed.who.presenceSeq; return pb::MutationResult{PartyRpcStatus::Ok,changed,mode==1 ? std::optional<pb::Summary>{} : pb::Summary{}}; };
            bad.grant=[&](const pb::GrantRequest& v) { if (mode==2) throw 1; auto changed=v; if (mode==0) ++changed.sender; return pb::GrantResult{PartyRpcStatus::Ok,changed,pb::DomainResult::Ok,mode==1 ? std::optional<pb::Grant>{} : Grant()}; };
            bad.authorize=[&](const pb::AuthorizeRequest& v) { if (mode==2) throw 1; auto changed=v; if (mode==0) ++changed.grant.sender.presenceSeq; return pb::AuthorizeResult{PartyRpcStatus::Ok,changed,mode==1 ? std::optional<pb::DomainResult>{} : pb::DomainResult::Ok}; };
            bad.presence=[&](const pb::PresenceClaim& v) { if (mode==2) throw 1; auto changed=v; if (mode==0) ++changed.sessionGeneration; return pb::PresenceResult{PartyRpcStatus::Ok,changed,mode==1 ? std::optional<pb::PresenceReceipt>{} : pb::PresenceReceipt{pb::DomainResult::Ok,100,true,false}}; };
            const auto reply=Bound(target,requests[which]); CHECK(Status(reply)==PartyRpcStatus::Unavailable); Echo(reply,requests[which]); CHECK(bad.calls==1);
        }
    }
    Backend b; auto c=Config(); c.authorityUsable=[]() -> bool { throw 1; };
    PartyAuthorityBoundSession s(c,&b); CHECK(s.Dispatch(Hello())); CHECK(Cap(s,Capability()).status==PartyRpcStatus::Unavailable); CHECK(b.calls==0);
    c=Config(); bool throwing=false; c.authorityUsable=[&]() -> bool { if (throwing) throw 1; return true; };
    PartyAuthorityBoundSession after(c,&b); Enter(after); throwing=true;
    CHECK(Status(Bound(after,Mutation()))==PartyRpcStatus::Unavailable); CHECK(b.calls==0);
}
void ReentryAndLegacy()
{
    for (unsigned phase=0;phase<5;++phase) {
        Backend b; auto c=Config(); PartyAuthorityBoundSession* owner=nullptr; bool armed=false; unsigned callbacks=0;
        c.authorityUsable=[&] {
            ++callbacks;
            if (armed && ((phase==0 || phase==1) || (phase==3 && callbacks==3))) {
                if (phase==1) CHECK(!owner->Dispatch(Capability())); else owner->Close();
            }
            return true;
        };
        PartyAuthorityBoundSession s(c,&b); owner=&s;
        if (phase==0 || phase==1) { CHECK(s.Dispatch(Hello())); armed=true; CHECK(!s.Dispatch(Capability())); }
        else {
            Enter(s); armed=true;
            if (phase==2) b.hook=[&] { CHECK(!s.Dispatch(Request(Mutation()))); };
            if (phase==4) b.hook=[&] { s.Close(); throw 1; };
            CHECK(!s.Dispatch(Request(Mutation())));
        }
        CHECK(s.IsClosed()); CHECK(!s.HelloAccepted() && s.SelectedSchema()==0); CHECK(!s.Dispatch(Hello()));
    }
    const PartyMutation m{7,9,{101,10,11},{party_rpc_core::Op::Create,0,0,0}};
    const std::array<PartyRpcMessage,3> legacy{m,PartyGrantRequest{7,101,102},PartyAuthorizeRequest{7,{20,21,{101,22,23},{102,24,25}}}};
    for (bool entered : {false,true}) {
        Backend b; unsigned health=0; auto c=Config(); c.authorityUsable=[&] { ++health; return true; };
        PartyAuthorityBoundSession s(c,&b); if (entered) Enter(s);
        for (const auto& value : legacy) {
            const auto request=Raw(PartyRpcTypeOf(value),EncodePartyRpc(value)); const auto reply=s.Dispatch(request); CHECK(reply); Envelope(*reply,request);
            PartyRpcMessage decoded; CHECK(DecodePartyRpc(reply->type,reply->payload,decoded));
            std::visit([&](const auto& v) {
                using T=std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T,PartyMutationResult>) { CHECK(v.status==PartyRpcStatus::Unauthorized && !v.outcome); CHECK(SamePartyMutation(v.mutation,std::get<PartyMutation>(value))); }
                else if constexpr (std::is_same_v<T,PartyGrantResult>) { CHECK(v.status==PartyRpcStatus::Unauthorized && !v.grant); CHECK(SamePartyGrantRequest(v.query,std::get<PartyGrantRequest>(value))); }
                else if constexpr (std::is_same_v<T,PartyAuthorizeResult>) { CHECK(v.status==PartyRpcStatus::Unauthorized && !v.result); CHECK(SamePartyAuthorizeRequest(v.authorization,std::get<PartyAuthorizeRequest>(value))); }
                else CHECK(false);
            },decoded);
        }
        CHECK(b.calls==0); CHECK(health==(entered ? 1U : 0U)); CHECK(!s.IsClosed());
    }
}
} // namespace
int main()
{
    ConstructorAndProtocol(); NegotiationAndGateMatrix(); HealthProviderAndEcho(); ReentryAndLegacy();
    std::printf("party_authority_bound_session_tests: %u checks PASS (injected backend; no production authority adapter)\n",checks);
}
