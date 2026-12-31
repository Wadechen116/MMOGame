#include "PartyRosterStateV2.h"
#include "reference/RosterReceiverOracleV2.h"
#include <cstdio>
#include <stdexcept>
#include <type_traits>

using State=mmo::client::PartyRosterStateV2;
using Result=State::Result;
using namespace PartyRosterV2;
namespace ref=r57::receiver_oracle_v2;
static_assert(std::is_trivially_copyable<State>::value,"state retains only bounded value storage");
static_assert(sizeof(State)<=4096,"bounded receiver footprint");
unsigned checks=0;
void Check(bool value,const char* label){++checks;if(!value)throw std::runtime_error(label);}
State::Context Context(std::uint64_t episode=100){return {episode,1,7,22};}
Member Local(std::uint64_t id,std::uint32_t alias){Member m;m.characterRef=id;m.membershipEpoch=id+10;m.presenceSeq=3;m.storedPresence=Presence::Online;m.locationState=Location::OnlineLocal;m.eligible=true;m.nodeRef=8;m.localAlias=alias;m.name="member";return m;}
Member Offline(Member m){m.storedPresence=Presence::Offline;m.locationState=Location::OfflineGrace;m.eligible=false;m.localAlias=0;m.graceRemainingMs=100;return m;}
Roster Full(std::uint64_t serial=1){Roster r;r.status=Status::Available;r.viewSerial=serial;r.viewerRef=22;r.partyRef=7;r.generation=9;r.storedLeaderRef=22;r.viewerManagement=15;r.members={Local(22,202),Local(11,101)};return r;}
Roster Control(Status status,std::uint64_t serial){Roster r;r.status=status;r.viewSerial=serial;r.viewerRef=22;return r;}
State Start(){State s;Check(s.Bind(Context())&&s.Ready(Context(),true,Version),"paired ready fixture");return s;}
void BindingAndRecovery(){
    State s;Check(!s.CanQuery()&&!s.Usable(),"unbound recovery disabled");
    for(unsigned field=0;field<4;++field){auto c=Context();if(field==0)c.connectionGeneration=0;if(field==1)c.worldGeneration=0;if(field==2)c.worldRef=0;if(field==3)c.viewerRef=0;State v;Check(!v.Bind(c)&&v.Failed(),"all context fields required");}
    auto big=Context();big.viewerRef=std::uint64_t(1)<<63;Check(!s.Bind(big),"viewer63bit domain");
    Check(s.Bind(Context())&&!s.CanQuery(),"bound beforeReady no query");
    Check(!s.Ready(Context(99),true,2)&&!s.Failed(),"wrong Ready lifecycle no mutation");
    Check(!s.Ready(Context(),true,4)&&s.Failed(),"codec2 distinct from profile4");
    Check(s.Bind(Context())&&s.Failed()&&!s.Ready(Context(),true,2),"same binding cannot revive failure");
    auto c=Context(101);Check(s.Bind(c)&&s.Ready(c,true,2)&&s.CanQuery(),"new caller episode recovery");
    Check(s.Apply(Control(Status::Unavailable,1),c,100)==Result::Updated&&s.CanQuery()&&!s.Management(),"Unavailable can Sync without rights");
    Check(s.BeginQuery(10,101)&&!s.CanQuery(),"single pending disables duplicate Sync");
    Check(s.Bind(c)&&s.PendingQuery()==10&&!s.CanQuery(),"idempotent Bind retains pending");
    Check(s.CancelQuery(10)&&s.CanQuery()&&!s.BeginQuery(10,102),"canceled ID spent");
    Check(s.Apply(Control(Status::NoParty,2),c,103)==Result::Updated&&s.KnownNoParty()&&s.CanQuery(),"NoParty recovery query independent from roster");
    Check(s.BeginQuery(UINT32_MAX,104)&&s.CancelQuery(UINT32_MAX)&&!s.CanQuery(),"query ID exhaustion no wrap");
    Check(s.Bind(c)&&!s.CanQuery()&&!s.BeginQuery(1,105),"idempotent Bind cannot reset exhausted IDs");
    s.Unbind();Check(!s.HasCache()&&!s.CanQuery()&&!s.Bind(c),"Unbind rejects immediate episode reuse");
    c.worldGeneration++;Check(s.Bind(c)&&s.Ready(c,true,2)&&s.CanQuery(),"new world episode starts query counter");
    Check(s.Apply(Full(),c,200)==Result::Updated,"fresh available");
    for(unsigned field=0;field<4;++field){auto wrong=c;if(field==0)wrong.connectionGeneration++;if(field==1)wrong.worldGeneration++;if(field==2)wrong.worldRef++;if(field==3)wrong.viewerRef++;
        Check(s.ApplyBytes(nullptr,50,wrong,201)==Result::WrongLifecycle&&s.Management()==15,"wrong full context cannot poison current state");}
    Check(s.ApplyBytes(nullptr,50,c,202)==Result::Malformed&&s.HasCache()&&!s.CanQuery()&&!s.Management(),"malformed freezes receiver, preserves gray cache");
}
void WatermarksAndSnapshots(){
    auto s=Start();auto view=Full();Check(s.Apply(view,Context(),1000)==Result::Updated,"available serial1");
    Check(s.Cached().count==2&&s.FindMember(22)->Name()=="member","fixed member count/name");
    Check(s.Apply(Control(Status::Unavailable,9),Context(),1001)==Result::Updated,"Unavailable accepted");
    Check(s.LastAcceptedSerial()==9&&s.Cached().viewSerial==1&&s.StoredLeader()==22&&!s.Usable(),"accepted serial distinct gray cache serial");
    Check(s.BeginQuery(1,1002),"Unavailable Sync allowed");view.viewSerial=8;view.requestId=1;
    Check(s.Apply(view,Context(),1003)==Result::Stale&&!s.PendingQuery()&&!s.Usable(),"stale matched response completes only query");
    view.viewSerial=10;view.requestId=0;Check(s.Apply(view,Context(),1004)==Result::Updated&&s.Usable(),"new push restores freshness");
    State copy=s;s.BeginQuery(2,1005);Check(copy.PendingQuery()==0&&copy.Management()==15,"value copies independent bounded state");
    s.Tick(6005);Check(!s.Usable()&&s.CanQuery()&&s.Cached().viewSerial==10,"deadline equality gray recovery");
    Check(s.Apply(view,Context(),6006)==Result::Stale&&!s.Usable(),"duplicate cannot restore timeout rights");
    view.viewSerial=11;Check(s.Apply(view,Context(),6007)==Result::Updated,"fresh serial after timeout");
    s.Tick(6006);Check(!s.Management()&&s.CanQuery(),"clock rollback no rights but fresh query recovery");
    view.viewSerial=12;view.members[1].name=std::string(31,'n');Check(s.Apply(view,Context(),6008)==Result::Updated&&s.FindMember(11)->Name().size()==31,"maximum UTF8 name bound");
    for(unsigned i=2;i<7;++i)view.members.push_back(Local(100+i,300+i));
    view.viewSerial++;
    Check(s.Apply(view,Context(),6009)==Result::Updated&&s.Cached().count==7,"seven row state capacity");
    view.members.push_back(Local(999,999));view.viewSerial++;
    Check(s.Apply(view,Context(),6010)==Result::Malformed&&s.Cached().count==7&&!s.Management(),"eighth row cannot commit partial cache");
}
void StoredLeaderAndVitals(){
    auto s=Start();auto v=Full();v.storedLeaderRef=11;v.viewerManagement=0;v.members[1]=Offline(v.members[1]);
    Check(s.Apply(v,Context(),100)==Result::Updated&&s.StoredLeader()==11&&s.Cached().members[0].characterRef==22,"offline stored leader not first-online viewer");
    s.Tick(200);Check(s.NeedsGraceSync(200)&&s.GraceRemaining(11,200)==0&&s.Cached().count==2&&s.StoredLeader()==11&&!s.Management(),"grace expiry never removes or elects");
    v.viewSerial=2;v.storedLeaderRef=22;v.viewerManagement=15;v.members[1]=Local(11,303);v.members[1].presenceSeq=4;
    Check(s.Apply(v,Context(),201)==Result::Updated&&s.TargetAllowed(Kick,11),"authoritative changed leader/new binding");
    State::VitalsBatch batch;batch.partyRef=7;batch.generation=9;batch.viewSerial=2;batch.serial=1;batch.count=1;batch.members[0]={11,21,4,50,100};
    Check(s.ApplyVitals(batch,Context(),202)==Result::Updated&&s.FindVitals(11)->hp==50,"typed vitals bind tuple");
    auto wrong=batch;wrong.serial=2;wrong.members[0].presenceSeq=3;
    Check(s.ApplyVitals(wrong,Context(),203)==Result::Stale&&s.FindVitals(11)->hp==50,"stale vitals no partial mutation");
    v.viewSerial=3;v.generation=1;
    Check(s.Apply(v,Context(),204)==Result::Updated&&!s.FindVitals(11),"opaque GEN decrease accepts and clears vitals");
    batch.generation=1;batch.viewSerial=3;batch.serial=1;Check(s.ApplyVitals(batch,Context(),205)==Result::Updated,"new view vitals serial reset");
    batch.serial=2;batch.count=0;Check(s.ApplyVitals(batch,Context(),206)==Result::Updated&&!s.FindVitals(11),"empty full vitals batch clears omission");
    batch.count=8;Check(s.ApplyVitals(batch,Context(),207)==Result::Malformed&&!s.CanQuery(),"overcapacity logical batch failclosed");
}
std::uint32_t randomState=0x571234ab;
std::uint32_t Random(){randomState=randomState*1664525u+1013904223u;return randomState;}
void DifferentialOracle(){
    for(unsigned seed=1;seed<=16;++seed){randomState=seed;State s;ref::Receiver o;std::uint64_t life=100,now=0,serial=0;std::uint32_t query=0;
        const auto begin=[&]{auto c=Context(life);Check(s.Bind(c)&&s.Ready(c,true,2)&&o.Begin(life,22)&&o.Ready(true,2),"differential bind");};begin();
        for(unsigned step=0;step<1000;++step){now+=Random()%50;const auto event=Random()%9;auto v=Full(++serial);auto c=Context(life);
            if(event==0)v.members[1]=Offline(v.members[1]);
            if(event==1)v=Control(Status::Unavailable,serial);
            if(event==2)v=Control(Status::NoParty,serial);
            if(event<=2||event==7||event==8){if(event==7)v.viewSerial=1;if(event==8){c.connectionGeneration--;}
                const auto a=s.Apply(v,c,now);const auto b=o.Apply(v,c.connectionGeneration,now);Check(int(a)==int(b),"differential roster outcome");}
            else if(event==3){++query;Check(s.BeginQuery(query,now)==o.BeginQuery(query,now),"differential query outcome");}
            else if(event==4){Check(s.CancelQuery(query)==o.CancelQuery(query),"differential cancellation");}
            else if(event==5){s.Tick(now);o.Tick(now);}
            else {State::VitalsBatch h;h.partyRef=7;h.generation=9;h.viewSerial=s.Cached().viewSerial?s.Cached().viewSerial:1;h.serial=step+1;h.count=1;h.members[0]={22,32,3,50,100};
                ref::Samples rh;rh.partyRef=h.partyRef;rh.generation=h.generation;rh.viewSerial=h.viewSerial;rh.serial=h.serial;
                const auto& hv=h.members[0];rh.members={{hv.characterRef,hv.membershipEpoch,hv.presenceSeq,hv.hp,hv.maxHp}};
                Check(int(s.ApplyVitals(h,c,now))==int(o.ApplySamples(rh,life,now)),"differential vitals outcome");}
            Check(s.Failed()==o.Failed()&&s.Usable()==o.Usable()&&s.HasCache()==o.HasCache()&&s.KnownNoParty()==o.KnownNoParty(),"differential state classification");
            Check(s.LastAcceptedSerial()==o.Serial()&&s.PendingQuery()==o.PendingQuery()&&s.StoredLeader()==o.StoredLeader()&&s.Management()==o.Management(),"differential watermarks/permissions");
            const auto* a=s.FindVitals(22);const auto* b=o.FindHealth(22);Check(bool(a)==bool(b)&&(!a||a->hp==b->hp),"differential health visibility");
            if(s.Failed()){s=State{};o={};++life;serial=0;query=0;begin();}
        }
    }
}
int main(){try{BindingAndRecovery();WatermarksAndSnapshots();StoredLeaderAndVitals();DifferentialOracle();std::printf("PartyRosterStateV2: %u checks, 0 failures; fixed state %zu bytes\n",checks,sizeof(State));return 0;}catch(const std::exception& e){std::fprintf(stderr,"FAIL %s after %u checks\n",e.what(),checks);return 1;}}
