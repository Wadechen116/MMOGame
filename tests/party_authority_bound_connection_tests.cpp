#include "PartyAuthorityBoundConnection.h"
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
namespace pb = mmo::services::partybound;
namespace {
std::atomic<unsigned> checks{0};
#define CHECK(value) do { ++checks; if (!(value)) throw std::runtime_error(std::string("line ")+std::to_string(__LINE__)+": " #value); } while (false)
PartyAuthorityBoundConnectionConfig Config(uint32_t limit,ControlRole role=ControlRole::Map)
{ return {{1,100,7,{2,200,role},{true,true,true,true},{}},limit,{}}; }
pb::Mutation Mutation() { return {7,{101,77,31,19},41,{party_rpc_core::Op::Create,0,0,0}}; }
pb::Grant Grant() { return {11,12,{101,13,14,15,16,17},{102,23,24,25,26,27}}; }
pb::GrantRequest Query() { return {7,101,102}; }
pb::AuthorizeRequest Authorization() { return {7,Grant()}; }
pb::PresenceClaim Claim() { return {7,101,77,31}; }
pb::Summary Summary() { return {pb::DomainResult::Ok,false,11,12,0,13,true}; }
Frame Hello(ControlRole role=ControlRole::Map)
{ const ControlMessage m=NodeHello{role};return {MessageTypeOf(m),UINT64_C(0xf123456789abcdef),1,2,200,EncodeControl(m)}; }
Frame Request(const pb::Message& v,uint64_t id=3)
{ return {pb::TypeOf(v),UINT64_C(0xf123456789abcdef),id,2,200,pb::Encode(v)}; }
Frame Caps(PartyCapabilityRequest query={7,2,2})
{ return {206,UINT64_C(0xf123456789abcdef),2,2,200,EncodePartyCapability(PartyCapabilityMessage(query))}; }
Frame Legacy()
{ const PartyRpcMessage m=PartyGrantRequest{7,101,102};return {202,UINT64_C(0xf123456789abcdef),7,2,200,EncodePartyRpc(m)}; }
Frame Exchange(NodeChannel& client,const Frame& request)
{
 CHECK(client.SendFrame(request));Frame reply;CHECK(client.ReceiveFrame(reply));
 CHECK(reply.requestHi==request.requestHi&&reply.requestLo==request.requestLo);
 CHECK(reply.sourceNode==1&&reply.sourceBoot==100);return reply;
}
template<class T> T Rpc(NodeChannel& client,const Frame& request)
{ const auto reply=Exchange(client,request);pb::Message decoded;CHECK(pb::Decode(reply.type,reply.payload,decoded)&&std::holds_alternative<T>(decoded));return std::get<T>(decoded); }
PartyCapabilityResult Capability(NodeChannel& client,PartyCapabilityRequest query={7,2,2})
{ const auto reply=Exchange(client,Caps(query));PartyCapabilityMessage decoded;CHECK(reply.type==207&&DecodePartyCapability(reply.type,reply.payload,decoded));return std::get<PartyCapabilityResult>(decoded); }
void Enter(NodeChannel& client,ControlRole role=ControlRole::Map)
{ const auto reply=Exchange(client,Hello(role));ControlMessage decoded;CHECK(reply.type==2&&DecodeControl(reply.type,reply.payload,decoded));CHECK(std::get<NodeHelloResult>(decoded).status==WireStatus::Ok); }
void Select(NodeChannel& client) {CHECK(Capability(client).status==PartyRpcStatus::Ok);}
void NoMore(NodeChannel& client) {Frame reply;CHECK(!client.ReceiveFrame(reply));CHECK(!client.IsOpen());}
// Injected fake provider only: TLS/session behavior, not production DAL admission.
class Backend : public IPartyAuthorityBoundBackend {
public:
 unsigned mutations=0,grants=0,authorizations=0,presences=0;
 std::thread::id expectedOwner; bool ownerMatched=true;NodeChannel* channel=nullptr;
 AuthenticatedPeer peer;PartyBoundRequestId correlation;pb::Mutation lastMutation;
 std::function<pb::MutationResult(const pb::Mutation&)> mutate;
 std::function<pb::GrantResult(const pb::GrantRequest&)> grant;
 std::function<pb::AuthorizeResult(const pb::AuthorizeRequest&)> authorize;
 std::function<pb::PresenceResult(const pb::PresenceClaim&)> presence;
 void Record(const AuthenticatedPeer& p,const PartyBoundRequestId& id)
 {ownerMatched=ownerMatched&&expectedOwner==std::this_thread::get_id();peer=p;correlation=id;}
 pb::MutationResult Mutate(const AuthenticatedPeer& p,const PartyBoundRequestId& id,const pb::Mutation& v) override
 {Record(p,id);++mutations;lastMutation=v;return mutate?mutate(v):pb::MutationResult{PartyRpcStatus::Ok,v,Summary()};}
 pb::GrantResult AuthorizeGrant(const AuthenticatedPeer& p,const PartyBoundRequestId& id,const pb::GrantRequest& v) override
 {Record(p,id);++grants;return grant?grant(v):pb::GrantResult{PartyRpcStatus::Ok,v,pb::DomainResult::Ok,Grant()};}
 pb::AuthorizeResult AuthorizeDelivery(const AuthenticatedPeer& p,const PartyBoundRequestId& id,const pb::AuthorizeRequest& v) override
 {Record(p,id);++authorizations;return authorize?authorize(v):pb::AuthorizeResult{PartyRpcStatus::Ok,v,pb::DomainResult::Ok};}
 pb::PresenceResult FinalizePresence(const AuthenticatedPeer& p,const PartyBoundRequestId& id,const pb::PresenceClaim& v) override
 {Record(p,id);++presences;return presence?presence(v):pb::PresenceResult{PartyRpcStatus::Ok,v,pb::PresenceReceipt{pb::DomainResult::Ok,19,false,false}};}
 unsigned Calls() const {return mutations+grants+authorizations+presences;}
};
template<class Client>
PartyAuthorityBoundConnectionResult Run(Fixtures& fixtures,PartyAuthorityBoundConnectionConfig config,Backend& backend,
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
        const auto result = RunPartyAuthorityBoundConnection(*channel,config,&backend,std::move(prefetched),stopping);
        CHECK(!channel->IsOpen()); backend.channel = nullptr;
        return result;
    });
    auto client = NodeChannel::Connect(fixtures.Tls(2),"127.0.0.1",port); CHECK(client);
    clientWork(*client); client->Close(); const auto result = server.get();
    CHECK(backend.ownerMatched && backend.expectedOwner != std::this_thread::get_id()); return result;
}

void RolesGatesAndFreshCalls(Fixtures& fixtures)
{
 {
  Backend backend;const auto r=Run(fixtures,Config(5),backend,[](NodeChannel& client){
   const auto beforeHello=Capability(client);CHECK(beforeHello.status==PartyRpcStatus::Unauthorized&&beforeHello.selectedSchema==0);
   CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Unauthorized);
   Enter(client);Select(client);CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Ok);NoMore(client);
  });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&r.replies==5&&backend.mutations==1);
 }
 Backend map;
 const auto result=Run(fixtures,Config(8),map,[](NodeChannel& client){
  Enter(client);
  CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Unauthorized);
  Select(client);
  const auto frame=Request(Mutation());
  CHECK(Rpc<pb::MutationResult>(client,frame).status==PartyRpcStatus::Ok);
  const auto receipt=Rpc<pb::PresenceResult>(client,Request(Claim(),4));
  CHECK(receipt.status==PartyRpcStatus::Ok&&receipt.receipt&&receipt.receipt->presenceSeq==19);
  CHECK(Rpc<pb::GrantResult>(client,Request(Query(),5)).status==PartyRpcStatus::Unauthorized);
  CHECK(Rpc<pb::AuthorizeResult>(client,Request(Authorization(),6)).status==PartyRpcStatus::Unauthorized);
  const auto repeat=Rpc<pb::MutationResult>(client,frame);CHECK(repeat.status==PartyRpcStatus::Ok);
  CHECK(pb::SameMutation(repeat.mutation,Mutation()));NoMore(client);
 });
 CHECK(result.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&result.received==8&&result.replies==8);
 CHECK(map.mutations==2&&map.presences==1&&map.grants==0&&map.authorizations==0);
 CHECK(map.peer.node==2&&map.peer.boot==200&&map.peer.role==ControlRole::Map);
 CHECK(map.correlation.hi==UINT64_C(0xf123456789abcdef)&&map.correlation.lo==3);
 CHECK(map.lastMutation.who.leaseEpoch==77&&map.lastMutation.who.sessionGeneration==31&&map.lastMutation.who.presenceSeq==19);
 Backend social;
 const auto queried=Run(fixtures,Config(6,ControlRole::Social),social,[](NodeChannel& client){
  Enter(client,ControlRole::Social);Select(client);
  CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Unauthorized);
  CHECK(Rpc<pb::PresenceResult>(client,Request(Claim())).status==PartyRpcStatus::Unauthorized);
  const auto grant=Rpc<pb::GrantResult>(client,Request(Query()));CHECK(grant.status==PartyRpcStatus::Ok&&grant.result==pb::DomainResult::Ok&&grant.grant);
  CHECK(Rpc<pb::AuthorizeResult>(client,Request(Authorization())).result==pb::DomainResult::Ok);NoMore(client);
 });
 CHECK(queried.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&social.grants==1&&social.authorizations==1&&social.Calls()==2);
 for(const auto role:{ControlRole::Map,ControlRole::Social}){
  Backend denied;auto config=Config(6,role);config.session.acl={};
  const auto r=Run(fixtures,config,denied,[role](NodeChannel& client){
   Enter(client,role);Select(client);
   CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Unauthorized);
   CHECK(Rpc<pb::GrantResult>(client,Request(Query())).status==PartyRpcStatus::Unauthorized);
   CHECK(Rpc<pb::AuthorizeResult>(client,Request(Authorization())).status==PartyRpcStatus::Unauthorized);
   CHECK(Rpc<pb::PresenceResult>(client,Request(Claim())).status==PartyRpcStatus::Unauthorized);NoMore(client);
  });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&denied.Calls()==0);
 }
 for(const auto rejected: {PartyCapabilityRequest{8,2,2},PartyCapabilityRequest{7,3,3}}){
  Backend backend;
  const auto r=Run(fixtures,Config(7),backend,[rejected](NodeChannel& client){
   Enter(client);Select(client);auto wrong=Mutation();wrong.world=8;
   CHECK(Rpc<pb::MutationResult>(client,Request(wrong)).status==PartyRpcStatus::Unauthorized);
   const auto cap=Capability(client,rejected);CHECK(cap.status==PartyRpcStatus::Unauthorized&&cap.selectedSchema==0);
   CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Unauthorized);
   Select(client);CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Ok);NoMore(client);
  });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&backend.mutations==1);
 }
 {
  Backend backend;std::atomic<bool> healthy{true};auto config=Config(7);config.session.authorityUsable=[&]{return healthy.load();};
  const auto r=Run(fixtures,config,backend,[&](NodeChannel& client){
   Enter(client);Select(client);healthy=false;
   CHECK(Capability(client).status==PartyRpcStatus::Unavailable);
   healthy=true;CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Unauthorized);
   Select(client);CHECK(Rpc<pb::MutationResult>(client,Request(Mutation())).status==PartyRpcStatus::Ok);
   // Count one final legacy refusal against the same bounded budget.
   const auto reply=Exchange(client,Legacy());PartyRpcMessage decoded;CHECK(DecodePartyRpc(reply.type,reply.payload,decoded));
   CHECK(std::get<PartyGrantResult>(decoded).status==PartyRpcStatus::Unauthorized);NoMore(client);
  });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&backend.mutations==1);
 }
}
void ProviderFaults(Fixtures& fixtures)
{
 Backend backend;
 backend.mutate=[&](const pb::Mutation& v){
  if(backend.mutations==1)throw std::runtime_error("fake provider unavailable");
  if(backend.mutations==2){auto wrong=v;++wrong.who.presenceSeq;return pb::MutationResult{PartyRpcStatus::Ok,wrong,Summary()};}
  if(backend.mutations==3)return pb::MutationResult{PartyRpcStatus::Unauthorized,v,std::nullopt};
  auto summary=Summary();summary.replayed=backend.mutations==4;
  if(backend.mutations==5)summary.result=pb::DomainResult::LeaseExpired;
  return pb::MutationResult{PartyRpcStatus::Ok,v,summary};
 };
 const auto r=Run(fixtures,Config(7),backend,[](NodeChannel& client){
  Enter(client);Select(client);const auto same=Request(Mutation());
  CHECK(Rpc<pb::MutationResult>(client,same).status==PartyRpcStatus::Unavailable);
  const auto wrong=Rpc<pb::MutationResult>(client,same);CHECK(wrong.status==PartyRpcStatus::Unavailable&&pb::SameMutation(wrong.mutation,Mutation()));
  CHECK(Rpc<pb::MutationResult>(client,same).status==PartyRpcStatus::Unauthorized);
  const auto replay=Rpc<pb::MutationResult>(client,same);CHECK(replay.status==PartyRpcStatus::Ok&&replay.outcome&&replay.outcome->replayed);
  const auto domain=Rpc<pb::MutationResult>(client,same);CHECK(domain.status==PartyRpcStatus::Ok&&domain.outcome&&domain.outcome->result==pb::DomainResult::LeaseExpired);NoMore(client);
 });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&backend.mutations==5);
 {
  Backend b;b.presence=[&](const pb::PresenceClaim& v){return pb::PresenceResult{PartyRpcStatus::Ok,v,pb::PresenceReceipt{pb::DomainResult::Ok,19,true,b.presences==1}};};
  const auto p=Run(fixtures,Config(4),b,[](NodeChannel& client){Enter(client);Select(client);
   CHECK(Rpc<pb::PresenceResult>(client,Request(Claim())).status==PartyRpcStatus::Unavailable);
   const auto replay=Rpc<pb::PresenceResult>(client,Request(Claim()));CHECK(replay.receipt&&replay.receipt->replayed&&!replay.receipt->graceExpiredLeave);NoMore(client);
  });CHECK(p.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&b.presences==2);
 }
 {
  Backend b;b.grant=[&](const pb::GrantRequest& v){auto grant=Grant();if(b.grants==1)++grant.recipient.id;
   return b.grants==1?pb::GrantResult{PartyRpcStatus::Ok,v,pb::DomainResult::Ok,grant}:pb::GrantResult{PartyRpcStatus::Ok,v,pb::DomainResult::RecipientUnbound,std::nullopt};};
  b.authorize=[&](const pb::AuthorizeRequest& v){auto wrong=v;if(b.authorizations==1)++wrong.grant.sender.presenceSeq;return pb::AuthorizeResult{PartyRpcStatus::Ok,wrong,pb::DomainResult::LeaseExpired};};
  const auto p=Run(fixtures,Config(6,ControlRole::Social),b,[](NodeChannel& client){Enter(client,ControlRole::Social);Select(client);
   CHECK(Rpc<pb::GrantResult>(client,Request(Query())).status==PartyRpcStatus::Unavailable);
   const auto refused=Rpc<pb::GrantResult>(client,Request(Query()));CHECK(refused.status==PartyRpcStatus::Ok&&refused.result==pb::DomainResult::RecipientUnbound&&!refused.grant);
   CHECK(Rpc<pb::AuthorizeResult>(client,Request(Authorization())).status==PartyRpcStatus::Unavailable);
   const auto domain=Rpc<pb::AuthorizeResult>(client,Request(Authorization()));CHECK(domain.status==PartyRpcStatus::Ok&&domain.result==pb::DomainResult::LeaseExpired);NoMore(client);
  });CHECK(p.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&b.grants==2&&b.authorizations==2);
 }
}
void ProtocolIdentityAndLimits(Fixtures& fixtures)
{
 for(auto malformed: {Hello(),Caps(),Request(Mutation()),Request(Query()),Request(Authorization()),Request(Claim()),Legacy()}){
  malformed.payload.pop_back();Backend backend;
  const auto r=Run(fixtures,Config(8),backend,[malformed](NodeChannel& client){
   if(malformed.type!=1){Enter(client);Select(client);}
   const auto reply=Exchange(client,malformed);ControlMessage decoded;
   CHECK(reply.type==uint16_t(ControlType::Error)&&DecodeControl(reply.type,reply.payload,decoded));
   CHECK(std::get<ControlError>(decoded).status==WireStatus::InvalidInput);NoMore(client);
  });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::ProtocolError&&backend.Calls()==0);
  CHECK(r.replies==(malformed.type==1?1u:3u));
 }
 for(const uint16_t type:{uint16_t(2),uint16_t(207),uint16_t(209),uint16_t(211),uint16_t(213),uint16_t(215),uint16_t(65535)}){
  Backend backend;const auto r=Run(fixtures,Config(8),backend,[type](NodeChannel& client){Enter(client);Select(client);auto frame=Request(Mutation());frame.type=type;CHECK(client.SendFrame(frame));NoMore(client);});
  CHECK(r.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&r.replies==2&&backend.Calls()==0);
 }
 {
  Backend backend;const auto r=Run(fixtures,Config(8),backend,[](NodeChannel& client){Enter(client);CHECK(client.SendFrame(Hello()));NoMore(client);});
  CHECK(r.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&r.replies==1&&backend.Calls()==0);
 }
 for(unsigned stage=0;stage<3;++stage){
  Backend backend;const auto r=Run(fixtures,Config(5),backend,[stage](NodeChannel& client){
   if(stage>0)Enter(client);
   if(stage>1)Select(client);
   const auto reply=Exchange(client,Legacy());PartyRpcMessage decoded;CHECK(DecodePartyRpc(reply.type,reply.payload,decoded));
   CHECK(std::get<PartyGrantResult>(decoded).status==PartyRpcStatus::Unauthorized);client.Close();
  });CHECK(r.replies==stage+1&&backend.Calls()==0);
 }
 for(unsigned defect=0;defect<3;++defect){
  Backend backend;auto config=Config(8);
  if(defect==0)config.session.peer.node=3;
  if(defect==1)config.session.peer.boot=201;
  const auto r=Run(fixtures,config,backend,[defect](NodeChannel& client){
   if(defect==2){const auto reply=Exchange(client,Hello(ControlRole::Social));ControlMessage decoded;CHECK(DecodeControl(reply.type,reply.payload,decoded));CHECK(std::get<NodeHelloResult>(decoded).status==WireStatus::Unauthorized);}
   else (void)client.SendFrame(Hello());
   NoMore(client);
  });CHECK(r.finish==(defect==2?PartyAuthorityBoundConnectionFinish::SessionClosed:PartyAuthorityBoundConnectionFinish::PeerIdentity));CHECK(backend.Calls()==0);
 }
 // Prefetched frames still come from an actual authenticated TLS ReceiveFrame;
 // corruptions below test the adapter seam, not raw invalid TLS framing.
 for(unsigned defect=0;defect<5;++defect){
  Backend backend;const auto r=Run(fixtures,Config(8),backend,[](NodeChannel& client){CHECK(client.SendFrame(Hello()));NoMore(client);},2500,nullptr,[defect](Frame& f){
   if(defect==0)f.requestHi=f.requestLo=0;
   if(defect==1)f.sourceNode=3;
   if(defect==2)f.sourceBoot=201;
   if(defect==3)f=Caps();
   if(defect==4)f=Request(Mutation());
  });
  const auto expected=defect==0?PartyAuthorityBoundConnectionFinish::SessionClosed:defect<3?PartyAuthorityBoundConnectionFinish::PeerIdentity:PartyAuthorityBoundConnectionFinish::ProtocolError;
  CHECK(r.finish==expected&&r.replies==0&&backend.Calls()==0);
 }
 {
  Backend backend;const auto r=Run(fixtures,Config(1),backend,[](NodeChannel& client){Enter(client);NoMore(client);},2500,nullptr,[](Frame&){});
  CHECK(r.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&r.received==1&&r.dispatched==1&&r.replies==1);
 }
 for(const auto limit:{uint32_t(0),uint32_t(4097)}){
  Backend backend;const auto r=Run(fixtures,Config(limit),backend,[](NodeChannel& client){NoMore(client);});CHECK(r.finish==PartyAuthorityBoundConnectionFinish::InvalidConfig&&r.received==0);
 }
 {
  Backend backend;const auto r=Run(fixtures,Config(4096),backend,[](NodeChannel& client){Enter(client);client.Close();});CHECK(r.finish==PartyAuthorityBoundConnectionFinish::ReceiveFailed&&r.replies==1);
 }
 {
  Backend backend;const auto r=Run(fixtures,Config(8),backend,[](NodeChannel& client){NoMore(client);},250);
  CHECK(r.finish==PartyAuthorityBoundConnectionFinish::ReceiveFailed&&r.channelError==ChannelError::Timeout&&r.received==0&&backend.Calls()==0);
 }
}
void HealthStopAndReentrancy(Fixtures& fixtures)
{
 for(unsigned phase=0;phase<3;++phase){
  Backend backend;std::atomic<bool> healthy{phase!=0};auto config=Config(8);config.authorityUsable=[&]{return healthy.load();};
  if(phase==2)backend.mutate=[&](const pb::Mutation& v){healthy=false;return pb::MutationResult{PartyRpcStatus::Ok,v,Summary()};};
  const auto r=Run(fixtures,config,backend,[&](NodeChannel& client){
   if(phase==0){NoMore(client);return;}
   Enter(client);Select(client);if(phase==1)healthy=false;
   // The peer may correctly close before the phase1 client can send.
   CHECK(client.SendFrame(Request(Mutation()))||phase==1);NoMore(client);
  });CHECK(r.finish==PartyAuthorityBoundConnectionFinish::AuthorityLost&&r.replies==(phase==0?0u:2u));CHECK(backend.mutations==(phase==2?1u:0u));
 }
 {
  Backend backend;auto config=Config(8);config.authorityUsable=[]()->bool{throw 7;};
  const auto r=Run(fixtures,config,backend,[](NodeChannel& client){NoMore(client);});CHECK(r.finish==PartyAuthorityBoundConnectionFinish::AuthorityLost&&r.received==0);
 }
 for(const bool beforeReceive:{false,true}){
  Backend backend;std::atomic<bool> stopping{beforeReceive};backend.mutate=[&](const pb::Mutation& v){stopping=true;return pb::MutationResult{PartyRpcStatus::Ok,v,Summary()};};
  const auto r=Run(fixtures,Config(8),backend,[&](NodeChannel& client){if(!beforeReceive){Enter(client);Select(client);CHECK(client.SendFrame(Request(Mutation())));}NoMore(client);},2500,&stopping);
  CHECK(r.finish==PartyAuthorityBoundConnectionFinish::Stopped&&r.replies==(beforeReceive?0u:2u));CHECK(backend.mutations==(beforeReceive?0u:1u));
 }
 {
  Backend backend;const auto config=Config(8);bool nestedRefused=false;
  backend.mutate=[&](const pb::Mutation& v){const auto nested=RunPartyAuthorityBoundConnection(*backend.channel,config,&backend);nestedRefused=nested.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&nested.received==0;return pb::MutationResult{PartyRpcStatus::Ok,v,Summary()};};
  const auto r=Run(fixtures,config,backend,[](NodeChannel& client){Enter(client);Select(client);CHECK(client.SendFrame(Request(Mutation())));NoMore(client);});
  CHECK(nestedRefused&&r.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&r.replies==2&&backend.mutations==1);
 }
 // Reentry through a health callback is also suppressed before any receive.
 {
  Backend backend;auto config=Config(8);bool nestedRefused=false,once=false;
  config.authorityUsable=[&]{if(!once){once=true;const auto nested=RunPartyAuthorityBoundConnection(*backend.channel,config,&backend);nestedRefused=nested.finish==PartyAuthorityBoundConnectionFinish::SessionClosed;}return true;};
  const auto r=Run(fixtures,config,backend,[](NodeChannel& client){NoMore(client);});CHECK(nestedRefused&&r.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&r.received==0&&backend.Calls()==0);
 }
 // A -> B -> A must find the original owner below the active stack head.
 {
  Backend backend;const auto config=Config(8);bool nestedRefused=false;
  backend.mutate=[&](const pb::Mutation& v){
   NodeListener listener(fixtures.Tls(1,2500));CHECK(listener.Listen());
   const auto port=listener.BoundPort();CHECK(port!=0&&port!=19001);
   auto otherClient=std::async(std::launch::async,[&]{
    auto client=NodeChannel::Connect(fixtures.Tls(2),"127.0.0.1",port);CHECK(client);Enter(*client);NoMore(*client);
   });
   auto channel=listener.Accept();CHECK(channel);Backend otherBackend;auto otherConfig=Config(1);bool once=false;
   otherConfig.authorityUsable=[&]{
    if(!once){once=true;const auto nested=RunPartyAuthorityBoundConnection(*backend.channel,config,&backend);
     nestedRefused=nested.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&nested.received==0;
    }
    return true;
   };
   const auto other=RunPartyAuthorityBoundConnection(*channel,otherConfig,&otherBackend);
   CHECK(other.finish==PartyAuthorityBoundConnectionFinish::RequestLimit&&other.replies==1&&otherBackend.Calls()==0);
   otherClient.get();return pb::MutationResult{PartyRpcStatus::Ok,v,Summary()};
  };
  const auto r=Run(fixtures,config,backend,[](NodeChannel& client){Enter(client);Select(client);CHECK(client.SendFrame(Request(Mutation())));NoMore(client);});
  CHECK(nestedRefused&&r.finish==PartyAuthorityBoundConnectionFinish::SessionClosed&&r.replies==2&&backend.mutations==1);
 }
}
}
int main()
{
 try {Fixtures fixtures;RolesGatesAndFreshCalls(fixtures);ProviderFaults(fixtures);ProtocolIdentityAndLimits(fixtures);HealthStopAndReentrancy(fixtures);
  std::printf("party_authority_bound_connection_tests: %u checks PASS actual loopback mTLS (fake provider; no production DAL authority adapter)\n",checks.load());return 0;
 }catch(const std::exception& e){std::fprintf(stderr,"party_authority_bound_connection_tests: %s\n",e.what());return 1;}
}
