#include "PartyViewRules.h"
#include "PartyViewState.h"
#include <array>
#include <cstdio>
#include <random>
#include <stdexcept>
namespace pv {
using namespace PartyViewRules;
using mmo::client::partyview::Receiver;
using mmo::client::partyview::VitalsReceiver;
}
namespace {
unsigned checks = 0;
void Check(bool value,const char* label) { ++checks; if (!value) throw std::runtime_error(label); }
pv::View Full(uint64_t serial = 1) {
    pv::View view; view.status = pv::Status::Available; view.serial = serial;
    view.viewer = 42; view.party = UINT64_MAX; view.generation = UINT64_MAX;
    view.effectiveLeader = 42;
    view.members = {{42,UINT64_MAX,UINT64_MAX - 7,pv::Presence::Online,true,UINT64_MAX,7,0,"Leader"},
                    {43,UINT64_MAX - 1,UINT64_MAX - 8,pv::Presence::Offline,false,0x100000005ULL,0,300000,"Member"}};
    return view;
}
pv::View Control(pv::Status status,uint64_t serial) {
    pv::View view; view.status = status; view.serial = serial; view.viewer = 42; return view;
}
std::vector<uint8_t> Bytes(const pv::View& view) {
    std::vector<uint8_t> bytes; Check(pv::Encode(view,bytes),"encode valid view"); return bytes;
}
void RoundTrip(const pv::View& view) {
    const auto bytes = Bytes(view); pv::View decoded;
    Check(pv::Decode(bytes.data(),bytes.size(),decoded),"decode valid view");
    Check(Bytes(decoded) == bytes,"canonical roundtrip");
}
template<class Edit> void Invalid(Edit edit) {
    auto view = Full(); edit(view); Check(!pv::Valid(view),"invalid DTO accepted");
    std::vector<uint8_t> output{3,1,4};
    Check(!pv::Encode(view,output),"invalid DTO encoded");
    Check(output == std::vector<uint8_t>({3,1,4}),"failed encode changed output");
}
void Codec() {
    static_assert(pv::HeaderBytes == 49 && pv::MaxBodyBytes == 567,"wire size");
    RoundTrip(Full()); RoundTrip(Control(pv::Status::NoParty,1)); RoundTrip(Control(pv::Status::Unavailable,1));
    auto golden = Control(pv::Status::NoParty,0x0102030405060708ULL);
    golden.requestId = 0x01020304;
    std::vector<uint8_t> expected(49,0); expected[0] = 1;
    expected[3] = 4; expected[4] = 3; expected[5] = 2; expected[6] = 1;
    for (unsigned i = 0; i < 8; ++i) expected[7 + i] = uint8_t(8 - i);
    expected[15] = 42;
    Check(Bytes(golden) == expected,"independent little-endian golden");
    std::vector<uint8_t> memberGolden(49,0);
    memberGolden[0] = 42;
    std::fill(memberGolden.begin() + 8,memberGolden.begin() + 16,uint8_t(0xff));
    memberGolden[16] = 0xf8; std::fill(memberGolden.begin() + 17,memberGolden.begin() + 24,uint8_t(0xff));
    memberGolden[24] = memberGolden[25] = 1;
    std::fill(memberGolden.begin() + 26,memberGolden.begin() + 34,uint8_t(0xff));
    memberGolden[34] = 7; memberGolden[42] = 6;
    const std::array<uint8_t,6> name{{'L','e','a','d','e','r'}};
    std::copy(name.begin(),name.end(),memberGolden.begin() + 43);
    const auto fullBytes = Bytes(Full());
    Check(std::vector<uint8_t>(fullBytes.begin() + 49,fullBytes.begin() + 98) == memberGolden,"independent golden member record");
    auto expiredLeader = Full(); expiredLeader.members[0].eligible = false;
    expiredLeader.members[0].localAlias = 0; expiredLeader.effectiveLeader = 0;
    RoundTrip(expiredLeader); // stored Online is not current eligibility, no fabricated pending flag
    for (auto presence : {pv::Presence::Offline,pv::Presence::Unbound}) {
        auto invalidLeader = Bytes(expiredLeader); invalidLeader[49 + 24] = uint8_t(presence);
        if (presence == pv::Presence::Unbound)
            std::fill(invalidLeader.begin() + 49 + 26,invalidLeader.begin() + 49 + 34,uint8_t(0));
        pv::View refused;
        Check(!pv::Decode(invalidLeader.data(),invalidLeader.size(),refused),"non-pending Offline/Unbound leader wire accepted");
    }
    auto pending = Full(); pending.pendingElection = true; pending.effectiveLeader = 0;
    pending.members[0].storedPresence = pv::Presence::Offline; pending.members[0].eligible = false;
    pending.members[0].localAlias = 0; pending.members[0].graceRemainingMs = 300000;
    pending.members[1].storedPresence = pv::Presence::Unbound; pending.members[1].node = 0;
    RoundTrip(pending);
    pending.members[1].storedPresence = pv::Presence::Online; pending.members[1].node = 5;
    pending.members[1].eligible = true; pending.members[1].localAlias = 8; pending.members[1].graceRemainingMs = 0;
    RoundTrip(pending); // eligible nonleader still has no elected leader role
    auto max = Full(); max.members.clear();
    for (unsigned i = 0; i < 7; ++i)
        max.members.push_back({42 + i,UINT64_MAX - i,UINT64_MAX - i - 1,pv::Presence::Online,true,
                               UINT64_MAX - i,7 + i,0,std::string(31,'A' + char(i))});
    const auto maximum = Bytes(max); Check(maximum.size() == 567,"maximum packet bound"); RoundTrip(max);
    pv::View decoded;
    Check(pv::Decode(maximum.data(),maximum.size(),decoded),"decode max");
    Check(decoded.party == UINT64_MAX && decoded.generation == UINT64_MAX &&
          decoded.members[0].node == UINT64_MAX && decoded.members[0].membershipEpoch == UINT64_MAX,"u64 truncated");
    for (std::size_t size = 0; size < maximum.size(); ++size) {
        auto output = Full(99); const auto before = Bytes(output);
        Check(!pv::Decode(maximum.data(),size,output),"truncation accepted");
        Check(Bytes(output) == before,"failed decode changed output");
    }
    auto extra = maximum; extra.push_back(0);
    Check(!pv::Decode(extra.data(),extra.size(),decoded),"overbound packet accepted");
    auto trailing = Bytes(Full()); trailing.push_back(0);
    Check(!pv::Decode(trailing.data(),trailing.size(),decoded),"trailing byte accepted");
    Check(!pv::Decode(nullptr,49,decoded),"null packet accepted");
    auto mutate = [&](std::size_t offset,uint8_t byte) {
        auto bytes = Bytes(Full()); bytes.at(offset) = byte;
        Check(!pv::Decode(bytes.data(),bytes.size(),decoded),"invalid wire field accepted");
    };
    mutate(0,2); mutate(2,3); mutate(39,2); mutate(48,8);
    mutate(49 + 24,0); mutate(49 + 25,2); mutate(49 + 42,32);
    auto aliases = Full(); aliases.members[1].storedPresence = pv::Presence::Online;
    aliases.members[1].eligible = true; aliases.members[1].localAlias = 8; aliases.members[1].graceRemainingMs = 0;
    auto aliasBytes = Bytes(aliases); aliasBytes[98 + 34] = 7;
    Check(!pv::Decode(aliasBytes.data(),aliasBytes.size(),decoded),"duplicate alias wire accepted");
    for (auto presence : {pv::Presence::Offline,pv::Presence::Unbound}) {
        Invalid([&](auto& v){v.members[0].storedPresence = presence; v.members[0].eligible = false;
            v.members[0].localAlias = 0; v.effectiveLeader = 0;
            if (presence == pv::Presence::Unbound) v.members[0].node = 0;});
    }
    Invalid([](auto& v){v.serial = 0;}); Invalid([](auto& v){v.viewer = 0;});
    Invalid([](auto& v){v.viewer = 99;}); Invalid([](auto& v){v.members[0].character = uint64_t(INT64_MAX) + 1;});
    Invalid([](auto& v){v.party = 0;}); Invalid([](auto& v){v.generation = 0;});
    Invalid([](auto& v){v.members.clear();}); Invalid([](auto& v){v.members.resize(8);});
    Invalid([](auto& v){v.pendingElection = true;}); Invalid([](auto& v){v.effectiveLeader = 43;});
    Invalid([](auto& v){v.members[0].eligible = false;}); Invalid([](auto& v){v.members[0].node = 0;});
    Invalid([](auto& v){v.members[0].graceRemainingMs = 1;});
    Invalid([](auto& v){v.members[1].eligible = true;}); Invalid([](auto& v){v.members[1].localAlias = 8;});
    Invalid([](auto& v){v.members[1].node = 0;});
    Invalid([](auto& v){v.members[1].storedPresence = pv::Presence::Unbound;});
    Invalid([](auto& v){v.members[1].graceRemainingMs = 300001;});
    Invalid([](auto& v){v.members[1].character = 42;}); Invalid([](auto& v){v.members[1].membershipEpoch = 0;});
    Invalid([](auto& v){v.members[1].presenceSeq = 0;});
    Invalid([](auto& v){v.members[1] = v.members[0]; v.members[1].character = 43;});
    Invalid([](auto& v){v.members[0].name.clear();}); Invalid([](auto& v){v.members[0].name.assign(32,'a');});
    for (auto text : {std::string("a\0b",3),std::string("a\nb"),std::string("\xc0\xaf",2),
                      std::string("\xed\xa0\x80",3),std::string("\xf4\x90\x80\x80",4),std::string("\xc2\x80",2)})
        Invalid([&](auto& v){v.members[0].name = text;});
    auto unicode = Full(); unicode.members[0].name = "\xe9\x9a\x8a\xe9\x95\xb7"; RoundTrip(unicode);
    for (auto status : {pv::Status::NoParty,pv::Status::Unavailable}) {
        auto view = Control(status,1); view.party = 1; Check(!pv::Valid(view),"control disclosed party id");
        view = Control(status,1); view.members.push_back(Full().members.front());
        Check(!pv::Valid(view),"control carried membership");
    }
    std::mt19937 random(17);
    for (unsigned i = 0; i < 2000; ++i) {
        auto bytes = maximum; bytes[random() % bytes.size()] ^= uint8_t(1 + random() % 255);
        if (pv::Decode(bytes.data(),bytes.size(),decoded))
            Check(Bytes(decoded) == bytes,"accepted mutation was not canonical");
    }
}
void Freshness() {
    using Applied = pv::Receiver::Applied; pv::Receiver receiver;
    const auto Apply = [&](const pv::View& view,uint64_t connection) { return receiver.Apply(view,connection,1000); };
    receiver.Begin(100,42);
    Check(Apply(Full(),100) == Applied::NotReady,"view before capability");
    Check(receiver.Failed(),"pre-ready data did not fail closed");
    receiver.Begin(100,42);
    Check(!receiver.AcceptCapabilities(2) && receiver.Failed(),"unknown version accepted");
    receiver.Begin(100,42);
    Check(receiver.AcceptCapabilities(1),"capability not accepted");
    Check(!receiver.AcceptCapabilities(1) && receiver.Failed(),"duplicate capability accepted");
    receiver.Begin(100,42); Check(receiver.AcceptCapabilities(1),"restart after invalid capabilities");
    Check(Apply(Full(),99) == Applied::WrongConnection,"old connection accepted");
    Check(Apply(Full(),100) == Applied::Updated,"fresh full view refused");
    Check(receiver.UsableRoster() && receiver.ViewerIsEffectiveLeader() && receiver.EffectiveLeader() == 42,"leader display");
    Check(Apply(Control(pv::Status::Unavailable,2),100) == Applied::Updated,"unavailable refused");
    Check(receiver.HasCachedRoster() && !receiver.UsableRoster() && !receiver.ViewerIsEffectiveLeader() &&
          !receiver.KnownNoParty() && receiver.Cached().members.size() == 2,"unavailable fabricated no-party/leader");
    Check(Apply(Full(1),100) == Applied::Stale && !receiver.UsableRoster(),"old full undid unavailable");
    Check(Apply(Full(3),100) == Applied::Updated && receiver.UsableRoster(),"refresh did not recover");
    auto pending = Full(4); pending.pendingElection = true; pending.effectiveLeader = 0;
    Check(Apply(pending,100) == Applied::Updated,"pending view refused");
    Check(receiver.UsableRoster() && receiver.EffectiveLeader() == 0 && !receiver.ViewerIsEffectiveLeader(),"pending fabricated leader");
    Check(Apply(Control(pv::Status::NoParty,5),100) == Applied::Updated,"no-party refused");
    Check(receiver.KnownNoParty() && !receiver.HasCachedRoster(),"no-party failed to clear membership");
    auto wrong = Full(6); wrong.viewer = 43;
    Check(Apply(wrong,100) == Applied::Malformed && receiver.Failed() && !receiver.KnownNoParty(),"wrong recipient did not fail closed");
    receiver.Begin(100,42); Check(receiver.AcceptCapabilities(1),"restart after wrong recipient");
    Check(Apply(Control(pv::Status::NoParty,5),100) == Applied::Updated,"restore no-party fixture");
    Check(receiver.BeginSync(1,1000) && receiver.PendingQuery() == 1,"query admission");
    Check(!receiver.BeginSync(2,1000),"parallel query accepted");
    auto reply = Full(6); reply.requestId = 2;
    Check(Apply(reply,100) == Applied::UnmatchedReply && receiver.PendingQuery() == 1,"unmatched reply cleared query");
    reply.requestId = 1;
    Check(Apply(reply,100) == Applied::Updated && !receiver.PendingQuery(),"matching query did not finish");
    Check(!receiver.BeginSync(1,1000) && receiver.BeginSync(2,1000),"query id reused");
    Check(Apply(Control(pv::Status::Unavailable,8),100) == Applied::Updated,"push during query");
    reply.serial = 7; reply.requestId = 2;
    Check(Apply(reply,100) == Applied::Stale && !receiver.PendingQuery() && !receiver.UsableRoster(),"stale reply unblocked stale roster");
    Check(receiver.BeginSync(3,1000) && !receiver.CancelSync(2) && receiver.CancelSync(3),"query cancel identity");
    reply.serial = 9; reply.requestId = 3;
    Check(Apply(reply,100) == Applied::UnmatchedReply && !receiver.UsableRoster(),"late canceled query accepted");
    receiver.Begin(101,42); Check(!receiver.HasCachedRoster(),"reconnect inherited roster");
    Check(receiver.AcceptCapabilities(1),"reconnect negotiation");
    Check(Apply(Full(99),100) == Applied::WrongConnection,"old instance replay after reconnect");
    Check(Apply(Full(1),101) == Applied::Updated,"new instance serial did not reset");
    receiver.Begin(0,42); Check(!receiver.AcceptCapabilities(1) && !receiver.UsableRoster(),"invalid connection inherited authority");
    receiver.Begin(102); Check(receiver.AcceptCapabilities(1),"fresh login cannot learn viewer");
    Check(Apply(Full(1),102) == Applied::Updated && receiver.ViewerIsEffectiveLeader(),"first view did not bind viewer");
    wrong.serial = 2;
    Check(Apply(wrong,102) == Applied::Malformed && receiver.Failed() && receiver.EffectiveLeader() == 0,"viewer rebound on same connection");
    receiver.Begin(102,42); Check(receiver.AcceptCapabilities(1),"restart after rebound attempt");
    Check(Apply(Full(UINT64_MAX),102) == Applied::Updated,"last serial refused");
    Check(Apply(Full(1),102) == Applied::Stale,"serial wrapped on same connection");
    Check(receiver.BeginSync(UINT32_MAX,1000) && receiver.CancelSync(UINT32_MAX) && !receiver.BeginSync(1,1000),"query id wrapped after exhaustion");
    receiver.Begin(103,42); Check(receiver.AcceptCapabilities(1) && receiver.BeginSync(1,1000),"new connection did not reset query ids");
}
void QueryFailures() {
    using Applied = pv::Receiver::Applied; pv::Receiver receiver;
    const auto start = [&] {
        receiver.Begin(200,42); Check(receiver.AcceptCapabilities(1),"query failure setup");
        Check(receiver.Apply(Full(1),200,1000) == Applied::Updated,"query failure roster setup");
    };
    for (bool wrongViewer : {false,true}) {
        start(); Check(receiver.BeginSync(1,2000),"query admission for malformed reply");
        auto malformed = Full(2); malformed.requestId = 1;
        if (wrongViewer) malformed.viewer = 43; else malformed.members.clear();
        Check(receiver.Apply(malformed,200,2001) == Applied::Malformed,"matching malformed reply accepted");
        Check(receiver.Failed() && !receiver.PendingQuery() && !receiver.UsableRoster() &&
              !receiver.BeginSync(2,2002),"malformed matching reply wedged a live query");
    }
    start(); Check(receiver.BeginSync(1,2000),"decode failure query setup");
    const auto bytes = Bytes(Full());
    Check(receiver.ApplyBytes(bytes.data(),bytes.size() - 1,199,2001) == Applied::WrongConnection &&
          receiver.PendingQuery() == 1 && !receiver.Failed(),"old socket malformed bytes affected current query");
    Check(receiver.ApplyBytes(bytes.data(),bytes.size() - 1,200,2001) == Applied::Malformed,"malformed wire not routed through receiver");
    Check(receiver.Failed() && !receiver.PendingQuery(),"wire decode failure left a pending query");
    start(); Check(receiver.BeginSync(1,2000),"timeout setup");
    Check(!receiver.Expire(6999),"query expired before equality");
    auto late = Full(2); late.requestId = 1;
    Check(receiver.Apply(late,200,7000) == Applied::UnmatchedReply,"late reply accepted before timer pump");
    Check(!receiver.PendingQuery() && !receiver.Failed() && !receiver.UsableRoster() && receiver.HasCachedRoster(),"timeout state");
    Check(receiver.BeginSync(2,7001),"Refresh cannot recover after timeout");
    late.serial = 99;
    Check(receiver.Apply(late,200,7002) == Applied::UnmatchedReply && receiver.PendingQuery() == 2 &&
          !receiver.UsableRoster(),"superseded high-serial reply cleared newer query");
    auto oldPush = late; oldPush.requestId = 0; oldPush.serial = 2;
    Check(receiver.Apply(oldPush,200,7002) == Applied::Updated && receiver.PendingQuery() == 2 &&
          receiver.UsableRoster(),"superseded read push did not preserve latest query");
    auto unavailable = Control(pv::Status::Unavailable,3); unavailable.requestId = 2;
    Check(receiver.Apply(unavailable,200,7002) == Applied::Updated && !receiver.PendingQuery(),"Unavailable did not finish query");
    Check(receiver.BeginSync(3,7003),"NoParty query setup");
    auto noParty = Control(pv::Status::NoParty,4); noParty.requestId = 3;
    Check(receiver.Apply(noParty,200,7004) == Applied::Updated && !receiver.PendingQuery() && receiver.KnownNoParty(),"NoParty did not finish query");
    Check(receiver.BeginSync(4,8000) && receiver.Expire(7999),"backward clock not failed closed");
    Check(!receiver.BeginSync(5,UINT64_MAX - 4999) && receiver.Failed(),"deadline addition overflow");
}
void RefusalFence() {
    using Applied = pv::Receiver::Applied;
    pv::Receiver client; client.Begin(301,42); Check(client.AcceptCapabilities(1),"fence capability setup");
    Check(client.Apply(Full(1),301,1000) == Applied::Updated && client.BeginSync(1,1001),"fence query setup");
    // A newer refused push fences the queued query: it must complete that id.
    auto refusal = Control(pv::Status::Unavailable,3); refusal.requestId = 1;
    Check(client.Apply(refusal,301,1002) == Applied::Updated && !client.PendingQuery() &&
          !client.UsableRoster() && client.HasCachedRoster(),"refused push fence left the query waiting");
    auto canceled = Full(2); canceled.requestId = 1;
    Check(client.Apply(canceled,301,1003) == Applied::UnmatchedReply,"fenced query restored stale roster");
    Check(client.BeginSync(2,2001),"refused push prevented Refresh");
}
pv::Vitals HealthSample() {
    pv::Vitals value; value.party = value.generation = UINT64_MAX;
    value.viewSerial = value.serial = 1;
    value.members = {{42,UINT64_MAX,UINT64_MAX - 7,50,100,0,0,false}}; return value;
}
std::vector<uint8_t> VitalsBytes(const pv::Vitals& value) {
    std::vector<uint8_t> bytes; Check(pv::Encode(value,bytes),"vitals encode"); return bytes;
}
void VitalsCases() {
    static_assert(pv::VitalsHeaderBytes == 35 && pv::VitalsMemberBytes == 41 && pv::MaxVitalsBytes == 322,"vitals bounds");
    const auto sample = HealthSample(); const auto bytes = VitalsBytes(sample);
    std::vector<uint8_t> golden(76,0); golden[0] = 1;
    std::fill(golden.begin() + 2,golden.begin() + 18,uint8_t(0xff));
    golden[18] = golden[26] = golden[34] = 1; golden[35] = 42;
    std::fill(golden.begin() + 43,golden.begin() + 51,uint8_t(0xff));
    golden[51] = 0xf8; std::fill(golden.begin() + 52,golden.begin() + 59,uint8_t(0xff));
    golden[59] = 50; golden[63] = 100;
    Check(bytes == golden,"independent vitals LE golden");
    pv::Vitals decoded;
    Check(pv::Decode(bytes.data(),bytes.size(),decoded) && VitalsBytes(decoded) == bytes,"vitals roundtrip");
    auto maximum = sample;
    for (unsigned i = 1; i < 7; ++i) maximum.members.push_back({42 + i,UINT64_MAX - i,UINT64_MAX - i - 7,50,100,0,0,false});
    const auto maximumBytes = VitalsBytes(maximum); Check(maximumBytes.size() == 322,"max vitals packet");
    for (std::size_t size = 0; size < maximumBytes.size(); ++size) {
        auto output = sample; const auto before = VitalsBytes(output);
        Check(!pv::Decode(maximumBytes.data(),size,output),"vitals truncation accepted");
        Check(VitalsBytes(output) == before,"failed vitals decode changed output");
    }
    auto trailing = bytes; trailing.push_back(0);
    Check(!pv::Decode(trailing.data(),trailing.size(),decoded),"vitals trailing bytes");
    auto bad = bytes; bad[75] = 2;
    Check(!pv::Decode(bad.data(),bad.size(),decoded),"noncanonical shield flag");
    bad = bytes; std::fill(bad.begin() + 59,bad.begin() + 63,uint8_t(0xff));
    Check(!pv::Decode(bad.data(),bad.size(),decoded),"negative HP bit pattern accepted");
    bad = bytes; bad[34] = 8;
    Check(!pv::Decode(bad.data(),bad.size(),decoded),"vitals member cap");
    for (int kind = 0; kind < 7; ++kind) {
        auto invalid = sample;
        switch (kind) {
        case 0: invalid.members[0].hp = -1; break;
        case 1: invalid.members[0].maxHp = 0; break;
        case 2: invalid.members[0].hp = 101; break;
        case 3: invalid.members[0].shield = invalid.members[0].maxShield = 1; break;
        case 4: invalid.members[0].presenceSeq = 0; break;
        case 5: invalid.members.push_back(invalid.members[0]); break;
        case 6: invalid.viewSerial = 0; break;
        }
        Check(!pv::Valid(invalid),"invalid vitals DTO");
        std::vector<uint8_t> output{1,4,1};
        Check(!pv::Encode(invalid,output) && output == std::vector<uint8_t>({1,4,1}),"invalid vitals encode changed output");
    }
    auto shield = sample; shield.members[0].shieldAvailable = true;
    shield.members[0].shield = 10; shield.members[0].maxShield = 20;
    Check(pv::Decode(VitalsBytes(shield).data(),VitalsBytes(shield).size(),decoded),"valid shield sample");
    using Applied = pv::VitalsReceiver::Applied;
    pv::Receiver roster; pv::VitalsReceiver health;
    roster.Begin(400,42); Check(roster.AcceptCapabilities(1),"vitals roster negotiation");
    Check(roster.Apply(Full(1),400,1000) == pv::Receiver::Applied::Updated,"vitals roster setup");
    Check(health.Apply(sample,roster,399) == Applied::WrongConnection,"old connection vitals accepted");
    Check(health.Apply(sample,roster,400) == Applied::Updated && health.Find(42,roster)->hp == 50,"vitals apply");
    auto next = sample; next.members[0].hp = 60;
    Check(health.Apply(next,roster,400) == Applied::Stale && health.Find(42,roster)->hp == 50,"old sample overwritten");
    next.serial = 2; ++next.members[0].presenceSeq;
    Check(health.Apply(next,roster,400) == Applied::Stale && health.Find(42,roster)->hp == 50,"wrong binding seq overwritten");
    --next.members[0].presenceSeq;
    Check(health.Apply(next,roster,400) == Applied::Updated && health.Find(42,roster)->hp == 60,"fresh HP update");
    auto rebound = Full(2); ++rebound.members[0].presenceSeq;
    Check(roster.Apply(rebound,400,1001) == pv::Receiver::Applied::Updated && !health.Find(42,roster),"rebind kept old HP known");
    Check(health.Apply(next,roster,400) == Applied::Stale && !health.Find(42,roster),"old roster vitals after rebind");
    next.viewSerial = 2;
    Check(health.Apply(next,roster,400) == Applied::Stale,"retagged old presence vitals accepted");
    ++next.members[0].presenceSeq; next.serial = 1;
    Check(health.Apply(next,roster,400) == Applied::Updated,"new binding vitals refused");
    auto unknown = next; unknown.serial = 2; unknown.members.clear();
    Check(health.Apply(unknown,roster,400) == Applied::Updated && !health.Find(42,roster),"empty full HP did not clear known sample");
    Check(roster.Apply(Control(pv::Status::Unavailable,3),400,1002) == pv::Receiver::Applied::Updated,"vitals unavailable setup");
    Check(health.Apply(next,roster,400) == Applied::Stale && !health.Find(42,roster),"HP made unavailable roster usable");
    Check(roster.Apply(Full(4),400,1003) == pv::Receiver::Applied::Updated,"vitals recovery setup");
    next.viewSerial = 4; next.members[0].presenceSeq = UINT64_MAX - 7;
    Check(health.Apply(next,roster,400) == Applied::Updated,"HP recovery");
    Check(roster.BeginSync(1,1004),"malformed HP pending query setup");
    next.members[0].maxHp = 0;
    Check(health.Apply(next,roster,400) == Applied::Malformed && roster.Failed() &&
          !roster.PendingQuery() && !health.Find(42,roster),"malformed HP did not close freshness state");
}
void VitalsWireFailures() {
    using Applied = pv::VitalsReceiver::Applied;
    pv::Receiver roster; pv::VitalsReceiver health;
    const auto sample = HealthSample(); const auto bytes = VitalsBytes(sample);
    const auto start = [&] {
        roster.Begin(500,42);
        Check(roster.AcceptCapabilities(1),"HP wire setup negotiation");
        Check(roster.Apply(Full(1),500,1000) == pv::Receiver::Applied::Updated,"HP wire setup roster");
        Check(health.ApplyBytes(bytes.data(),bytes.size(),roster,500) == Applied::Updated &&
              health.Find(42,roster) && health.Find(42,roster)->hp == 50,"HP wire setup sample");
        Check(roster.BeginSync(1,1001),"HP wire setup pending query");
    };
    const auto reject = [&](const void* data,std::size_t size) {
        start();
        Check(health.ApplyBytes(data,size,roster,500) == Applied::Malformed,"malformed HP bytes accepted");
        Check(roster.Failed() && !roster.Negotiated() && !roster.PendingQuery() &&
              !roster.UsableRoster() && !health.Find(42,roster),"malformed HP bytes kept usable state or query");
        Check(health.ApplyBytes(bytes.data(),bytes.size(),roster,500) == Applied::Malformed &&
              !health.Find(42,roster),"valid HP bytes revived failed connection");
    };
    for (std::size_t size = 0; size < bytes.size(); ++size) reject(bytes.data(),size);
    reject(nullptr,bytes.size());
    auto malformed = bytes; malformed[75] = 2; reject(malformed.data(),malformed.size());
    malformed = bytes; malformed.push_back(0); reject(malformed.data(),malformed.size());
    start();
    for (uint64_t connection : {uint64_t(0),uint64_t(499)}) {
        Check(health.ApplyBytes(nullptr,bytes.size(),roster,connection) == Applied::WrongConnection &&
              roster.PendingQuery() == 1 && !roster.Failed() && health.Find(42,roster),"old HP socket invalidated current state");
    }
    auto fresh = sample; fresh.serial = 2; fresh.members[0].hp = 75;
    const auto freshBytes = VitalsBytes(fresh);
    Check(health.ApplyBytes(freshBytes.data(),freshBytes.size(),roster,500) == Applied::Updated &&
          health.Find(42,roster)->hp == 75 && roster.PendingQuery() == 1,"valid HP bytes disturbed roster query");
    roster.Begin(501,42);
    Check(health.ApplyBytes(bytes.data(),bytes.size(),roster,501) == Applied::Malformed &&
          roster.Failed(),"HP bytes before capability accepted");
    Check(roster.AcceptCapabilities(1) == false,"HP order failure revived capability");
}
}
int main() {
    try { Codec(); Freshness(); QueryFailures(); RefusalFence(); VitalsCases(); VitalsWireFailures(); std::printf("party-view wire/client state: %u checks PASS\n",checks); return 0; }
    catch (const std::exception& error) { std::fprintf(stderr,"FAIL %s after %u checks\n",error.what(),checks); return 1; }
}
