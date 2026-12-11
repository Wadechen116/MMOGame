#include "PartyAuthorityBoundClient.h"
#include "PartyAuthorityBoundConnection.h"
#include "SocialTlsFixture.h"
#include <atomic>
#include <cstdio>
#include <future>
#include <stdexcept>

using namespace mmo::services;
namespace pb=mmo::services::partybound;
namespace {
std::atomic<unsigned> checks{0};
#define CHECK(x) do { ++checks; if (!(x)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #x); } while(false)
using Error=PartyBoundClientError;
pb::Mutation Mutation() { return {7,{101,77,31,19},41,{party_rpc_core::Op::Create,0,0,0}}; }
pb::Grant Grant() { return {11,12,{101,13,14,15,16,17},{102,23,24,25,26,27}}; }
pb::PresenceClaim Claim() { return {7,101,77,31}; }
PartyAuthorityBoundClientConfig Config(ControlRole role=ControlRole::Map)
{ return {2,200,7,role,1,100,64,{9,1},{}}; }
class Backend : public IPartyAuthorityBoundBackend {
public:
    unsigned calls=0;
    NodeChannel* channel=nullptr;
    std::function<void()> hook;
    PartyRpcStatus status=PartyRpcStatus::Ok;
    std::vector<PartyBoundRequestId> correlations;
    std::vector<pb::Mutation> mutations;
    void Record(const AuthenticatedPeer& peer,const PartyBoundRequestId& id)
    { CHECK(peer.node==2 && peer.boot==200); ++calls; correlations.push_back(id); if (hook) hook(); }
    pb::MutationResult Mutate(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::Mutation& v) override
    { Record(peer,id); mutations.push_back(v); return {status,v,status==PartyRpcStatus::Ok ? std::optional<pb::Summary>{pb::Summary{}} : std::nullopt}; }
    pb::GrantResult AuthorizeGrant(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::GrantRequest& v) override
    { Record(peer,id); return {status,v,status==PartyRpcStatus::Ok ? std::optional<pb::DomainResult>{pb::DomainResult::Ok} : std::nullopt,status==PartyRpcStatus::Ok ? std::optional<pb::Grant>{Grant()} : std::nullopt}; }
    pb::AuthorizeResult AuthorizeDelivery(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::AuthorizeRequest& v) override
    { Record(peer,id); return {status,v,status==PartyRpcStatus::Ok ? std::optional<pb::DomainResult>{pb::DomainResult::Ok} : std::nullopt}; }
    pb::PresenceResult FinalizePresence(const AuthenticatedPeer& peer,const PartyBoundRequestId& id,const pb::PresenceClaim& v) override
    { Record(peer,id); return {status,v,status==PartyRpcStatus::Ok ? std::optional<pb::PresenceReceipt>{pb::PresenceReceipt{pb::DomainResult::Ok,19,true,false}} : std::nullopt}; }
};
template<class Fn> void Run(mmo_test::social_tls::Fixtures& fixtures,Backend& backend,PartyAuthorityBoundClientConfig config,Fn work)
{
    NodeListener listener(fixtures.Tls(1,1500)); CHECK(listener.Listen()); const auto port=listener.BoundPort(); CHECK(port && port!=19001);
    auto server=std::async(std::launch::async,[&] {
        auto channel=listener.Accept(); CHECK(channel); backend.channel=channel.get();
        const PartyAuthorityBoundConnectionConfig connection{{1,100,7,{2,200,config.ownRole},{true,true,true,true},{}},64,{}};
        const auto result=RunPartyAuthorityBoundConnection(*channel,connection,&backend); CHECK(!channel->IsOpen()); backend.channel=nullptr; return result;
    });
    auto channel=NodeChannel::Connect(fixtures.Tls(2,1500),"127.0.0.1",port); CHECK(channel);
    { PartyAuthorityBoundClient client(config,*channel); work(client); }
    CHECK(!channel->IsOpen()); const auto result=server.get(); CHECK(result.finish!=PartyAuthorityBoundConnectionFinish::InvalidConfig);
}
template<class T> void KnownNotSent(const PartyBoundClientReply<T>& reply,Error expected)
{ CHECK(reply.clientError==expected && !reply.response && !reply.unconfirmedWrite); }
void Select(PartyAuthorityBoundClient& client)
{ const auto reply=client.Negotiate(); CHECK(reply.clientError==Error::None && reply.response && reply.response->status==PartyRpcStatus::Ok && !reply.unconfirmedWrite); CHECK(client.HelloAccepted() && client.SelectedSchema()==2); }
void HappyAndPreflight(mmo_test::social_tls::Fixtures& fixtures)
{
    Backend map;
    Run(fixtures,map,Config(),[&](PartyAuthorityBoundClient& client) {
        KnownNotSent(client.Mutate(Mutation()),Error::NotNegotiated); CHECK(client.RequestsUsed()==0);
        auto invalid=Mutation(); invalid.who.presenceSeq=0; KnownNotSent(client.Mutate(invalid),Error::InvalidInput);
        invalid=Mutation(); invalid.world=8; KnownNotSent(client.Mutate(invalid),Error::WrongWorld);
        KnownNotSent(client.Negotiate({8,2,2}),Error::WrongWorld); KnownNotSent(client.Negotiate({7,0,2}),Error::InvalidInput);
        CHECK(client.RequestsUsed()==0); Select(client); CHECK(client.RequestsUsed()==2);
        KnownNotSent(client.AuthorizeGrant({7,101,102}),Error::WrongRole);
        KnownNotSent(client.AuthorizeDelivery({7,Grant()}),Error::WrongRole); CHECK(client.RequestsUsed()==2);
        const auto first=client.Mutate(Mutation()); CHECK(first.clientError==Error::None && first.response && !first.unconfirmedWrite);
        CHECK(pb::SameMutation(first.response->mutation,Mutation()));
        const auto repeated=client.Mutate(Mutation()); CHECK(repeated.clientError==Error::None && !repeated.unconfirmedWrite);
        const auto receipt=client.FinalizePresence(Claim()); CHECK(receipt.clientError==Error::None && receipt.response && receipt.response->receipt->replayed && !receipt.unconfirmedWrite);
        const auto refusal=client.Negotiate({7,3,3}); CHECK(refusal.clientError==Error::None && refusal.response->status==PartyRpcStatus::Unauthorized && client.SelectedSchema()==0);
        KnownNotSent(client.Mutate(Mutation()),Error::NotNegotiated); Select(client);
        CHECK(client.RequestsUsed()==7); // Two initial frames, three ops, refusal, capability only.
    });
    CHECK(map.calls==3 && map.mutations.size()==2);
    CHECK(map.mutations[0].requestId==map.mutations[1].requestId && map.mutations[0].who.leaseEpoch==77 && map.mutations[0].who.sessionGeneration==31 && map.mutations[0].who.presenceSeq==19);
    CHECK(map.correlations[0].lo==3 && map.correlations[1].lo==4 && map.correlations[2].lo==5);
    Backend social;
    Run(fixtures,social,Config(ControlRole::Social),[](PartyAuthorityBoundClient& client) {
        Select(client); KnownNotSent(client.Mutate(Mutation()),Error::WrongRole); KnownNotSent(client.FinalizePresence(Claim()),Error::WrongRole);
        const auto grant=client.AuthorizeGrant({7,101,102}); CHECK(grant.clientError==Error::None && grant.response->grant && !grant.unconfirmedWrite);
        const auto result=client.AuthorizeDelivery({7,*grant.response->grant}); CHECK(result.clientError==Error::None && result.response->result==pb::DomainResult::Ok && !result.unconfirmedWrite);
    }); CHECK(social.calls==2);
}
void BudgetCorrelationAndConfig(mmo_test::social_tls::Fixtures& fixtures)
{
    for (uint32_t budget : {uint32_t{1},uint32_t{2}}) {
        Backend b; auto c=Config(); c.maxRequests=budget;
        Run(fixtures,b,c,[&](PartyAuthorityBoundClient& client) {
            if (budget==1) KnownNotSent(client.Negotiate(),Error::RequestLimit);
            else { Select(client); KnownNotSent(client.Mutate(Mutation()),Error::RequestLimit); }
            CHECK(client.IsClosed() && !client.HelloAccepted() && !client.SelectedSchema() && client.RequestsUsed()==budget);
        }); CHECK(b.calls==0);
    }
    for (unsigned last=0;last<3;++last) {
        Backend b; auto c=Config(); c.firstCorrelation={UINT64_MAX,UINT64_MAX-last};
        Run(fixtures,b,c,[&](PartyAuthorityBoundClient& client) {
            if (last==0) KnownNotSent(client.Negotiate(),Error::CorrelationExhausted);
            else {
                Select(client);
                if (last==2) { const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::None && !reply.unconfirmedWrite); }
                KnownNotSent(client.Mutate(Mutation()),Error::CorrelationExhausted);
            }
            CHECK(client.IsClosed() && client.RequestsUsed()==last+1);
        }); CHECK(b.calls==(last==2 ? 1U : 0U));
        if (last==2) CHECK(b.correlations[0].hi==UINT64_MAX && b.correlations[0].lo==UINT64_MAX);
    }
    {
        Backend b; auto c=Config(); c.firstCorrelation={4,UINT64_MAX}; c.maxRequests=4096;
        Run(fixtures,b,c,[](PartyAuthorityBoundClient& client) { Select(client); const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::None); });
        CHECK(b.calls==1 && b.correlations[0].hi==5 && b.correlations[0].lo==1);
    }
    {
        Backend b; auto c=Config(); c.localNode=3; // Config is syntactically valid but not this TLS channel's identity.
        Run(fixtures,b,c,[](PartyAuthorityBoundClient& client) { KnownNotSent(client.Negotiate(),Error::PeerIdentity); CHECK(client.IsClosed()); });
        CHECK(b.calls==0);
    }
    // Invalid construction does not write or take over the connected channel.
    NodeListener listener(fixtures.Tls(1,1500)); CHECK(listener.Listen());
    auto server=std::async(std::launch::async,[&] { auto channel=listener.Accept(); CHECK(channel); Frame frame; CHECK(!channel->ReceiveFrame(frame)); });
    auto channel=NodeChannel::Connect(fixtures.Tls(2,1500),"127.0.0.1",listener.BoundPort()); CHECK(channel);
    for (unsigned field=0;field<10;++field) {
        auto c=Config();
        if(field==0)c.localNode=0;
        if(field==1)c.localBoot=0;
        if(field==2)c.peerNode=0;
        if(field==3)c.peerBoot=0;
        if(field==4)c.world=0;
        if(field==5)c.world=UINT64_MAX;
        if(field==6)c.ownRole=ControlRole::Gateway;
        if(field==7)c.maxRequests=0;
        if(field==8)c.maxRequests=4097;
        if(field==9)c.firstCorrelation={0,0};
        bool threw=false; try { PartyAuthorityBoundClient invalid(c,*channel); } catch(const std::invalid_argument&) { threw=true; }
        CHECK(threw && channel->IsOpen());
    }
    channel->Close(); server.get();
}
void UnknownWritesHealthAndReentry(mmo_test::social_tls::Fixtures& fixtures)
{
    {
        Backend b; b.status=PartyRpcStatus::Unavailable; b.hook=[&] { if (b.calls==2) b.status=PartyRpcStatus::Ok; };
        Run(fixtures,b,Config(),[](PartyAuthorityBoundClient& client) {
            Select(client); const auto old=client.Mutate(Mutation()); CHECK(old.unconfirmedWrite && old.response);
            auto different=Mutation(); ++different.requestId; const auto next=client.Mutate(different);
            CHECK(next.clientError==Error::None && !next.unconfirmedWrite && old.unconfirmedWrite);
        }); CHECK(b.calls==2 && b.mutations[0].requestId==41 && b.mutations[1].requestId==42);
    }
    for (bool presence : {false,true}) for (PartyRpcStatus status : {PartyRpcStatus::Unavailable,PartyRpcStatus::Unauthorized}) {
        Backend b; b.status=status;
        Run(fixtures,b,Config(),[&](PartyAuthorityBoundClient& client) {
            Select(client);
            if (presence) { const auto reply=client.FinalizePresence(Claim()); CHECK(reply.clientError==Error::None && reply.response->status==status && reply.unconfirmedWrite==(status==PartyRpcStatus::Unavailable)); }
            else { const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::None && reply.response->status==status && reply.unconfirmedWrite==(status==PartyRpcStatus::Unavailable)); }
        }); CHECK(b.calls==1);
    }
    Backend query; query.status=PartyRpcStatus::Unavailable;
    Run(fixtures,query,Config(ControlRole::Social),[](PartyAuthorityBoundClient& client) { Select(client); const auto reply=client.AuthorizeGrant({7,101,102}); CHECK(reply.clientError==Error::None && reply.response->status==PartyRpcStatus::Unavailable && !reply.unconfirmedWrite); });
    for (bool presence : {false,true}) {
        Backend b; b.hook=[&] { b.channel->Close(); };
        Run(fixtures,b,Config(),[&](PartyAuthorityBoundClient& client) {
            Select(client);
            if (presence) { const auto reply=client.FinalizePresence(Claim()); CHECK(reply.clientError==Error::Transport && reply.unconfirmedWrite && !reply.response); }
            else { const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::Transport && reply.unconfirmedWrite && !reply.response); }
            CHECK(client.IsClosed() && !client.SelectedSchema()); KnownNotSent(client.Mutate(Mutation()),Error::Transport);
        }); CHECK(b.calls==1); // Provider invoked once; no client resend on loss.
    }
    {
        Backend b; std::atomic<bool> healthy{true}; auto c=Config(); c.authorityUsable=[&] { return healthy.load(); };
        b.hook=[&] { healthy=false; };
        Run(fixtures,b,c,[](PartyAuthorityBoundClient& client) { Select(client); const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::AuthorityLost && reply.unconfirmedWrite && !reply.response && client.IsClosed()); }); CHECK(b.calls==1);
    }
    for (unsigned phase=0;phase<3;++phase) {
        Backend b; auto c=Config(); PartyAuthorityBoundClient* owner=nullptr; bool armed=false;
        c.authorityUsable=[&]() -> bool {
            if (armed && (phase!=2 || owner->RequestsUsed()>=3)) {
                if (phase==0) throw 1;
                const auto inner=owner->Negotiate(); CHECK(inner.clientError==Error::Reentrant && !inner.unconfirmedWrite);
            }
            return true;
        };
        Run(fixtures,b,c,[&](PartyAuthorityBoundClient& client) {
            owner=&client;
            if (phase==2) Select(client);
            armed=true;
            if (phase==2) { const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::Reentrant && reply.unconfirmedWrite); }
            else { const auto reply=client.Negotiate(); CHECK(reply.clientError==(phase==0 ? Error::AuthorityLost : Error::Reentrant) && !reply.unconfirmedWrite); }
            CHECK(client.IsClosed() && !client.HelloAccepted() && !client.SelectedSchema());
        }); CHECK(b.calls<2);
    }
}
// A separate scripted peer tests malformed wire responses. It uses an actual
// authenticated channel, not a production listener or a durable authority.
void MaliciousReplies(mmo_test::social_tls::Fixtures& fixtures)
{
    for (unsigned defect=0;defect<7;++defect) {
        NodeListener listener(fixtures.Tls(1,1500)); CHECK(listener.Listen()); const auto port=listener.BoundPort(); CHECK(port!=19001);
        auto server=std::async(std::launch::async,[&] {
            auto channel=listener.Accept(); CHECK(channel);
            for (unsigned stage=0;stage<3;++stage) {
                Frame request; CHECK(channel->ReceiveFrame(request)); Frame reply{static_cast<uint16_t>(request.type+1),request.requestHi,request.requestLo,1,100,{}};
                if(stage==0) reply.payload=EncodeControl(NodeHelloResult{WireStatus::Ok});
                else if(stage==1) {
                    PartyCapabilityMessage decoded; CHECK(DecodePartyCapability(request.type,request.payload,decoded)); auto cap=std::get<PartyCapabilityRequest>(decoded);
                    if(defect==6) ++cap.maxSchema;
                    reply.payload=EncodePartyCapability(PartyCapabilityResult{cap,PartyRpcStatus::Ok,2});
                } else {
                    pb::Message decoded; CHECK(pb::Decode(request.type,request.payload,decoded)); auto mutation=std::get<pb::Mutation>(decoded);
                    if(defect==0) ++mutation.who.presenceSeq;
                    reply.payload=pb::Encode(pb::MutationResult{PartyRpcStatus::Ok,mutation,pb::Summary{}});
                    if(defect==1) ++reply.requestLo;
                    if(defect==2) ++reply.requestHi; // Zero correlation is rejected earlier by NodeChannel.
                    if(defect==3) reply.type=211;
                    if(defect==4) reply.payload.push_back(0);
                }
                CHECK(channel->SendFrame(reply));
                if ((defect==5 && stage==0) || (defect==6 && stage==1) || stage==2) break;
            }
            Frame extra; CHECK(!channel->ReceiveFrame(extra));
        });
        auto channel=NodeChannel::Connect(fixtures.Tls(2,1500),"127.0.0.1",port); CHECK(channel);
        auto c=Config(); if(defect==5) c.peerBoot=101;
        {
            PartyAuthorityBoundClient client(c,*channel);
            if(defect==5 || defect==6) { const auto reply=client.Negotiate(); CHECK(reply.clientError==(defect==5 ? Error::PeerIdentity : Error::Protocol) && !reply.response && !reply.unconfirmedWrite); }
            else { Select(client); const auto reply=client.Mutate(Mutation()); CHECK(reply.clientError==Error::Protocol && !reply.response && reply.unconfirmedWrite); }
            CHECK(client.IsClosed() && !client.SelectedSchema() && !client.HelloAccepted());
        }
        server.get();
    }
}
}
int main()
{
    try {
        mmo_test::social_tls::Fixtures fixtures;
        HappyAndPreflight(fixtures); BudgetCorrelationAndConfig(fixtures); UnknownWritesHealthAndReentry(fixtures); MaliciousReplies(fixtures);
        std::printf("party_authority_bound_client_tests: %u checks PASS actual loopback mTLS (fake backend; no durable DAL authority)\n",checks.load());
    } catch(const std::exception& error) { std::fprintf(stderr,"bound client test: %s\n",error.what()); return 1; }
}
