#include "PartyAuthorityBoundCodec.h"
#include "PartyAuthorityCapabilities.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>

namespace pb = mmo::services::partybound;
using mmo::services::PartyRpcStatus;
namespace {
unsigned checks=0;
void Check(bool value,int line)
{ ++checks; if (!value) { std::fprintf(stderr,"FAIL bound codec line %d\n",line); std::exit(1); } }
#define CHECK(x) Check(bool(x),__LINE__)
constexpr uint64_t Max=UINT64_MAX, SignedMax=UINT64_C(0x7fffffffffffffff);
using DR=pb::DomainResult;
using Op=mmo::core::partyauth::Op;
pb::Mutation Mutation(Op op=Op::Invite)
{
    pb::Mutation v{1,{2,3,4,5},6,{op,0,0,8}};
    if (op==Op::Invite || op==Op::Kick || op==Op::Delegate) v.body.target=7;
    if (op==Op::Accept || op==Op::Decline) v.body.inviteId=7;
    return v;
}
pb::Grant Grant() { return {9,10,{2,11,12,13,14,15},{3,16,17,18,19,20}}; }
pb::Summary Summary() { return {DR::LeaseExpired,true,9,10,11,12,true}; }
pb::Message Canary() { return pb::PresenceResult{PartyRpcStatus::Ok,{99,98,97,96},pb::PresenceReceipt{DR::BindingMismatch,0,false,false}}; }
bool Same(const pb::Message& a,const pb::Message& b)
{
    return std::visit([&](const auto& x) {
        using T=std::decay_t<decltype(x)>; const auto* y=std::get_if<T>(&b); if (!y) return false;
        if constexpr (std::is_same_v<T,pb::Mutation>) return pb::SameMutation(x,*y);
        else if constexpr (std::is_same_v<T,pb::GrantRequest>) return pb::SameGrantRequest(x,*y);
        else if constexpr (std::is_same_v<T,pb::AuthorizeRequest>) return pb::SameAuthorizeRequest(x,*y);
        else if constexpr (std::is_same_v<T,pb::PresenceClaim>) return pb::SamePresenceClaim(x,*y);
        else if constexpr (std::is_same_v<T,pb::MutationResult>) return x.status==y->status && pb::SameMutation(x.mutation,y->mutation) && x.outcome.has_value()==y->outcome.has_value() && (!x.outcome || pb::SameSummary(*x.outcome,*y->outcome));
        else if constexpr (std::is_same_v<T,pb::GrantResult>) return x.status==y->status && pb::SameGrantRequest(x.query,y->query) && x.result==y->result && x.grant.has_value()==y->grant.has_value() && (!x.grant || pb::SameGrant(*x.grant,*y->grant));
        else if constexpr (std::is_same_v<T,pb::AuthorizeResult>) return x.status==y->status && pb::SameAuthorizeRequest(x.authorization,y->authorization) && x.result==y->result;
        else return x.status==y->status && pb::SamePresenceClaim(x.claim,y->claim) && x.receipt.has_value()==y->receipt.has_value() && (!x.receipt || pb::SamePresenceReceipt(*x.receipt,*y->receipt));
    },a);
}
template<class Fn> bool Throws(Fn fn)
{ try { fn(); } catch (const std::invalid_argument&) { return true; } return false; }
void Invalid(const pb::Message& value)
{ CHECK(!pb::Valid(value)); CHECK(Throws([&] { (void)pb::Encode(value); })); }
void Reject(uint16_t type,const std::vector<uint8_t>& bytes)
{ auto output=Canary(); CHECK(!pb::Decode(type,bytes,output)); CHECK(Same(output,Canary())); }
void RoundTrip(const pb::Message& value)
{
    CHECK(pb::Valid(value)); const auto bytes=pb::Encode(value); auto output=Canary();
    CHECK(pb::Decode(pb::TypeOf(value),bytes,output)); CHECK(Same(output,value)); CHECK(pb::Encode(output)==bytes);
}
std::vector<uint8_t> Hex(const char* text)
{
    std::vector<uint8_t> out; unsigned value=0,nibbles=0;
    for (const char* p=text; *p; ++p) {
        if (*p==' ') continue;
        const unsigned digit=*p>='0' && *p<='9' ? unsigned(*p-'0') : unsigned(*p-'a'+10);
        CHECK(digit<16); value=value*16+digit;
        if (++nibbles==2) { out.push_back(static_cast<uint8_t>(value)); nibbles=0; value=0; }
    }
    CHECK(nibbles==0); return out;
}
std::vector<uint8_t> Join(std::vector<uint8_t> a,const std::vector<uint8_t>& b)
{ a.insert(a.end(),b.begin(),b.end()); return a; }
void GoldenAndMalformed()
{
    const auto mutation=Hex("02000000 0100000000000000 0200000000000000 0300000000000000 0400000000000000 0500000000000000 0600000000000000 01 0700000000000000 0000000000000000 0800000000000000");
    const auto query=Hex("02000000 0100000000000000 0200000000000000 0300000000000000");
    const auto grant=Hex("0900000000000000 0a00000000000000 0200000000000000 0b00000000000000 0c00000000000000 0d00000000000000 0e00000000000000 0f00000000000000 0300000000000000 1000000000000000 1100000000000000 1200000000000000 1300000000000000 1400000000000000");
    const auto authorization=Join(Hex("02000000 0100000000000000"),grant);
    const auto claim=Hex("02000000 0100000000000000 0200000000000000 0300000000000000 0400000000000000");
    const pb::GrantRequest q{1,2,3}; const pb::AuthorizeRequest a{1,Grant()}; const pb::PresenceClaim c{1,2,3,4};
    const std::vector<std::pair<pb::Message,std::vector<uint8_t>>> examples{
        {Mutation(),mutation},
        {pb::MutationResult{PartyRpcStatus::Unauthorized,Mutation(),{}},Join(mutation,Hex("0100"))},
        {pb::MutationResult{PartyRpcStatus::Ok,Mutation(),Summary()},Join(mutation,Hex("0000 1e 01 0900000000000000 0a00000000000000 0b00000000000000 0c00000000000000 01"))},
        {q,query},
        {pb::GrantResult{PartyRpcStatus::Unavailable,q,{},{}},Join(query,Hex("0200"))},
        {pb::GrantResult{PartyRpcStatus::Ok,q,DR::RecipientUnbound,{}},Join(query,Hex("0000 21"))},
        {pb::GrantResult{PartyRpcStatus::Ok,q,DR::Ok,Grant()},Join(Join(query,Hex("0000 00")),grant)},
        {a,authorization},
        {pb::AuthorizeResult{PartyRpcStatus::Unauthorized,a,{}},Join(authorization,Hex("0100"))},
        {pb::AuthorizeResult{PartyRpcStatus::Ok,a,DR::TransferDeadline},Join(authorization,Hex("0000 24"))},
        {c,claim},
        {pb::PresenceResult{PartyRpcStatus::Unavailable,c,{}},Join(claim,Hex("0200"))},
        {pb::PresenceResult{PartyRpcStatus::Ok,c,pb::PresenceReceipt{DR::Ok,5,false,true}},Join(claim,Hex("0000 00 0500000000000000 00 01"))},
        {pb::PresenceResult{PartyRpcStatus::Ok,c,pb::PresenceReceipt{DR::BindingMismatch,0,false,false}},Join(claim,Hex("0000 1f 0000000000000000 00 00"))}
    };
    const std::size_t sizes[]{77,79,114,28,30,31,143,124,126,127,36,38,49,49};
    for (std::size_t i=0;i<examples.size();++i) {
        const auto& value=examples[i].first; const auto& bytes=examples[i].second;
        CHECK(bytes.size()==sizes[i]); CHECK(pb::Encode(value)==bytes); RoundTrip(value);
        const auto type=pb::TypeOf(value); CHECK(type==208+value.index());
        for (std::size_t n=0;n<bytes.size();++n) Reject(type,{bytes.begin(),bytes.begin()+n});
        auto bad=bytes; bad.push_back(0); Reject(type,bad); bad.resize(1024,0); Reject(type,bad); bad.push_back(0); Reject(type,bad);
        for (unsigned offset=0;offset<4;++offset) { bad=bytes; bad[offset]^=0x80; Reject(type,bad); }
        for (uint16_t wrong : {uint16_t{0},uint16_t{200},uint16_t{205},uint16_t{206},uint16_t{207},uint16_t{216},uint16_t{65535}}) Reject(wrong,bytes);
        auto cap=mmo::services::PartyCapabilityMessage{mmo::services::PartyCapabilityRequest{1,1,2}};
        CHECK(!mmo::services::DecodePartyCapability(206,bytes,cap));
        CHECK(!mmo::services::DecodePartyCapability(207,bytes,cap));
        auto old=mmo::services::PartyRpcMessage{mmo::services::PartyGrantRequest{1,2,3}};
        CHECK(!mmo::services::DecodePartyRpc(type,bytes,old));
    }
    auto raw=mutation; raw[52]=7; Reject(208,raw); raw[52]=255; Reject(208,raw);
    // Unknown / noncanonical discriminants must never select a shorter legal body.
    for (auto pair : {std::pair<uint16_t,std::vector<uint8_t>>{uint16_t{209},examples[2].second},{uint16_t{211},examples[6].second},{uint16_t{213},examples[9].second},{uint16_t{215},examples[12].second}}) {
        const std::size_t status=pair.first==209 ? 77 : pair.first==211 ? 28 : pair.first==213 ? 124 : 36;
        for (uint32_t v=0;v<=65535;++v) {
            auto bad=pair.second; bad[status]=static_cast<uint8_t>(v); bad[status+1]=static_cast<uint8_t>(v>>8);
            if (v!=0) Reject(pair.first,bad);
        }
        for (unsigned v=37;v<=255;++v) { auto bad=pair.second; bad[status+2]=static_cast<uint8_t>(v); Reject(pair.first,bad); }
    }
    for (unsigned v=2;v<=255;++v) {
        auto bad=examples[2].second; bad[80]=static_cast<uint8_t>(v); Reject(209,bad);
        bad=examples[2].second; bad[113]=static_cast<uint8_t>(v); Reject(209,bad);
        bad=examples[12].second; bad[47]=static_cast<uint8_t>(v); Reject(215,bad);
        bad=examples[12].second; bad[48]=static_cast<uint8_t>(v); Reject(215,bad);
    }
    for (uint16_t type=208;type<=215;++type) {
        Reject(type,mmo::services::EncodePartyCapability(mmo::services::PartyCapabilityRequest{1,1,2}));
        Reject(type,mmo::services::EncodePartyRpc(mmo::services::PartyGrantRequest{1,2,3}));
    }
}
void ValidationAndBoundaries()
{
    for (unsigned op=0;op<=6;++op) {
        auto m=Mutation(static_cast<Op>(op)); RoundTrip(m);
        if (op==0 || op==4) { m.body.target=1; Invalid(m); m.body.target=0; m.body.inviteId=1; Invalid(m); }
        else if (op==1 || op==5 || op==6) { m.body.inviteId=1; Invalid(m); m.body.inviteId=0; m.body.target=0; Invalid(m); m.body.target=-1; Invalid(m); }
        else { m.body.target=1; Invalid(m); m.body.target=0; m.body.inviteId=0; Invalid(m); }
    }
    for (auto invalidWorld : {uint64_t{0},SignedMax+1,Max}) {
        auto m=Mutation(); m.world=invalidWorld; Invalid(m);
        Invalid(pb::GrantRequest{invalidWorld,2,3}); Invalid(pb::AuthorizeRequest{invalidWorld,Grant()}); Invalid(pb::PresenceClaim{invalidWorld,2,3,4});
    }
    auto m=Mutation(); m.world=SignedMax; m.who={static_cast<int64_t>(SignedMax),Max,Max-1,Max-2};
    m.requestId=Max-3; m.body.target=static_cast<int64_t>(SignedMax); m.body.expectedGeneration=Max;
    RoundTrip(m);
    // Full-width little endian/sign boundary bytes are independently observable.
    const auto bytes=pb::Encode(m); CHECK(bytes[11]==0x7f && bytes[19]==0x7f);
    CHECK(bytes[20]==0xff && bytes[27]==0xff && bytes[28]==0xfe && bytes[36]==0xfd && bytes[44]==0xfc);
    for (unsigned offset : {4U,12U,53U}) { auto bad=bytes; bad[offset+7]|=0x80; Reject(208,bad); }
    for (unsigned offset : {20U,28U,36U,44U}) { auto bad=bytes; std::fill(bad.begin()+offset,bad.begin()+offset+8,uint8_t{0}); Reject(208,bad); }
    for (unsigned which=0;which<4;++which) {
        auto changed=m;
        if (which==0) --changed.who.leaseEpoch; else if (which==1) --changed.who.sessionGeneration;
        else if (which==2) --changed.who.presenceSeq; else --changed.requestId;
        CHECK(!pb::SameMutation(m,changed)); RoundTrip(changed);
    }
    auto grant=Grant(); grant.party=static_cast<int64_t>(SignedMax); grant.partyGeneration=Max;
    grant.sender={static_cast<int64_t>(SignedMax),Max,Max,Max,Max,Max}; grant.recipient=grant.sender;
    --grant.recipient.boot; // Same character need not have identical sides syntactically.
    RoundTrip(pb::AuthorizeRequest{SignedMax,grant});
    auto raw=pb::Encode(pb::AuthorizeRequest{1,Grant()});
    for (unsigned offset : {12U,20U,28U,36U,44U,52U,60U,68U,76U,84U,92U,100U,108U,116U}) {
        auto bad=raw; std::fill(bad.begin()+offset,bad.begin()+offset+8,uint8_t{0}); Reject(212,bad);
    }
    for (unsigned offset : {12U,28U,76U}) { auto bad=raw; bad[offset+7]=0x80; Reject(212,bad); }
    const pb::GrantRequest query{1,2,3}; const pb::AuthorizeRequest a{1,Grant()};
    for (unsigned result=0;result<=36;++result) {
        const auto domain=static_cast<DR>(result);
        RoundTrip(pb::MutationResult{PartyRpcStatus::Ok,Mutation(),pb::Summary{domain,false,0,0,0,0,false}});
        RoundTrip(pb::AuthorizeResult{PartyRpcStatus::Ok,a,domain});
        RoundTrip(pb::GrantResult{PartyRpcStatus::Ok,query,domain,result==0 ? std::optional<pb::Grant>{Grant()} : std::nullopt});
    }
    Invalid(pb::MutationResult{PartyRpcStatus::Ok,Mutation(),{}});
    Invalid(pb::MutationResult{PartyRpcStatus::Unauthorized,Mutation(),Summary()});
    Invalid(pb::MutationResult{PartyRpcStatus::Ok,Mutation(),pb::Summary{DR::Ok,false,-1,0,0,0,false}});
    Invalid(pb::GrantResult{PartyRpcStatus::Ok,query,{},{}});
    Invalid(pb::GrantResult{PartyRpcStatus::Ok,query,DR::Ok,{}});
    Invalid(pb::GrantResult{PartyRpcStatus::Ok,query,DR::PeerUnauthorized,Grant()});
    Invalid(pb::GrantResult{PartyRpcStatus::Unauthorized,query,DR::Ok,Grant()});
    Invalid(pb::GrantResult{PartyRpcStatus::Ok,{1,3,2},DR::Ok,Grant()});
    Invalid(pb::AuthorizeResult{PartyRpcStatus::Ok,a,{}});
    Invalid(pb::AuthorizeResult{PartyRpcStatus::Unavailable,a,DR::Ok});
    for (auto status : {PartyRpcStatus::Unauthorized,PartyRpcStatus::Unavailable}) {
        RoundTrip(pb::MutationResult{status,Mutation(),{}}); RoundTrip(pb::GrantResult{status,query,{},{}});
        RoundTrip(pb::AuthorizeResult{status,a,{}}); RoundTrip(pb::PresenceResult{status,{1,2,3,4},{}});
    }
}
void ReceiptCrossProductAndProperties()
{
    const pb::PresenceClaim claim{1,2,3,4}; RoundTrip(claim);
    for (unsigned result=0;result<=255;++result) for (uint64_t seq : {uint64_t{0},uint64_t{1},Max})
        for (bool replayed : {false,true}) for (bool grace : {false,true}) {
            const pb::PresenceReceipt receipt{static_cast<DR>(result),seq,replayed,grace};
            const bool valid=result<=36 && (result==0 ? seq!=0 && !(replayed && grace) : seq==0 && !replayed && !grace);
            const pb::PresenceResult response{PartyRpcStatus::Ok,claim,receipt};
            CHECK(pb::Valid(receipt)==valid); CHECK(pb::Valid(response)==valid);
            if (valid) RoundTrip(response); else Invalid(response);
            // Build malformed wire without asking the encoder to represent an invalid DTO.
            auto bytes=pb::Encode(claim); bytes.push_back(0); bytes.push_back(0); bytes.push_back(static_cast<uint8_t>(result));
            for (unsigned i=0;i<8;++i) bytes.push_back(static_cast<uint8_t>(seq>>(8*i)));
            bytes.push_back(replayed); bytes.push_back(grace);
            auto out=Canary(); CHECK(pb::Decode(215,bytes,out)==valid); if (!valid) CHECK(Same(out,Canary()));
        }
    Invalid(pb::PresenceResult{PartyRpcStatus::Ok,claim,{}});
    Invalid(pb::PresenceResult{PartyRpcStatus::Unauthorized,claim,pb::PresenceReceipt{DR::BindingMismatch,0,false,false}});
    std::mt19937_64 random(0x208215);
    for (unsigned i=0;i<2500;++i) {
        auto m=Mutation(static_cast<Op>(i%7)); m.world=(random()&SignedMax)|1;
        m.who={static_cast<int64_t>((random()&SignedMax)|1),random()|1,random()|1,random()|1};
        m.requestId=random()|1; m.body.expectedGeneration=random(); RoundTrip(m);
        RoundTrip(pb::MutationResult{PartyRpcStatus::Ok,m,pb::Summary{static_cast<DR>(i%37),bool(i%2),static_cast<int64_t>(random()&SignedMax),random(),random(),random(),bool(i%3)}});
        const pb::PresenceClaim c{m.world,m.who.actor,m.who.leaseEpoch,m.who.sessionGeneration};
        RoundTrip(pb::PresenceResult{PartyRpcStatus::Ok,c,pb::PresenceReceipt{DR::Ok,random()|1,bool(i%2),false}});
        auto changed=c; ++changed.sessionGeneration; CHECK(!pb::SamePresenceClaim(c,changed));
    }
}
} // namespace
int main()
{
    GoldenAndMalformed(); ValidationAndBoundaries(); ReceiptCrossProductAndProperties();
    std::printf("party_authority_bound_codec_tests: %u checks PASS (schema2 syntax only; no session, DAL or authority)\n",checks);
}
