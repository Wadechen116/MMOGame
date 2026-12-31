#include "PartyRosterPanelV2Model.h"
#include <iostream>
#include <limits>
using Model=mmo::qtclient::PartyRosterPanelV2Model;
using Intent=mmo::qtclient::PartyRosterIntentV2;
using State=Model::State;
using Kind=Intent::Kind;
static int checks=0,failures=0;
#define CHECK(x) do {++checks;if(!(x)){++failures;std::cerr<<__LINE__<<": " #x "\n";}} while(false)
static State::Context ctx(std::uint64_t viewer=1) {return {3,4,5,viewer};}
static bool begin(State& s,State::Context c) {return s.Bind(c)&&s.Ready(c,true,PartyRosterV2::Version);}
static PartyRosterV2::Member online(std::uint64_t ref,std::uint32_t alias,const char* name) {
    PartyRosterV2::Member m;m.characterRef=ref;m.membershipEpoch=ref+100;m.presenceSeq=1;m.storedPresence=PartyRosterV2::Presence::Online;
    m.eligible=true;m.locationState=PartyRosterV2::Location::OnlineLocal;m.nodeRef=7;m.localAlias=alias;m.name=name;return m;
}
static PartyRosterV2::Roster roster(State::Context c,std::uint64_t serial=1) {
    PartyRosterV2::Roster r;r.status=PartyRosterV2::Status::Available;r.viewSerial=serial;r.viewerRef=c.viewerRef;r.partyRef=55;r.generation=7;
    r.storedLeaderRef=1;r.viewerManagement=c.viewerRef==1?PartyRosterV2::AllManagement:0;r.members={online(1,10,"LeaderOne"),online(2,20,"MemberTwo")};return r;
}
static void offline(PartyRosterV2::Member& m,std::uint32_t grace) {
    m.storedPresence=PartyRosterV2::Presence::Offline;m.eligible=false;m.locationState=PartyRosterV2::Location::OfflineGrace;m.localAlias=0;m.graceRemainingMs=grace;
}
static bool apply(State& s,const PartyRosterV2::Roster& r,State::Context c,std::uint64_t now=100) {return s.Apply(r,c,now)==State::Result::Updated;}
static State::VitalsBatch vitals(const PartyRosterV2::Roster& r) {
    State::VitalsBatch b;b.partyRef=r.partyRef;b.generation=r.generation;b.viewSerial=r.viewSerial;b.serial=1;b.count=2;
    for(std::size_t i=0;i<2;++i){const auto& m=r.members[i];b.members[i]={m.characterRef,m.membershipEpoch,m.presenceSeq,i?42:100,100};}return b;
}
static bool sameCurrentTarget(const Intent& i,const State& s) {
    const auto* target=s.FindMember(i.characterRef);
    return s.Usable()&&i.context==s.Binding()&&i.viewSerial==s.Cached().viewSerial&&i.partyRef==s.Cached().partyRef&&i.generation==s.Cached().generation&&
        s.TargetAllowed(PartyRosterV2::Kick,i.characterRef)&&target&&target->membershipEpoch==i.membershipEpoch&&target->presenceSeq==i.presenceSeq&&target->nodeRef==i.nodeRef&&target->localAlias==i.localAlias;
}
int main() {
    {
        Model m;Intent out;out.localAlias=99;CHECK(m.Count()==0);CHECK(!m.Can(Kind::Sync));CHECK(!m.MakeIntent(Kind::Kick,2,out));CHECK(out.localAlias==0&&out.context.connectionGeneration==0);
        State s;const auto c=ctx();CHECK(s.Bind(c));m.Capture(s,100);CHECK(!m.Can(Kind::Sync));CHECK(s.Ready(c,true,PartyRosterV2::Version));m.Capture(s,100);
        CHECK(m.Can(Kind::Sync));CHECK(!m.Can(Kind::InviteDialog));CHECK(m.Count()==0);CHECK(m.MakeIntent(Kind::Sync,0,out));CHECK(out.context==c&&out.partyRef==0&&out.viewerRef==1);
    }
    for(unsigned mask=0;mask<=PartyRosterV2::AllManagement;++mask) {
        State s;const auto c=ctx();CHECK(begin(s,c));auto r=roster(c);r.viewerManagement=std::uint8_t(mask);CHECK(apply(s,r,c));Model m;CHECK(m.Capture(s,100)==0);
        CHECK(m.Count()==2&&m.StoredLeader()==1);CHECK(m.Can(Kind::InviteDialog)==bool(mask&PartyRosterV2::Invite));CHECK(m.Can(Kind::LootDialog)==bool(mask&PartyRosterV2::Loot));
        CHECK(m.Can(Kind::Kick,2)==bool(mask&PartyRosterV2::Kick));CHECK(m.Can(Kind::Delegate,2)==bool(mask&PartyRosterV2::Delegate));CHECK(!m.Can(Kind::Kick,1));CHECK(!m.Can(Kind::Delegate,999));
        Intent out;const bool made=m.MakeIntent(Kind::Kick,2,out);CHECK(made==bool(mask&PartyRosterV2::Kick));
        if(made){CHECK(out.context==c&&out.acceptedSerial==1&&out.viewSerial==1&&out.partyRef==55&&out.generation==7);CHECK(out.characterRef==2&&out.membershipEpoch==102&&out.presenceSeq==1&&out.nodeRef==7&&out.localAlias==20);}
        else CHECK(out.localAlias==0&&out.characterRef==0);
        if(m.MakeIntent(Kind::InviteDialog,2,out)) CHECK(out.characterRef==0&&out.localAlias==0&&out.membershipEpoch==0);
        CHECK(!m.MakeIntent(static_cast<Kind>(255),2,out));CHECK(out.localAlias==0&&out.partyRef==0);
    }
    {
        const auto c=ctx(2);State s;CHECK(begin(s,c));auto r=roster(c);offline(r.members[0],1000);std::swap(r.members[0],r.members[1]);CHECK(apply(s,r,c));Model m;m.Capture(s,100);
        CHECK(m.Roster().members[0].characterRef==2&&m.StoredLeader()==1);CHECK(!m.Can(Kind::InviteDialog)&&!m.Can(Kind::Kick,1));CHECK(m.Can(Kind::Sync));CHECK(!m.VitalsKnown(1));
        CHECK(m.GraceRemaining(1)==1000);m.Advance(1099);CHECK(m.GraceRemaining(1)==1);m.Advance(1100);CHECK(m.GraceRemaining(1)==0&&m.WaitingForSync());
        CHECK(m.Count()==2&&m.StoredLeader()==1&&s.StoredLeader()==1&&s.Cached().count==2);m.Advance(UINT64_MAX);CHECK(m.Count()==2&&m.StoredLeader()==1&&m.GraceRemaining(1)==0);
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);CHECK(apply(s,r,c));CHECK(s.ApplyVitals(vitals(r),c,101)==State::Result::Updated);Model m;m.Capture(s,101);CHECK(m.VitalsKnown(1)&&m.Metadata(1)->hp==42);
        PartyRosterV2::Roster control;control.status=PartyRosterV2::Status::Unavailable;control.viewSerial=2;control.viewerRef=1;CHECK(apply(s,control,c,102));m.Capture(s,102,2);
        CHECK(m.HasCache()&&!m.Usable()&&m.Count()==2&&m.StoredLeader()==1);CHECK(m.Roster().viewSerial==1&&s.LastAcceptedSerial()==2);CHECK(!m.VitalsKnown(1));CHECK(!m.Can(Kind::Kick,2)&&!m.Can(Kind::InviteDialog)&&m.Can(Kind::Sync));
        Intent out;CHECK(m.MakeIntent(Kind::Sync,0,out));CHECK(out.acceptedSerial==2&&out.viewSerial==1&&out.context==c);CHECK(s.BeginQuery(1,103));m.Capture(s,103);CHECK(!m.Can(Kind::Sync));
        CHECK(s.CancelQuery(1));m.Capture(s,104);CHECK(m.Can(Kind::Sync));CHECK(s.PendingQuery()==0);CHECK(m.MakeIntent(Kind::Sync,0,out));CHECK(s.PendingQuery()==0);
        control.status=PartyRosterV2::Status::NoParty;control.viewSerial=3;CHECK(apply(s,control,c,105));m.Capture(s,105);CHECK(m.KnownNoParty()&&m.Count()==0&&m.Can(Kind::Sync));
        CHECK(m.MakeIntent(Kind::Sync,0,out)&&out.partyRef==0&&out.viewSerial==0&&out.acceptedSerial==3);
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);CHECK(apply(s,r,c));Model m;m.Capture(s,100);Intent first;CHECK(m.MakeIntent(Kind::Kick,2,first));CHECK(sameCurrentTarget(first,s));
        r.viewSerial=2;r.generation=8;r.members[1].presenceSeq=2;r.members[1].localAlias=21;std::swap(r.members[0],r.members[1]);CHECK(apply(s,r,c,101));
        CHECK(!sameCurrentTarget(first,s));CHECK(m.Capture(s,101,2)==2);Intent next;CHECK(m.MakeIntent(Kind::Kick,2,next));CHECK(next.characterRef==2&&next.presenceSeq==2&&next.localAlias==21&&next.viewSerial==2&&next.generation==8);
        CHECK(sameCurrentTarget(next,s));r.viewSerial=3;++r.members[0].membershipEpoch;CHECK(apply(s,r,c,102));CHECK(m.Capture(s,102,2)==0);
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);CHECK(apply(s,r,c));CHECK(s.ApplyVitals(vitals(r),c,101)==State::Result::Updated);Model m;m.Capture(s,101);
        r.viewSerial=2;r.generation=8;r.members[1]=online(3,20,"AliasReused");CHECK(apply(s,r,c,102));CHECK(m.Capture(s,102,2)==0);CHECK(!m.FindMember(2)&&m.FindMember(3));CHECK(!m.VitalsKnown(1));
        CHECK(m.FindMember(3)->Name()=="AliasReused");r.viewSerial=3;r.members[1].presenceSeq=2;offline(r.members[1],30000);CHECK(apply(s,r,c,103));m.Capture(s,103);CHECK(!m.Can(Kind::Kick,3)&&!m.VitalsKnown(1));
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);r.members[1].eligible=false;CHECK(apply(s,r,c));Model m;m.Capture(s,100);CHECK(!m.Can(Kind::Kick,2)&&!m.Can(Kind::Delegate,2));
        r.viewSerial=2;r.pendingElection=true;r.viewerManagement=0;CHECK(apply(s,r,c,101));m.Capture(s,101);CHECK(m.WaitingForSync()&&m.StoredLeader()==1);CHECK(!m.Can(Kind::LootDialog)&&m.Can(Kind::Sync));
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);offline(r.members[1],1000);CHECK(apply(s,r,c,UINT64_MAX-500));Model m;m.Capture(s,UINT64_MAX-500);CHECK(m.GraceRemaining(1)==1000);
        m.Advance(UINT64_MAX);CHECK(m.GraceRemaining(1)==500&&m.Can(Kind::InviteDialog));m.Advance(0);CHECK(m.ClockUncertain()&&m.GraceRemaining(1)==0&&m.WaitingForSync());
        CHECK(m.Count()==2&&m.StoredLeader()==1&&!m.Can(Kind::InviteDialog)&&m.Can(Kind::Sync));CHECK(s.Usable()&&s.Cached().count==2); // No hidden Core mutation.
    }
    {
        const auto c=ctx();Model m;
        {State temporary;CHECK(begin(temporary,c));CHECK(apply(temporary,roster(c),c));m.Capture(temporary,100);}
        CHECK(m.FindMember(2)&&m.FindMember(2)->Name()=="MemberTwo");Intent captured;CHECK(m.MakeIntent(Kind::Kick,2,captured));
        State current;auto newer=c;++newer.connectionGeneration;CHECK(begin(current,newer));CHECK(apply(current,roster(newer),newer));CHECK(!sameCurrentTarget(captured,current));
        CHECK(m.Capture(current,101,2)==0);current.Unbind();m.Capture(current,102);CHECK(m.Count()==0&&!m.Can(Kind::Sync));
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);CHECK(apply(s,r,c));Model m;m.Capture(s,100);
        r.viewSerial=2;r.members[1].localAlias=21;CHECK(s.Apply(r,c,101)==State::Result::Malformed);m.Capture(s,101);CHECK(m.HasCache()&&!m.Usable()&&!m.Can(Kind::Sync));CHECK(m.FindMember(2)->Name()=="MemberTwo");
    }
    {
        const auto c=ctx();State s;CHECK(begin(s,c));auto r=roster(c);const std::uint64_t large=(std::uint64_t(1)<<48)+3;r.members[1]=online(large,20,"WideRef");CHECK(apply(s,r,c));Model m;m.Capture(s,100);Intent out;
        CHECK(m.MakeIntent(Kind::Kick,large,out)&&out.characterRef==large);CHECK(m.FindMember(large)->Name()=="WideRef");CHECK(m.Metadata(7)==nullptr&&!m.VitalsKnown(7)&&m.GraceRemaining(7)==0);
    }
    std::cout<<"party_roster_panel_v2_model_tests: "<<checks<<" checks, "<<failures<<" failures\n";return failures?1:0;
}
