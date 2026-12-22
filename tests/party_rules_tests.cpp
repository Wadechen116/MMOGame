#include "PartyRules.h"
#include "../ClientCore/PacketStream.h"
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace {
unsigned checks = 0;
void Check(bool value,int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr,"party rules failure line %d\n",line); std::exit(1); }
}
#define CHECK(value) Check(bool(value),__LINE__)

template<class T> std::vector<char> Frame(PacketType type,const T& body)
{
    std::vector<char> bytes(sizeof(PacketHeader)+sizeof body);
    const PacketHeader header{type,uint32_t(sizeof body)};
    std::memcpy(bytes.data(),&header,sizeof header);
    std::memcpy(bytes.data()+sizeof header,&body,sizeof body);
    return bytes;
}
template<class T> void Request(PacketType type,const T& body)
{
    CHECK(PartyRules::Valid(body));
    const auto bytes = mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(&body),sizeof body);
    CHECK(bytes && *bytes == Frame(type,body));
    PacketHeader header{};
    for (size_t n = 0; n < bytes->size(); ++n)
        CHECK(PacketValidation::InspectClientPacket(bytes->data(),n,header) == PacketValidation::FrameStatus::Incomplete);
    CHECK(PacketValidation::InspectClientPacket(bytes->data(),bytes->size(),header) == PacketValidation::FrameStatus::Ready);
    CHECK(header.type == type && header.size == sizeof body);
    CHECK(!mmo::client::EncodeClientFrame(type,nullptr,sizeof body));
    CHECK(!mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(&body),sizeof body-1));
    CHECK(!mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(&body),sizeof body+1));
    for (const uint32_t length : {uint32_t(0),uint32_t(sizeof body-1),uint32_t(sizeof body+1),UINT32_MAX}) {
        const PacketHeader bad{type,length};
        CHECK(PacketValidation::InspectClientPacket(reinterpret_cast<const char*>(&bad),sizeof bad,header) == PacketValidation::FrameStatus::Invalid);
    }
}
template<class T> void RejectedRequest(PacketType type,const T& body)
{
    CHECK(!PartyRules::Valid(body));
    CHECK(!mmo::client::EncodeClientFrame(type,reinterpret_cast<const char*>(&body),sizeof body));
    const auto bytes = Frame(type,body);
    PacketHeader header{};
    CHECK(PacketValidation::InspectClientPacket(bytes.data(),bytes.size(),header) == PacketValidation::FrameStatus::Invalid);
}
template<class T> void Reply(PacketType type,const T& body)
{
    CHECK(PartyRules::Valid(body));
    const auto bytes = Frame(type,body);
    // Splits exercise the header and the seven-member fixed-size payload; the
    // stream owns only framing, so payload validation is checked separately.
    for (size_t split = 0; split <= bytes.size(); ++split) {
        mmo::client::PacketStream stream;
        mmo::client::ServerFrame frame;
        CHECK(stream.Append(bytes.data(),split));
        if (split < bytes.size()) CHECK(stream.Next(frame) == mmo::client::PacketStream::Result::Pending);
        CHECK(stream.Append(bytes.data()+split,bytes.size()-split));
        CHECK(stream.Next(frame) == mmo::client::PacketStream::Result::Ready);
        CHECK(frame.type == type && frame.payload.size() == sizeof body);
        CHECK(std::memcmp(frame.payload.data(),&body,sizeof body) == 0);
        CHECK(stream.Next(frame) == mmo::client::PacketStream::Result::Pending);
    }
}
void Layout()
{
    CHECK(sizeof(PacketHeader) == 6);
    CHECK(PartyRules::LegacyVersion == 1 && PartyRules::Version == 2 && PartyRules::MaxMembers == 7);
    CHECK(PartyRules::MaxInviteTtlMs == 600000);
    CHECK(uint16_t(PacketType::C2S_PartyCapabilities) == 35);
    CHECK(uint16_t(PacketType::C2S_PartyInvite) == 36);
    CHECK(uint16_t(PacketType::C2S_PartyRespond) == 37);
    CHECK(uint16_t(PacketType::C2S_PartyLeave) == 38);
    CHECK(uint16_t(PacketType::C2S_PartyKick) == 39);
    CHECK(uint16_t(PacketType::C2S_PartySync) == 40);
    CHECK(uint16_t(PacketType::C2S_PartyCreate) == 41);
    CHECK(uint16_t(PacketType::C2S_PartyDelegate) == 42);
    CHECK(uint16_t(PacketType::S2C_PartyReady) == 1041);
    CHECK(uint16_t(PacketType::S2C_PartyResult) == 1042);
    CHECK(uint16_t(PacketType::S2C_PartyInvite) == 1043);
    CHECK(uint16_t(PacketType::S2C_PartySnapshot) == 1044);
    CHECK(uint16_t(PacketType::S2C_PartyInviteClosed) == 1045);
    CHECK(sizeof(C2S_PartyCapabilities) == 2 && sizeof(C2S_PartyInvite) == 12);
    CHECK(sizeof(C2S_PartyRespond) == 9 && sizeof(C2S_PartyLeave) == 8);
    CHECK(sizeof(C2S_PartyKick) == 12 && sizeof(C2S_PartySync) == 4);
    CHECK(sizeof(C2S_PartyCreate) == 8 && sizeof(C2S_PartyDelegate) == 12);
    CHECK(sizeof(S2C_PartyReady) == 7 && sizeof(S2C_PartyResult) == 14);
    CHECK(sizeof(S2C_PartyInvite) == 48 && sizeof(PartyMember) == 36);
    CHECK(sizeof(S2C_PartySnapshot) == 266 && sizeof(S2C_PartyInviteClosed) == 5);
    CHECK(offsetof(C2S_PartyRespond,accept) == 8);
    CHECK(offsetof(S2C_PartyReady,inviteTtlMs) == 3);
    CHECK(offsetof(S2C_PartyResult,partyId) == 6 && offsetof(S2C_PartyResult,inviteId) == 10);
    CHECK(offsetof(S2C_PartyInvite,inviterName) == 8 && offsetof(S2C_PartyInvite,partyId) == 40);
    CHECK(offsetof(S2C_PartySnapshot,members) == 14);
}
void Requests()
{
    Request(PacketType::C2S_PartyCapabilities,C2S_PartyCapabilities{1});
    Request(PacketType::C2S_PartyCapabilities,C2S_PartyCapabilities{2});
    for (uint16_t version : {uint16_t(0),uint16_t(4),uint16_t(65535)}) {
        const C2S_PartyCapabilities unsupported{version};
        CHECK(!PartyRules::Valid(unsupported));
        CHECK(!mmo::client::EncodeClientFrame(PacketType::C2S_PartyCapabilities,
            reinterpret_cast<const char*>(&unsupported),sizeof unsupported));
        const auto bytes = Frame(PacketType::C2S_PartyCapabilities,unsupported);
        PacketHeader header{};
        CHECK(PacketValidation::InspectClientPacket(bytes.data(),bytes.size(),header) == PacketValidation::FrameStatus::Ready);
        CHECK(header.type == PacketType::C2S_PartyCapabilities && header.size == sizeof unsupported);
    }
    C2S_PartyInvite invite{1,0,2};
    Request(PacketType::C2S_PartyInvite,invite);
    invite.expectedPartyId = UINT32_MAX; Request(PacketType::C2S_PartyInvite,invite);
    invite.requestId = 0; RejectedRequest(PacketType::C2S_PartyInvite,invite);
    invite = {1,0,0}; RejectedRequest(PacketType::C2S_PartyInvite,invite);
    C2S_PartyRespond response{1,2,1};
    Request(PacketType::C2S_PartyRespond,response);
    response.accept = 0; Request(PacketType::C2S_PartyRespond,response);
    response.accept = 2; RejectedRequest(PacketType::C2S_PartyRespond,response);
    response = {1,0,1}; RejectedRequest(PacketType::C2S_PartyRespond,response);
    response = {0,2,0}; RejectedRequest(PacketType::C2S_PartyRespond,response);
    Request(PacketType::C2S_PartyLeave,C2S_PartyLeave{1,2});
    RejectedRequest(PacketType::C2S_PartyLeave,C2S_PartyLeave{0,2});
    RejectedRequest(PacketType::C2S_PartyLeave,C2S_PartyLeave{1,0});
    Request(PacketType::C2S_PartyKick,C2S_PartyKick{1,2,3});
    RejectedRequest(PacketType::C2S_PartyKick,C2S_PartyKick{0,2,3});
    RejectedRequest(PacketType::C2S_PartyKick,C2S_PartyKick{1,0,3});
    RejectedRequest(PacketType::C2S_PartyKick,C2S_PartyKick{1,2,0});
    Request(PacketType::C2S_PartySync,C2S_PartySync{UINT32_MAX});
    RejectedRequest(PacketType::C2S_PartySync,C2S_PartySync{0});
    Request(PacketType::C2S_PartyCreate,C2S_PartyCreate{1,0});
    RejectedRequest(PacketType::C2S_PartyCreate,C2S_PartyCreate{0,0});
    RejectedRequest(PacketType::C2S_PartyCreate,C2S_PartyCreate{1,2});
    Request(PacketType::C2S_PartyDelegate,C2S_PartyDelegate{1,2,3});
    RejectedRequest(PacketType::C2S_PartyDelegate,C2S_PartyDelegate{0,2,3});
    RejectedRequest(PacketType::C2S_PartyDelegate,C2S_PartyDelegate{1,0,3});
    RejectedRequest(PacketType::C2S_PartyDelegate,C2S_PartyDelegate{1,2,0});
}
S2C_PartySnapshot Snapshot(uint8_t count)
{
    S2C_PartySnapshot p{};
    if (count) { p.partyId = 5; p.leaderAlias = 10; }
    p.memberCount = count;
    for (unsigned n = 0; n < count && n < 7; ++n) {
        p.members[n].alias = 10+n;
        std::snprintf(p.members[n].name,sizeof p.members[n].name,"Member%u",n);
    }
    return p;
}
void Snapshots()
{
    for (const uint8_t count : {uint8_t(0),uint8_t(1),uint8_t(6),uint8_t(7)}) {
        auto p = Snapshot(count); CHECK(PartyRules::Valid(p));
    }
    Reply(PacketType::S2C_PartySnapshot,Snapshot(7));
    auto p = Snapshot(7); p.memberCount = 8; CHECK(!PartyRules::Valid(p));
    p = Snapshot(7); p.members[6].alias = p.members[0].alias; CHECK(!PartyRules::Valid(p));
    p = Snapshot(7); p.leaderAlias = p.members[1].alias; CHECK(!PartyRules::Valid(p));
    p = Snapshot(7); p.members[0].alias = 0; CHECK(!PartyRules::Valid(p));
    p = Snapshot(7); p.partyId = 0; CHECK(!PartyRules::Valid(p));
    p = Snapshot(0); p.partyId = 1; CHECK(!PartyRules::Valid(p));
    p = Snapshot(0); p.leaderAlias = 10; CHECK(!PartyRules::Valid(p));
    for (unsigned slot = 1; slot < 7; ++slot) {
        p = Snapshot(1); p.members[slot].alias = 99; CHECK(!PartyRules::Valid(p));
        p = Snapshot(1); p.members[slot].name[31] = 'x'; CHECK(!PartyRules::Valid(p));
    }
    p = Snapshot(1); p.reason = 5; CHECK(!PartyRules::Valid(p));
    p = Snapshot(1); p.subjectAlias = 10; CHECK(!PartyRules::Valid(p)); // Sync has no subject.
    p = Snapshot(1); p.reason = 1; p.subjectAlias = 10; CHECK(PartyRules::Valid(p));
    p = Snapshot(0); p.reason = 3; p.subjectAlias = 10; CHECK(PartyRules::Valid(p));
    // Names: valid multi-byte text, exactly 31 bytes, bad UTF-8, and hidden suffixes.
    p = Snapshot(1); std::memset(p.members[0].name,0,32);
    std::memcpy(p.members[0].name,"\xe9\x9a\x8a\xe5\x93\xa1",6); CHECK(PartyRules::Valid(p));
    p = Snapshot(1); std::memset(p.members[0].name,'A',31); p.members[0].name[31] = 0; CHECK(PartyRules::Valid(p));
    for (const auto* bad : {"", "\xc0\xaf", "\xed\xa0\x80", "\xf4\x90\x80\x80", "\xe9\x9a", "\x80"}) {
        p = Snapshot(1); std::memset(p.members[0].name,0,32);
        std::memcpy(p.members[0].name,bad,std::strlen(bad)); CHECK(!PartyRules::Valid(p));
    }
    p = Snapshot(1); p.members[0].name[31] = 'x'; CHECK(!PartyRules::Valid(p));
    p = Snapshot(1); std::memset(p.members[0].name,'A',32); CHECK(!PartyRules::Valid(p));
}
void Replies()
{
    S2C_PartyReady ready{1,7,30000}; Reply(PacketType::S2C_PartyReady,ready);
    for (uint32_t ttl : {uint32_t(1),uint32_t(600000)}) { ready.inviteTtlMs = ttl; CHECK(PartyRules::Valid(ready)); }
    for (uint32_t ttl : {uint32_t(0),uint32_t(600001),UINT32_MAX}) { ready.inviteTtlMs = ttl; CHECK(!PartyRules::Valid(ready)); }
    ready = {1,6,30000}; CHECK(!PartyRules::Valid(ready));
    ready = {2,7,30000}; CHECK(PartyRules::Valid(ready));
    ready = {3,7,30000}; CHECK(PartyRules::Valid(ready));
    ready = {4,7,30000}; CHECK(!PartyRules::Valid(ready));
    S2C_PartyInvite invite{}; invite.inviteId = 3; invite.inviterAlias = 10; invite.partyId = 5; invite.expiresInMs = 30000;
    std::memcpy(invite.inviterName,"Leader",7); Reply(PacketType::S2C_PartyInvite,invite);
    CHECK(PartyRules::Valid(invite,30000));
    CHECK(!PartyRules::Valid(invite,29999));
    CHECK(!PartyRules::Valid(invite,0));
    CHECK(!PartyRules::Valid(invite,600001));
    auto badInvite = invite; badInvite.inviteId = 0; CHECK(!PartyRules::Valid(badInvite));
    badInvite = invite; badInvite.partyId = 0; CHECK(!PartyRules::Valid(badInvite));
    badInvite = invite; badInvite.inviterAlias = 0; CHECK(!PartyRules::Valid(badInvite));
    badInvite = invite; badInvite.expiresInMs = 0; CHECK(!PartyRules::Valid(badInvite));
    badInvite = invite; badInvite.expiresInMs = 600001; CHECK(!PartyRules::Valid(badInvite));
    badInvite = invite; badInvite.inviterName[31] = 'x'; CHECK(!PartyRules::Valid(badInvite));
    S2C_PartyResult result{1,1,0,5,3}; Reply(PacketType::S2C_PartyResult,result);
    for (uint8_t operation = 1; operation <= 7; ++operation) {
        result = {1,operation,0,5,uint32_t(operation <= 2 ? 3 : 0)};
        CHECK(PartyRules::Valid(result));
    }
    for (uint8_t code = 0; code <= 19; ++code) { result = {1,5,code,5,0}; CHECK(PartyRules::Valid(result)); }
    result = {0,5,0,0,0}; CHECK(!PartyRules::Valid(result));
    result = {1,0,0,0,0}; CHECK(!PartyRules::Valid(result));
    result = {1,9,0,0,0}; CHECK(!PartyRules::Valid(result));
    result = {1,5,20,0,0}; CHECK(!PartyRules::Valid(result));
    result = {1,1,0,5,0}; CHECK(!PartyRules::Valid(result)); // Invite success names the created invite.
    result = {1,1,0,0,3}; CHECK(!PartyRules::Valid(result));
    result = {1,1,1,0,3}; CHECK(!PartyRules::Valid(result)); // Rejected Invite has no new invite ID.
    result = {1,2,13,0,0}; CHECK(!PartyRules::Valid(result));
    result = {1,2,13,0,3}; CHECK(PartyRules::Valid(result)); // Failed Respond still echoes the attempted ID.
    result = {1,5,0,5,3}; CHECK(!PartyRules::Valid(result));
    S2C_PartyInviteClosed closed{3,0}; Reply(PacketType::S2C_PartyInviteClosed,closed);
    for (uint8_t reason = 0; reason <= 4; ++reason) { closed.reason = reason; CHECK(PartyRules::Valid(closed)); }
    closed = {0,0}; CHECK(!PartyRules::Valid(closed));
    closed = {3,5}; CHECK(!PartyRules::Valid(closed));
    // Adjacent unknown IDs must remain invalid even though the accepted range grew.
    mmo::client::PacketStream stream(1);  // Build1 framing, explicit (Build2 accepts 1049 HitEvent)
    const PacketHeader unknown{static_cast<PacketType>(1049),0};
    CHECK(!stream.Append(reinterpret_cast<const char*>(&unknown),sizeof unknown));
    mmo::client::ServerFrame output;
    CHECK(stream.Next(output) == mmo::client::PacketStream::Result::Invalid);
    stream.Clear();
    const auto first = Frame(PacketType::S2C_PartyReady,S2C_PartyReady{1,7,30000});
    const auto second = Frame(PacketType::S2C_PartySnapshot,Snapshot(1));
    std::vector<char> together = first; together.insert(together.end(),second.begin(),second.end());
    CHECK(stream.Append(together.data(),together.size()));
    CHECK(stream.Next(output) == mmo::client::PacketStream::Result::Ready && output.type == PacketType::S2C_PartyReady);
    CHECK(stream.Next(output) == mmo::client::PacketStream::Result::Ready && output.type == PacketType::S2C_PartySnapshot);
    CHECK(stream.Next(output) == mmo::client::PacketStream::Result::Pending);
}
void Vitals()
{
    CHECK(sizeof(PartyMemberVitals) == 21 && sizeof(S2C_PartyMemberVitals) == 153);
    CHECK(offsetof(PartyMemberVitals,fields) == 20);
    CHECK(offsetof(S2C_PartyMemberVitals,members) == 6);
    CHECK(uint16_t(PacketType::S2C_PartyMemberVitals) == 1046);
    S2C_PartyMemberVitals full{};
    full.flags = PartyRules::VitalsFull;
    Reply(PacketType::S2C_PartyMemberVitals,full);
    for (uint8_t count = 1; count <= 7; ++count) {
        full.partyId = 10; full.count = count;
        full.members[count-1] = {uint32_t(count),50,100,0,0,0};
        Reply(PacketType::S2C_PartyMemberVitals,full);
        auto delta = full; delta.flags = 0; Reply(PacketType::S2C_PartyMemberVitals,delta);
    }
    auto bad = full; bad.flags = 2; CHECK(!PartyRules::Valid(bad));
    bad = full; bad.count = 8; CHECK(!PartyRules::Valid(bad));
    bad = full; bad.partyId = 0; CHECK(!PartyRules::Valid(bad));
    bad = full; bad.members[6].alias = 1; CHECK(!PartyRules::Valid(bad));
    bad = full; bad.members[0].alias = 0; CHECK(!PartyRules::Valid(bad));
    for (int32_t hp : {INT32_MIN,int32_t(-1),int32_t(101),INT32_MAX}) {
        bad = full; bad.members[0].hp = hp; CHECK(!PartyRules::Valid(bad));
    }
    for (int32_t max : {INT32_MIN,int32_t(-1),int32_t(0),int32_t(49)}) {
        bad = full; bad.members[0].hpMax = max; CHECK(!PartyRules::Valid(bad));
    }
    bad = full; bad.members[0].fields = 2; CHECK(!PartyRules::Valid(bad));
    bad = full; bad.members[0].shield = 1; CHECK(!PartyRules::Valid(bad));
    bad = full; bad.members[0].shieldMax = 1; CHECK(!PartyRules::Valid(bad));
    auto shield = full; shield.members[0].fields = PartyRules::ShieldAvailable;
    CHECK(!PartyRules::Valid(shield));
    shield.members[0].shieldMax = 100; shield.members[0].shield = 100;
    Reply(PacketType::S2C_PartyMemberVitals,shield);
    shield.members[0].shield = 101; CHECK(!PartyRules::Valid(shield));
    shield.members[0].shield = -1; CHECK(!PartyRules::Valid(shield));
    full.count = 1;
    CHECK(!PartyRules::Valid(full)); // Tail slots must be entirely empty.
    for (auto& member : full.members) member = {};
    full.count = 0; CHECK(!PartyRules::Valid(full)); // Empty Full cannot retain a party id.
    full.partyId = 0; CHECK(PartyRules::Valid(full));
    full.flags = 0; CHECK(!PartyRules::Valid(full)); // Empty deltas are not meaningful.
    S2C_PartyReady ready{2,7,30000}; Reply(PacketType::S2C_PartyReady,ready);
    ready.version = 4; CHECK(!PartyRules::Valid(ready));
}
} // namespace
int main()
{
    Layout(); Requests(); Snapshots(); Replies(); Vitals();
    std::printf("party_rules_tests: %u checks passed\n",checks);
}
