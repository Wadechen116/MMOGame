#pragma once
// Test-only adapter for the frozen 526-check oracle trace. Old omitted-viewer
// fixtures map to authenticated viewer22; product Bind never allows viewer0.
// Begin intentionally creates a fresh fixture object. Product Bind itself is
// separately tested for idempotence and must not reset spent IDs/failure floors.
#include "PartyRosterStateV2.h"
#include <vector>
namespace mmo::client::roster_v2_regression_fixture {
using Health = PartyRosterStateV2::Vitals;
struct Samples {
    std::uint64_t partyRef=0,generation=0,viewSerial=0,serial=0;
    std::vector<Health> members;
};
class Receiver {
public:
    using Result=PartyRosterStateV2::Result;
    bool Begin(std::uint64_t lifecycle,std::uint64_t viewer=0) {
        state_={};context_={lifecycle,1,1,viewer?viewer:22};return state_.Bind(context_);
    }
    bool Ready(bool paired,std::uint16_t codecVersion){return state_.Ready(context_,paired,codecVersion);}
    void Disconnect(){state_.Unbind();}
    bool BeginQuery(std::uint32_t id,std::uint64_t now){return state_.BeginQuery(id,now);}
    bool CancelQuery(std::uint32_t id){return state_.CancelQuery(id);}
    void Tick(std::uint64_t now){state_.Tick(now);}
    Result Apply(const PartyRosterV2::Roster& value,std::uint64_t lifecycle,std::uint64_t now){auto c=context_;c.connectionGeneration=lifecycle;return state_.Apply(value,c,now);}
    Result ApplyBytes(const void* data,std::size_t size,std::uint64_t lifecycle,std::uint64_t now){auto c=context_;c.connectionGeneration=lifecycle;return state_.ApplyBytes(data,size,c,now);}
    Result ApplySamples(const Samples& value,std::uint64_t lifecycle,std::uint64_t now){
        PartyRosterStateV2::VitalsBatch b;b.partyRef=value.partyRef;b.generation=value.generation;b.viewSerial=value.viewSerial;b.serial=value.serial;
        b.count=value.members.size()>7?8:std::uint8_t(value.members.size());
        for(std::size_t i=0;i<value.members.size()&&i<7;++i)b.members[i]=value.members[i];
        auto c=context_;c.connectionGeneration=lifecycle;return state_.ApplyVitals(b,c,now);
    }
    bool Usable()const{return state_.Usable();}bool Failed()const{return state_.Failed();}bool HasCache()const{return state_.HasCache();}
    bool KnownNoParty()const{return state_.KnownNoParty();}std::uint32_t PendingQuery()const{return state_.PendingQuery();}
    std::uint64_t Serial()const{return state_.LastAcceptedSerial();}std::uint64_t StoredLeader()const{return state_.StoredLeader();}
    std::uint8_t Management()const{return state_.Management();}bool TargetAllowed(std::uint8_t bit,std::uint64_t target)const{return state_.TargetAllowed(bit,target);}
    std::uint32_t GraceRemaining(std::uint64_t character,std::uint64_t now)const{return state_.GraceRemaining(character,now);}
    bool NeedsGraceSync(std::uint64_t now)const{return state_.NeedsGraceSync(now);}
    const Health* FindHealth(std::uint64_t character)const{return state_.FindVitals(character);}
    PartyRosterV2::Roster Cached()const{
        const auto& cached=state_.Cached();PartyRosterV2::Roster out;out.status=PartyRosterV2::Status::Available;
        out.viewSerial=cached.viewSerial;out.viewerRef=cached.viewerRef;out.partyRef=cached.partyRef;out.generation=cached.generation;
        out.pendingElection=cached.pendingElection;out.storedLeaderRef=cached.storedLeaderRef;out.viewerManagement=cached.viewerManagement;
        for(std::size_t i=0;i<cached.count;++i){const auto& v=cached.members[i];PartyRosterV2::Member m;
            m.characterRef=v.characterRef;m.membershipEpoch=v.membershipEpoch;m.presenceSeq=v.presenceSeq;m.storedPresence=v.storedPresence;
            m.eligible=v.eligible;m.locationState=v.locationState;m.nodeRef=v.nodeRef;m.localAlias=v.localAlias;m.graceRemainingMs=v.graceRemainingMs;m.name=std::string(v.Name());out.members.push_back(m);}
        return out;
    }
private:PartyRosterStateV2 state_;PartyRosterStateV2::Context context_;
};
}
