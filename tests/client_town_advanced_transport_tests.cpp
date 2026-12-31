#include "PacketStream.h"
#include "ReleaseHandshake.h"
#include <array>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace aw = TownAdvancedWire;
namespace tw = TownServicesWire;
using Profile = TownAdvancedProfile::Profile;
using Stream = mmo::client::PacketStream;
std::size_t checks = 0;
void check(bool condition) { ++checks; if (!condition) throw std::runtime_error("check " + std::to_string(checks)); }
template<class Bytes> std::vector<char> frame(std::uint16_t opcode,const Bytes& body)
{
    PacketHeader header{static_cast<PacketType>(opcode),std::uint32_t(body.size())};
    std::vector<char> out(sizeof header+body.size());
    std::memcpy(out.data(),&header,sizeof header);
    if(!body.empty())std::memcpy(out.data()+sizeof header,body.data(),body.size());
    return out;
}
template<class Body> void allSplits(std::uint16_t opcode,const Body& body)
{
    const auto input=frame(opcode,body);
    for(std::size_t split=0;split<=input.size();++split) {
        Stream stream(6,Profile::DevelopmentTownV2);mmo::client::ServerFrame output;
        check(stream.Append(input.data(),split));
        check(stream.Next(output)==(split==input.size()?Stream::Result::Ready:Stream::Result::Pending));
        if(split!=input.size()) {check(stream.Append(input.data()+split,input.size()-split));check(stream.Next(output)==Stream::Result::Ready);}
        check(static_cast<std::uint16_t>(output.type)==opcode);
        check(output.payload==std::vector<char>(input.begin()+sizeof(PacketHeader),input.end()));
        check(stream.BufferedBytes()==0);
    }
}
void hello()
{
    using Gate=mmo::client::ReleaseHandshake;
    for(std::uint32_t protocol=1;protocol<=3;++protocol)for(std::uint32_t build=1;build<=7;++build) {
        Gate gate(Profile::DevelopmentTownV2);ClientReleaseRules::HelloBytes bytes{};
        check(gate.Begin(100,bytes));C2S_ClientHello sent{};check(ClientReleaseRules::DecodeHello(bytes.data(),bytes.size(),sent));
        check(sent.releaseProtocolVersion==1&&sent.clientBuild==6);
        ClientReleaseRules::ResultBytes response{};check(ClientReleaseRules::EncodeResult({0,protocol,build},response));
        const bool accepted=protocol==1&&build==6;
        check((gate.Receive(response.data(),response.size(),101)==Gate::Reply::Accepted)==accepted);
        check(gate.CanAuthenticate()==accepted);check(gate.AcceptedBuild()==(accepted?6u:0u));
        gate.Reset();check(!gate.CanAuthenticate());
    }
    ClientReleaseRules::HelloBytes bytes{};Gate invalid(static_cast<Profile>(255));check(!invalid.Begin(0,bytes));
    Gate timeout(Profile::DevelopmentTownV2);check(timeout.Begin(0,bytes));ClientReleaseRules::ResultBytes result{};
    check(ClientReleaseRules::EncodeResult({0,1,6},result));check(timeout.Receive(result.data(),result.size(),5000)==Gate::Reply::TimedOut);
    Gate overflow(Profile::DevelopmentTownV2);check(!overflow.Begin((std::numeric_limits<std::uint64_t>::max)(),bytes));
    Gate v1(TownFeatureProfile::Profile::DevelopmentTownV1);check(v1.Begin(0,bytes));check(v1.Receive(result.data(),result.size(),1)==Gate::Reply::Invalid);
}
void outgoing()
{
    aw::GoddessRestoreBody body{};check(aw::Encode(aw::GoddessRestore{9,1011,77},body));
    const auto* data=reinterpret_cast<const char*>(body.data());
    const auto type=static_cast<PacketType>(aw::kGoddessRestoreOpcode);
    check(bool(mmo::client::EncodeClientFrame(type,data,body.size(),Profile::DevelopmentTownV2,6)));
    check(!mmo::client::EncodeClientFrame(type,data,body.size()));
    check(!mmo::client::EncodeClientFrame(type,data,body.size(),TownFeatureProfile::Profile::DevelopmentTownV1,5));
    for(std::uint32_t build=1;build<=7;++build)if(build!=6)check(!mmo::client::EncodeClientFrame(type,data,body.size(),Profile::DevelopmentTownV2,build));
    for(std::size_t size=0;size<body.size();++size)check(!mmo::client::EncodeClientFrame(type,data,size,Profile::DevelopmentTownV2,6));
    auto broken=body;broken[0]=1;check(!mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(broken.data()),broken.size(),Profile::DevelopmentTownV2,6));
    check(!mmo::client::EncodeClientFrame(type,nullptr,body.size(),Profile::DevelopmentTownV2,6));
    tw::InteractBody interact{};check(tw::Encode(tw::Interact{10,1001},interact));
    check(bool(mmo::client::EncodeClientFrame(PacketType::C2S_TownNpcInteract,reinterpret_cast<const char*>(interact.data()),interact.size(),Profile::DevelopmentTownV2,6)));
    for(std::uint16_t opcode=80;opcode<=95;++opcode)if(opcode<81||opcode>88)
        check(!mmo::client::EncodeClientFrame(static_cast<PacketType>(opcode),data,body.size(),Profile::DevelopmentTownV2,6));
    aw::PetBuyBody buy{};check(aw::Encode(aw::PetBuy{10,1012,77,5001,CompanionEffects::Tenure::Permanent,TownItemRules::Currency::Gold},buy));
    check(bool(mmo::client::EncodeClientFrame(static_cast<PacketType>(86),reinterpret_cast<const char*>(buy.data()),buy.size(),Profile::DevelopmentTownV2,6)));
    aw::PetSummonBody summon{};check(aw::Encode(aw::PetSummon{11,2,900},summon));
    check(bool(mmo::client::EncodeClientFrame(static_cast<PacketType>(87),reinterpret_cast<const char*>(summon.data()),summon.size(),Profile::DevelopmentTownV2,6)));
    aw::PetDismissBody dismiss{};check(aw::Encode(aw::PetDismiss{12,2,900},dismiss));
    check(bool(mmo::client::EncodeClientFrame(static_cast<PacketType>(88),reinterpret_cast<const char*>(dismiss.data()),dismiss.size(),Profile::DevelopmentTownV2,6)));
}
void incoming()
{
    aw::NpcSpawnV2 npc; npc.npcId=1011;npc.mapId=3;npc.x=100;npc.y=100;npc.services=aw::Goddess;check(aw::MakeName("Goddess",npc.name));
    aw::NpcSpawnV2Body npcBytes{};check(aw::Encode(npc,npcBytes));allSplits(1111,npcBytes);
    aw::DialogOpenV2Body dialog{};check(aw::Encode(aw::DialogOpenV2{3,1011,44,aw::Goddess,0},dialog));allSplits(1112,dialog);
    aw::GoddessResultBody result{};check(aw::Encode(aw::GoddessResult{4,1011,44,aw::GoddessCode::Ok,1,0},result));allSplits(1108,result);
    aw::PetRoster roster;roster.revision=2;std::vector<std::uint8_t> rosterBytes;check(aw::Encode(roster,rosterBytes));allSplits(1109,rosterBytes);
    aw::PetCatalog catalog;catalog.npcId=1012;catalog.contextId=4;catalog.revision=1;std::vector<std::uint8_t> catalogBytes;check(aw::Encode(catalog,catalogBytes));allSplits(1110,catalogBytes);
    aw::PetResult pet;pet.requestId=3;pet.operation=aw::PetOperation::Summon;pet.instanceUid=91;pet.code=aw::PetCode::Unavailable;
    aw::PetResultBody petBytes{};check(aw::Encode(pet,petBytes));allSplits(1113,petBytes);
    tw::WalletBody wallet{};check(tw::Encode(tw::Wallet{2,{500,100}},wallet));allSplits(1106,wallet);
    const auto first=frame(1111,npcBytes),second=frame(1106,wallet);auto combined=first;combined.insert(combined.end(),second.begin(),second.end());
    Stream source(6,Profile::DevelopmentTownV2);check(source.Append(combined.data(),3));auto copy=source;auto moved=std::move(copy);check(moved.Append(combined.data()+3,combined.size()-3));
    Stream assigned;assigned=moved;Stream movedAssigned;movedAssigned=std::move(assigned);mmo::client::ServerFrame output;
    check(movedAssigned.Next(output)==Stream::Result::Ready);check(static_cast<std::uint16_t>(output.type)==1111);
    check(movedAssigned.Next(output)==Stream::Result::Ready);check(static_cast<std::uint16_t>(output.type)==1106);
    check(movedAssigned.Next(output)==Stream::Result::Pending);
    for(const auto opcode:std::array<std::uint16_t,10>{{999,1049,1050,1051,1052,1053,1060,1114,1115,65535}}) {
        Stream stream(6,Profile::DevelopmentTownV2);PacketHeader h{static_cast<PacketType>(opcode),0};check(!stream.Append(reinterpret_cast<const char*>(&h),sizeof h));check(stream.Failed());check(stream.BufferedBytes()==0);
        stream.Clear();check(stream.Append(first.data(),first.size()));check(stream.Next(output)==Stream::Result::Ready);
    }
    for(std::uint32_t build=1;build<=7;++build)if(build!=6){Stream stream(build,Profile::DevelopmentTownV2);check(!stream.Append(first.data(),first.size()));}
    for(const auto size:std::array<std::uint32_t,4>{{0,63,65,UINT32_MAX}}){Stream stream(6,Profile::DevelopmentTownV2);PacketHeader h{static_cast<PacketType>(1111),size};check(!stream.Append(reinterpret_cast<const char*>(&h),sizeof h));}
    auto malformed=first;malformed[sizeof(PacketHeader)]=1;Stream stream(6,Profile::DevelopmentTownV2);check(stream.Append(malformed.data(),malformed.size()));check(stream.Next(output)==Stream::Result::Invalid);check(output.payload.empty());
    Stream v1(5,TownFeatureProfile::Profile::DevelopmentTownV1);check(!v1.Append(first.data(),first.size()));
    Stream disabled(6,Profile::Disabled);check(!disabled.Append(first.data(),first.size()));
    Stream invalid(6,static_cast<Profile>(255));check(!invalid.Append(first.data(),first.size()));
}
}
int main()
{
    try {hello();outgoing();incoming();std::cout<<"PASS "<<checks<<" checks\n";return 0;}
    catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<"\n";return 1;}
}
