#include "PartyRosterStateV2RegressionAdapter.h"
#include <PartyViewState.h>
#include <cstdio>
#include <stdexcept>
namespace o=mmo::client::roster_v2_regression_fixture;
using o::Receiver; using R=Receiver::Result; using namespace PartyRosterV2;
unsigned checks=0;
void Check(bool ok,const char* why) { ++checks; if(!ok) throw std::runtime_error(why); }
Member Local(uint64_t id,uint32_t alias) { Member m; m.characterRef=id;m.membershipEpoch=10+id;m.presenceSeq=3;m.storedPresence=Presence::Online;m.eligible=true;m.locationState=Location::OnlineLocal;m.nodeRef=8;m.localAlias=alias;m.name="member";return m; }
Member Offline(Member m,bool unbound=false) { m.storedPresence=unbound?Presence::Unbound:Presence::Offline;m.eligible=false;m.locationState=Location::OfflineGrace;m.localAlias=0;m.graceRemainingMs=100;m.nodeRef=unbound?0:m.nodeRef;return m; }
Roster Full(uint64_t serial=1,bool leaderOnline=true) {
 Roster v;v.status=Status::Available;v.viewSerial=serial;v.viewerRef=22;v.partyRef=7;v.generation=9;v.storedLeaderRef=11;
 v.members={Local(22,202),leaderOnline?Local(11,101):Offline(Local(11,101))};return v;
}
Roster Leader(uint64_t serial=1) { auto v=Full(serial);v.storedLeaderRef=22;v.viewerManagement=15;return v; }
Roster Control(Status status,uint64_t serial) { Roster v;v.status=status;v.viewSerial=serial;v.viewerRef=22;return v; }
Receiver Start() { Receiver r;Check(r.Begin(100,22)&&r.Ready(true,2),"setup");return r; }
void Lifecycle() {
 Receiver r;Check(!r.Begin(0)&&r.Failed(),"zero lifecycle");Check(r.Begin(100,22),"begin");
 Check(r.Apply(Full(),99,100)==R::WrongLifecycle&&!r.Failed(),"old socket before ready");
 Check(r.Apply(Full(),100,100)==R::NotReady&&r.Failed(),"data before ready");
 Check(!r.Ready(true,2),"failure cannot negotiate");Check(r.Begin(101,22)&&!r.Ready(false,2),"feature must be paired");
 Check(r.Begin(102,22)&&!r.Ready(true,1),"V1 not new Ready");
 Check(r.Begin(103,22)&&r.Ready(true,2)&&!r.Ready(true,2),"duplicate Ready");
 r=Start();Check(r.Apply(Full(1,false),100,100)==R::Updated,"offline leader accepted");
 Check(r.StoredLeader()==11&&r.Cached().members.front().characterRef==22&&r.Management()==0,"not first online leader");
 r.Begin(101,22);Check(!r.HasCache()&&!r.FindHealth(22)&&r.Serial()==0,"transfer clears state");
 Check(r.Ready(true,2)&&r.Apply(Leader(99),100,101)==R::WrongLifecycle,"old lifecycle cannot grant rights");
 Check(r.Apply(Full(),101,102)==R::Updated,"new lifecycle serial resets");r.Disconnect();Check(!r.HasCache()&&r.Apply(Full(),101,103)==R::WrongLifecycle,"disconnect closes episode");
 r.Begin(102);Check(r.Ready(true,2)&&r.Apply(Full(),102,100)==R::Updated,"legacy omitted-viewer fixture uses authenticated viewer22");auto wrong=Full(2);wrong.viewerRef=11;
 Check(r.Apply(wrong,102,101)==R::Malformed&&r.Failed(),"viewer never rebinds");
 r=Start();Check(r.ApplyBytes(nullptr,50,99,100)==R::WrongLifecycle&&!r.Failed(),"old malformed ignored");
 Check(r.ApplyBytes(nullptr,50,100,100)==R::Malformed&&r.Failed(),"current malformed fails");
}
void SerialQueryClock() {
 auto r=Start();Check(r.Apply(Leader(10),100,1000)==R::Updated&&r.Management()==15,"rights fixture");
 Check(r.BeginQuery(1,1001),"query begin");auto same=Leader(10);same.requestId=1;
 Check(r.Apply(same,100,1002)==R::Stale&&!r.PendingQuery()&&r.Management()==15,"same body reply ignores requestid");
 auto conflict=Leader(10);conflict.members[0].name="changed";
 Check(r.Apply(conflict,100,1003)==R::Malformed&&!r.Management()&&r.HasCache(),"same serial changed contents");
 r=Start();r.Apply(Leader(),100,1000);Check(r.BeginQuery(1,2000),"query setup");auto reply=Leader(2);reply.requestId=2;
 Check(r.Apply(reply,100,2001)==R::UnmatchedReply&&r.Serial()==1&&r.PendingQuery()==1,"wrong request cannot advance serial");
 reply.requestId=1;Check(r.Apply(reply,100,6999)==R::Updated&&!r.PendingQuery(),"deadline minus one");
 Check(r.BeginQuery(2,7000),"second query");reply=Leader(3);reply.requestId=2;
 Check(r.Apply(reply,100,12000)==R::UnmatchedReply&&!r.Usable()&&r.HasCache(),"receipt deadline equality");
 Check(r.BeginQuery(3,12001)&&r.CancelQuery(3)&&!r.BeginQuery(3,12002),"cancel cannot reuse id");
 reply.requestId=3;Check(r.Apply(reply,100,12003)==R::UnmatchedReply&&!r.Usable(),"canceled late reply");
 auto push=Leader(4);Check(r.Apply(push,100,12004)==R::Updated&&r.Management()==15,"fresh push recovers");
 r.Tick(12003);Check(!r.Usable()&&!r.Management(),"rollback without pending query fails freshness");
 Check(r.Apply(push,100,12004)==R::Stale&&!r.Usable(),"same serial does not undo clock stale");
 push.viewSerial=5;Check(r.Apply(push,100,12005)==R::Updated&&r.Usable(),"fresh snapshot clock anchor");
 Check(!r.BeginQuery(4,UINT64_MAX-4999)&&r.Failed(),"query deadline overflow");
 r=Start();Check(r.BeginQuery(UINT32_MAX,0)&&r.CancelQuery(UINT32_MAX)&&!r.BeginQuery(1,1),"request counter no wrap");
 Check(r.Apply(Full(UINT64_MAX),100,2)==R::Updated&&r.Apply(Full(1),100,3)==R::Stale,"view serial no wrap");
 r=Start();r.Apply(Leader(),100,10);Check(r.BeginQuery(1,11),"push with pending");
 Check(r.Apply(Control(Status::Unavailable,3),100,12)==R::Updated&&r.HasCache()&&!r.Management()&&r.PendingQuery()==1,"unavailable empty body preserves gray cache");
 auto old=Leader(2);old.requestId=1;Check(r.Apply(old,100,13)==R::Stale&&!r.PendingQuery()&&!r.Usable(),"stale matching response completes only query");
 Check(r.Apply(Control(Status::NoParty,4),100,14)==R::Updated&&r.KnownNoParty()&&!r.HasCache()&&!r.StoredLeader(),"authoritative no party clears");
}
void PresenceAndManagement() {
 // All four same-epoch transitions from Local, bound grace, Unbound grace;
 // a new sequence permits reactivation; equal sequence only deactivation.
 for(int from=0;from<3;++from) for(int to=0;to<3;++to) for(bool bump:{false,true}) {
  auto r=Start();auto first=Full();first.members[1]=from==0?Local(11,101):Offline(Local(11,101),from==2);
  Check(r.Apply(first,100,0)==R::Updated,"transition setup");auto next=first;next.viewSerial=2;
  next.members[1]=to==0?Local(11,101):Offline(Local(11,101),to==2);if(bump)++next.members[1].presenceSeq;
  const bool allowed=bump||to>=from;
  Check(r.Apply(next,100,1)==(allowed?R::Updated:R::Malformed),"deactivation transition matrix");
 }
 auto r=Start();auto v=Leader();r.Apply(v,100,0);Check(r.TargetAllowed(2,11)&&!r.TargetAllowed(2,22)&&!r.TargetAllowed(3,11),"target bit/self guards");
 v.viewSerial=2;v.members[1].eligible=false;Check(r.Apply(v,100,1)==R::Updated&&!r.TargetAllowed(2,11),"alias is not target eligibility");
 v.viewSerial=3;v.members[0].eligible=false;v.viewerManagement=0;Check(r.Apply(v,100,2)==R::Updated&&!r.Management(),"viewer alias is not management");
 v=Leader(4);v.pendingElection=true;v.viewerManagement=0;Check(r.Apply(v,100,3)==R::Updated&&!r.Management()&&r.StoredLeader()==22,"pending retains stored identity");
 for(int kind=0;kind<3;++kind) {
  r=Start();v=Full();r.Apply(v,100,0);v.viewSerial=2;
  if(kind==0)--v.members[1].presenceSeq;else if(kind==1)++v.members[1].localAlias;else ++v.members[1].nodeRef;
  Check(r.Apply(v,100,1)==R::Malformed,"regression or same sequence new binding refused");
 }
 r=Start();v=Full();r.Apply(v,100,0);v.viewSerial=2;++v.members[1].localAlias;++v.members[1].presenceSeq;
 Check(r.Apply(v,100,1)==R::Updated,"new presence binding");
 v.viewSerial=3;v.members[1].membershipEpoch=1;v.members[1].presenceSeq=1;v.members[1].localAlias=303;
 Check(r.Apply(v,100,2)==R::Updated,"new opaque membership epoch permits new sequence");
 r=Start();v=Full(1,false);r.Apply(v,100,1000);
 Check(r.GraceRemaining(11,1099)==1&&!r.NeedsGraceSync(1099),"grace boundary minus one");
 Check(r.GraceRemaining(11,1100)==0&&r.NeedsGraceSync(1100)&&r.StoredLeader()==11&&r.Cached().members.size()==2,"grace expiry no local election or removal");
 r.Tick(999);Check(!r.Usable()&&r.StoredLeader()==11,"rollback gray badge only");
}
void Vitals() {
 auto r=Start();auto v=Leader();r.Apply(v,100,100);
 o::Samples h;h.partyRef=7;h.generation=9;h.viewSerial=1;h.serial=1;h.members={{11,21,3,50,100}};
 Check(r.ApplySamples(h,100,101)==R::Updated&&r.FindHealth(11)->hp==50,"bound health");
 Check(r.BeginQuery(1,102),"health query fixture");h.serial=2;h.members[0].hp=60;
 Check(r.ApplySamples(h,99,103)==R::WrongLifecycle&&r.FindHealth(11)->hp==50,"old health no mutation");
 Check(r.ApplySamples(h,100,103)==R::Updated&&r.PendingQuery()==1,"health cannot complete roster query");
 ++h.members[0].presenceSeq;h.serial=3;Check(r.ApplySamples(h,100,104)==R::Stale&&r.FindHealth(11)->hp==60,"wrong presence health atomic");--h.members[0].presenceSeq;
 v.viewSerial=2;v.members[1]=Offline(v.members[1]);Check(r.Apply(v,100,105)==R::Updated&&!r.FindHealth(11),"offline clears real time sample");
 h.viewSerial=2;Check(r.ApplySamples(h,100,106)==R::Stale&&!r.FindHealth(11),"offline cannot retag health");
 v.viewSerial=3;v.members[1]=Local(11,101);++v.members[1].presenceSeq;r.Apply(v,100,107);
 h.viewSerial=3;h.members[0].presenceSeq=4;h.serial=1;Check(r.ApplySamples(h,100,108)==R::Updated,"new view health serial reset");
 h.serial=2;h.members.clear();Check(r.ApplySamples(h,100,109)==R::Updated&&!r.FindHealth(11),"full sample omission clears");
 h.serial=3;h.members={{11,21,4,-1,100}};Check(r.ApplySamples(h,100,110)==R::Malformed&&r.Failed()&&!r.PendingQuery(),"invalid health fails connection");
 r=Start();r.Apply(Leader(),100,100);h.members={{11,21,3,50,100}};h.viewSerial=1;h.serial=1;r.ApplySamples(h,100,101);
 r.Apply(Control(Status::Unavailable,2),100,102);Check(!r.FindHealth(11),"unavailable clears health");
 r.Begin(101,22);r.Ready(true,2);r.Apply(Leader(),101,103);Check(!r.FindHealth(11),"health integrated lifecycle reset");
}
void WireAndSamplesBoundaries() {
 std::vector<uint8_t> bytes;auto v=Full(2,false);Check(Encode(v,bytes),"integration encode");
 for(std::size_t n=0;n<bytes.size();++n) {
  auto r=Start();r.Apply(Leader(),100,100);
  Check(r.ApplyBytes(bytes.data(),n,100,101)==R::Malformed&&r.Failed()&&r.HasCache()&&r.Cached().viewSerial==1&&!r.Management(),"truncated current packet fails atomically");
 }
 auto r=Start();Check(r.ApplyBytes(bytes.data(),bytes.size(),100,100)==R::Updated&&r.StoredLeader()==11,"actual codec full body receive");
 bytes.push_back(0);Check(r.ApplyBytes(bytes.data(),bytes.size(),100,101)==R::Malformed&&r.Cached().viewSerial==2,"trailing packet not partial commit");
 for(unsigned mask=0;mask<16;++mask) {
  r=Start();auto leader=Leader();leader.viewerManagement=uint8_t(mask);Check(r.Apply(leader,100,100)==R::Updated&&r.Management()==mask,"all management subsets");
  Check(r.TargetAllowed(Kick,11)==bool(mask&Kick)&&r.TargetAllowed(Delegate,11)==bool(mask&Delegate)&&!r.TargetAllowed(Invite,11)&&!r.TargetAllowed(Loot,11),"only target-bearing bits admit local target");
 }
 for(int kind=0;kind<9;++kind) {
  r=Start();r.Apply(Leader(),100,100);o::Samples h;h.partyRef=7;h.generation=9;h.viewSerial=1;h.serial=1;h.members={{11,21,3,50,100}};
  switch(kind) {case 0:h.partyRef=0;break;case 1:h.generation=0;break;case 2:h.viewSerial=0;break;case 3:h.serial=0;break;case 4:h.members[0].maxHp=0;break;case 5:h.members[0].hp=101;break;case 6:h.members[0].membershipEpoch=0;break;case 7:h.members[0].presenceSeq=0;break;case 8:h.members.push_back(h.members[0]);break;}
  Check(r.ApplySamples(h,100,101)==R::Malformed&&r.Failed()&&!r.FindHealth(11),"invalid samples fail closed");
 }
}
void AcrossGeneration() {
 for(int kind=0;kind<3;++kind) {
  auto r=Start();auto v=Leader();Check(r.Apply(v,100,100)==R::Updated,"GEN setup");++v.generation;++v.viewSerial;
  if(kind==0)--v.members[1].presenceSeq;else if(kind==1)++v.members[1].localAlias;else ++v.members[1].nodeRef;
  Check(r.Apply(v,100,101)==R::Malformed&&!r.Management(),"GEN cannot launder seq regression or equal-seq new binding");
 }
 auto r=Start();auto v=Leader();r.Apply(v,100,100);o::Samples h;h.partyRef=7;h.generation=9;h.viewSerial=1;h.serial=1;h.members={{11,21,3,50,100}};
 Check(r.ApplySamples(h,100,101)==R::Updated&&r.FindHealth(11),"GEN health setup");
 ++v.generation;++v.viewSerial;v.members[1]=Offline(v.members[1]);
 Check(r.Apply(v,100,102)==R::Updated&&!r.FindHealth(11)&&r.Management()==15,"GEN same-seq legal deactivation accepted and HP cleared");
 ++v.generation;++v.viewSerial;v.members[1]=Offline(v.members[1],true);
 Check(r.Apply(v,100,103)==R::Updated,"GEN offline to Unbound deactivation");
 ++v.generation;++v.viewSerial;v.members[1]=Local(11,303);
 Check(r.Apply(v,100,104)==R::Malformed,"GEN same-seq reactivation rejected");
 r=Start();v=Leader();r.Apply(v,100,100);++v.generation;++v.viewSerial;v.members[1]=Offline(v.members[1]);r.Apply(v,100,101);
 ++v.generation;++v.viewSerial;v.members[1]=Local(11,303);++v.members[1].presenceSeq;
 Check(r.Apply(v,100,102)==R::Updated&&r.TargetAllowed(Kick,11),"GEN larger-seq local return accepted");
 // Generation itself is opaque; viewSerial orders snapshots, not generation.
 ++v.viewSerial;v.generation=1;v.members[1].name="renamed";
 Check(r.Apply(v,100,103)==R::Updated,"GEN numeric decrease is not independently ordered");
 ++v.viewSerial;v.generation=UINT64_MAX;v.members[1].eligible=false;
 Check(r.Apply(v,100,104)==R::Updated&&!r.TargetAllowed(Kick,11),"GEN full-width and eligibility changes");
 // Changing membership epoch or party scope follows producer identity rules.
 ++v.viewSerial;v.members[1].membershipEpoch=1;v.members[1].presenceSeq=1;v.members[1].localAlias=404;
 Check(r.Apply(v,100,105)==R::Updated,"GEN new epoch allows reset under producer uniqueness contract");
 ++v.viewSerial;++v.partyRef;v.members[1].presenceSeq=1;v.members[1].localAlias=505;
 Check(r.Apply(v,100,106)==R::Updated,"GEN new party has independent membership scope");
}
void V1Limits() {
 PartyViewRules::View v;v.status=PartyViewRules::Status::Available;v.serial=1;v.viewer=22;v.party=7;v.generation=9;v.effectiveLeader=22;
 v.members={{22,32,3,PartyViewRules::Presence::Online,true,8,202,0,"member"},{11,21,3,PartyViewRules::Presence::Offline,false,8,0,100,"leader"}};
 Check(PartyViewRules::Valid(v),"V1 comparison fixture");mmo::client::partyview::Receiver r;r.Begin(100,22);r.AcceptCapabilities(1);r.Apply(v,100,100);
 v.serial=2;v.members[0].presenceSeq=2;Check(r.Apply(v,100,101)==mmo::client::partyview::Receiver::Applied::Updated,"V1 has no temporal seq validation");
 r.Expire(99);Check(r.UsableRoster(),"V1 clock only expires pending query");
 v.members[0]=v.members[1];v.members[1]={22,32,3,PartyViewRules::Presence::Online,true,8,202,0,"member"};v.effectiveLeader=0;
 Check(!PartyViewRules::Valid(v),"V1 refuses stable offline head");
}
int main() { try { Lifecycle();SerialQueryClock();PresenceAndManagement();Vitals();WireAndSamplesBoundaries();AcrossGeneration();V1Limits();std::printf("PartyRosterStateV2 frozen oracle trace: %u checks PASS\n",checks);return 0; }catch(const std::exception& e){std::fprintf(stderr,"FAIL %s after %u checks\n",e.what(),checks);return 1;} }
