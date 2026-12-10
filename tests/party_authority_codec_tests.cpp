#include "PartyAuthorityCodec.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>

using namespace mmo::services;
namespace pa = mmo::core::partyauth;
namespace {
unsigned checks = 0;
void Check(bool value,int line)
{ ++checks; if (!value) { std::fprintf(stderr,"FAIL party authority codec line %d\n",line); std::exit(1); } }
#define CHECK(x) Check(bool(x),__LINE__)
constexpr uint64_t Max = std::numeric_limits<uint64_t>::max();
constexpr int64_t SignedMax = std::numeric_limits<int64_t>::max();

PartyMutation Mutation(pa::Op op = pa::Op::Invite)
{
    PartyMutation v; v.world = 1; v.actorLeaseEpoch = 9; v.request = {2,3,4}; v.body = {op,0,0,6};
    if (op == pa::Op::Invite || op == pa::Op::Kick || op == pa::Op::Delegate) v.body.target = 5;
    if (op == pa::Op::Accept || op == pa::Op::Decline) v.body.inviteId = 5;
    return v;
}
pa::Grant Grant()
{ return pa::Grant{7,8,{2,9,10},{3,11,12}}; }
bool Same(const PartyRpcMessage& a,const PartyRpcMessage& b)
{
    return std::visit([&b](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        const auto* y = std::get_if<T>(&b); if (!y) return false;
        if constexpr (std::is_same_v<T,PartyMutation>) return SamePartyMutation(x,*y);
        else if constexpr (std::is_same_v<T,PartyMutationResult>)
            return x.status == y->status && SamePartyMutation(x.mutation,y->mutation) &&
                x.outcome.has_value() == y->outcome.has_value() && (!x.outcome || SamePartyMutationSummary(*x.outcome,*y->outcome));
        else if constexpr (std::is_same_v<T,PartyGrantRequest>) return SamePartyGrantRequest(x,*y);
        else if constexpr (std::is_same_v<T,PartyGrantResult>)
            return x.status == y->status && SamePartyGrantRequest(x.query,y->query) &&
                x.grant.has_value() == y->grant.has_value() && (!x.grant || SamePartyGrant(*x.grant,*y->grant));
        else if constexpr (std::is_same_v<T,PartyAuthorizeRequest>) return SamePartyAuthorizeRequest(x,*y);
        else return x.status == y->status && SamePartyAuthorizeRequest(x.authorization,y->authorization) && x.result == y->result;
    },a);
}
PartyRpcMessage Canary() { return PartyGrantRequest{91,92,93}; }
void Reject(uint16_t type,const std::vector<uint8_t>& bytes)
{
    auto output = Canary();
    CHECK(!DecodePartyRpc(type,bytes,output));
    CHECK(Same(output,Canary()));
}
void EncodeReject(const PartyRpcMessage& message)
{
    CHECK(!ValidPartyRpc(message));
    bool rejected = false;
    try { (void)EncodePartyRpc(message); }
    catch (const std::invalid_argument&) { rejected = true; }
    CHECK(rejected);
}
void RoundTrip(const PartyRpcMessage& message,uint16_t type,std::size_t size)
{
    CHECK(ValidPartyRpc(message)); CHECK(PartyRpcTypeOf(message) == type);
    const auto bytes = EncodePartyRpc(message); CHECK(bytes.size() == size);
    auto output = Canary(); CHECK(DecodePartyRpc(type,bytes,output));
    CHECK(Same(message,output)); CHECK(EncodePartyRpc(output) == bytes);
    for (std::size_t n = 0; n < bytes.size(); ++n) Reject(type,{bytes.begin(),bytes.begin()+n});
    auto trailing = bytes; trailing.push_back(0); Reject(type,trailing);
    for (unsigned i = 0; i < 4; ++i) { auto bad = bytes; bad[i] ^= 0x80; Reject(type,bad); }
}
std::vector<uint8_t> Hex(const std::string& text)
{
    CHECK(text.size()%2 == 0); std::vector<uint8_t> bytes;
    for (std::size_t i = 0; i < text.size(); i += 2)
        bytes.push_back(uint8_t(std::stoul(text.substr(i,2),nullptr,16)));
    return bytes;
}
void Set64(std::vector<uint8_t>& bytes,std::size_t offset,uint64_t value)
{
    CHECK(offset+8 <= bytes.size());
    for (unsigned i = 0; i < 8; ++i) bytes[offset+i] = uint8_t(value >> (8*i));
}
void Golden()
{
    const auto mutation = Mutation();
    const auto bytes = Hex("01000000" "0100000000000000" "0900000000000000"
        "0200000000000000" "0300000000000000" "0400000000000000" "01"
        "0500000000000000" "0000000000000000" "0600000000000000");
    CHECK(bytes.size() == 69); CHECK(EncodePartyRpc(mutation) == bytes);
    auto out = Canary(); CHECK(DecodePartyRpc(200,bytes,out)); CHECK(SamePartyMutation(std::get<PartyMutation>(out),mutation));
    const PartyGrantRequest query{1,2,3};
    CHECK(EncodePartyRpc(query) == Hex("01000000" "0100000000000000" "0200000000000000" "0300000000000000"));
    const PartyMutationSummary summary{pa::Result::NotMember,true,7,8,9,10,true};
    auto resultBytes = Hex("010000000000");
    resultBytes.insert(resultBytes.end(),bytes.begin()+4,bytes.end());
    const auto summaryBytes = Hex("0401" "0700000000000000" "0800000000000000" "0900000000000000" "0a00000000000000" "01");
    resultBytes.insert(resultBytes.end(),summaryBytes.begin(),summaryBytes.end());
    CHECK(resultBytes.size() == 106);
    CHECK(EncodePartyRpc(PartyMutationResult{PartyRpcStatus::Ok,mutation,summary}) == resultBytes);
    CHECK(EncodePartyRpc(PartyAuthorizeRequest{1,Grant()}) == Hex("01000000"
        "0100000000000000" "0700000000000000" "0800000000000000"
        "0200000000000000" "0900000000000000" "0a00000000000000"
        "0300000000000000" "0b00000000000000" "0c00000000000000"));
}
void ValidCases()
{
    for (unsigned i = 0; i <= 6; ++i) {
        auto mutation = Mutation(pa::Op(i)); RoundTrip(mutation,200,69);
        mutation.world = uint64_t(SignedMax); mutation.actorLeaseEpoch = Max;
        mutation.request = {SignedMax,Max,Max}; mutation.body.expectedGeneration = Max;
        if (mutation.body.target) mutation.body.target = SignedMax;
        if (mutation.body.inviteId) mutation.body.inviteId = Max;
        RoundTrip(mutation,200,69);
        for (unsigned result = 0; result <= 26; ++result)
            RoundTrip(PartyMutationResult{PartyRpcStatus::Ok,mutation,
                      PartyMutationSummary{pa::Result(result),bool(result%2),SignedMax,Max,Max,Max,bool(result%3)}},201,106);
    }
    // A party tombstone may retain its positive id with generation zero.
    RoundTrip(PartyMutationResult{PartyRpcStatus::Ok,Mutation(),PartyMutationSummary{pa::Result::Ok,false,7,0,0,0,false}},201,106);
    RoundTrip(PartyMutationResult{PartyRpcStatus::Ok,Mutation(),PartyMutationSummary{}},201,106);
    auto selfTarget = Mutation(); selfTarget.body.target = selfTarget.request.actor;
    RoundTrip(selfTarget,200,69); // SelfTarget is a business result, not malformed syntax.
    const PartyGrantRequest query{1,2,3};
    RoundTrip(query,202,28);
    RoundTrip(PartyGrantResult{PartyRpcStatus::Ok,query,Grant()},203,94);
    RoundTrip(PartyAuthorizeRequest{1,Grant()},204,76);
    for (unsigned result = 0; result <= 26; ++result)
        RoundTrip(PartyAuthorizeResult{PartyRpcStatus::Ok,{1,Grant()},pa::Result(result)},205,79);
    // Missing membership/presence is a legal *candidate* CurrentGrant response.
    auto candidate = Grant(); candidate.party = 0; candidate.partyGeneration = 0;
    candidate.sender.membershipEpoch = candidate.sender.sessionGeneration = 0;
    candidate.recipient.membershipEpoch = candidate.recipient.sessionGeneration = 0;
    RoundTrip(PartyGrantResult{PartyRpcStatus::Ok,query,candidate},203,94);
    RoundTrip(PartyAuthorizeRequest{1,candidate},204,76);
    RoundTrip(PartyAuthorizeResult{PartyRpcStatus::Ok,{1,candidate},pa::Result::NoSuchParty},205,79);
    auto large = Grant(); large.party = large.sender.id = large.recipient.id = SignedMax;
    large.partyGeneration = large.sender.membershipEpoch = large.sender.sessionGeneration = Max;
    large.recipient.membershipEpoch = large.recipient.sessionGeneration = Max;
    RoundTrip(PartyGrantResult{PartyRpcStatus::Ok,{uint64_t(SignedMax),SignedMax,SignedMax},large},203,94);
    RoundTrip(PartyAuthorizeRequest{uint64_t(SignedMax),large},204,76);
    for (const auto status : {PartyRpcStatus::Unauthorized,PartyRpcStatus::Unavailable}) {
        RoundTrip(PartyMutationResult{status,Mutation(),std::nullopt},201,71);
        RoundTrip(PartyGrantResult{status,query,std::nullopt},203,30);
        RoundTrip(PartyAuthorizeResult{status,{1,Grant()},std::nullopt},205,78);
    }
}
void InvalidCases()
{
    for (const auto world : {uint64_t(0),uint64_t(SignedMax)+1,Max}) {
        auto m = Mutation(); m.world = world; EncodeReject(m);
        EncodeReject(PartyGrantRequest{world,2,3}); EncodeReject(PartyAuthorizeRequest{world,Grant()});
    }
    for (const auto id : {int64_t(0),int64_t(-1),std::numeric_limits<int64_t>::min()}) {
        auto m = Mutation(); m.request.actor = id; EncodeReject(m);
        EncodeReject(PartyGrantRequest{1,id,3}); EncodeReject(PartyGrantRequest{1,2,id});
        auto grant = Grant(); grant.sender.id = id; EncodeReject(PartyAuthorizeRequest{1,grant});
        grant = Grant(); grant.recipient.id = id; EncodeReject(PartyAuthorizeRequest{1,grant});
    }
    { auto m = Mutation(); m.actorLeaseEpoch = 0; EncodeReject(m); }
    { auto m = Mutation(); m.request.sessionGeneration = 0; EncodeReject(m); }
    { auto m = Mutation(); m.request.requestId = 0; EncodeReject(m); }
    { auto m = Mutation(); m.body.op = pa::Op(7); EncodeReject(m); }
    for (unsigned op = 0; op <= 6; ++op) {
        auto m = Mutation(pa::Op(op));
        if (op == 0 || op == 4) { m.body.target = 1; EncodeReject(m); m.body.target = 0; m.body.inviteId = 1; EncodeReject(m); }
        else if (op == 1 || op == 5 || op == 6) {
            m.body.target = 0; EncodeReject(m); m.body.target = -1; EncodeReject(m);
            m.body.target = 5; m.body.inviteId = 1; EncodeReject(m);
        } else { m.body.inviteId = 0; EncodeReject(m); m.body.inviteId = 1; m.body.target = 5; EncodeReject(m); }
    }
    const PartyMutationResult result{PartyRpcStatus::Ok,Mutation(),PartyMutationSummary{}};
    auto r = result; r.outcome.reset(); EncodeReject(r);
    r = result; r.outcome->result = pa::Result(27); EncodeReject(r);
    r = result; r.outcome->party = -1; EncodeReject(r);
    r = result; r.status = PartyRpcStatus::Unauthorized; EncodeReject(r);
    r.status = PartyRpcStatus(3); EncodeReject(r);
    PartyGrantResult grant{PartyRpcStatus::Ok,{1,2,3},Grant()};
    auto g = grant; g.grant.reset(); EncodeReject(g);
    g = grant; g.grant->sender.id = 4; EncodeReject(g);
    g = grant; g.grant->recipient.id = 4; EncodeReject(g);
    g = grant; g.grant->party = -1; EncodeReject(g);
    g = grant; g.status = PartyRpcStatus::Unavailable; EncodeReject(g);
    g.status = PartyRpcStatus(3); EncodeReject(g);
    PartyAuthorizeResult auth{PartyRpcStatus::Ok,{1,Grant()},pa::Result::Ok};
    auto a = auth; a.result.reset(); EncodeReject(a);
    a = auth; a.result = pa::Result(27); EncodeReject(a);
    a = auth; a.status = PartyRpcStatus::Unauthorized; EncodeReject(a);
    a.status = PartyRpcStatus(3); EncodeReject(a);
    // Decode-side value, sign and inactive-field rejections, independent of encoder validation.
    const auto original = EncodePartyRpc(Mutation());
    for (const std::size_t offset : {std::size_t(4),std::size_t(12),std::size_t(20),std::size_t(28),std::size_t(36)}) {
        auto bytes = original; Set64(bytes,offset,0); Reject(200,bytes);
    }
    for (const auto raw : {uint64_t(SignedMax)+1,Max}) {
        for (const std::size_t offset : {std::size_t(4),std::size_t(20),std::size_t(45)}) {
            auto bytes = original; Set64(bytes,offset,raw); Reject(200,bytes);
        }
    }
    auto bytes = original; bytes[44] = 7; Reject(200,bytes);
    bytes = original; Set64(bytes,53,1); Reject(200,bytes); // Invite must not carry Accept's invite id.
    bytes = EncodePartyRpc(result); bytes[71] = 27; Reject(201,bytes);
    bytes = EncodePartyRpc(result); bytes[72] = 2; Reject(201,bytes);
    bytes = EncodePartyRpc(result); bytes[105] = 2; Reject(201,bytes);
    bytes = EncodePartyRpc(result); Set64(bytes,73,Max); Reject(201,bytes);
    for (const auto status : {uint16_t(1),uint16_t(2),uint16_t(3),uint16_t(65535)}) {
        bytes = EncodePartyRpc(result); bytes[4] = uint8_t(status); bytes[5] = uint8_t(status >> 8); Reject(201,bytes);
    }
    bytes = EncodePartyRpc(grant); Set64(bytes,46,3); Reject(203,bytes); // echoed sender mismatch
    bytes = EncodePartyRpc(grant); Set64(bytes,70,2); Reject(203,bytes); // echoed recipient mismatch
    bytes = EncodePartyRpc(grant); Set64(bytes,30,Max); Reject(203,bytes);
    bytes = EncodePartyRpc(auth); bytes[78] = 27; Reject(205,bytes);
    for (const auto& reply : std::vector<PartyRpcMessage>{result,grant,auth}) {
        const auto type = PartyRpcTypeOf(reply);
        for (const auto status : {uint16_t(1),uint16_t(2),uint16_t(3),uint16_t(65535)}) {
            auto bad = EncodePartyRpc(reply); bad[4] = uint8_t(status); bad[5] = uint8_t(status >> 8);
            Reject(type,bad); // non-Ok/unknown must not smuggle a success-only optional body.
        }
    }
    for (const auto& reply : std::vector<PartyRpcMessage>{
             PartyMutationResult{PartyRpcStatus::Unauthorized,Mutation(),std::nullopt},
             PartyGrantResult{PartyRpcStatus::Unauthorized,{1,2,3},std::nullopt},
             PartyAuthorizeResult{PartyRpcStatus::Unauthorized,{1,Grant()},std::nullopt}}) {
        for (const auto status : {uint16_t(0),uint16_t(3),uint16_t(65535)}) {
            auto bad = EncodePartyRpc(reply); bad[4] = uint8_t(status); bad[5] = uint8_t(status >> 8);
            Reject(PartyRpcTypeOf(reply),bad); // missing Ok payload or an unknown status.
        }
    }
    Reject(199,original); Reject(206,original); Reject(65535,original);
    Reject(200,std::vector<uint8_t>(PartyRpcMaxPayloadBytes+1,0));
}
void EchoComparators()
{
    const auto original = Mutation(); auto changed = original; CHECK(SamePartyMutation(original,changed));
    changed.world++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.actorLeaseEpoch++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.request.actor++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.request.sessionGeneration++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.request.requestId++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.body.op = pa::Op::Kick; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.body.target++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.body.inviteId++; CHECK(!SamePartyMutation(original,changed)); changed = original;
    changed.body.expectedGeneration++; CHECK(!SamePartyMutation(original,changed));
    auto grant = Grant(); CHECK(SamePartyGrant(grant,grant));
    auto different = grant; different.party++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.partyGeneration++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.sender.id++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.sender.membershipEpoch++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.sender.sessionGeneration++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.recipient.id++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.recipient.membershipEpoch++; CHECK(!SamePartyGrant(grant,different));
    different = grant; different.recipient.sessionGeneration++; CHECK(!SamePartyGrant(grant,different));
    const PartyGrantRequest query{1,2,3}; CHECK(SamePartyGrantRequest(query,query));
    CHECK(!SamePartyGrantRequest(query,{2,2,3})); CHECK(!SamePartyGrantRequest(query,{1,3,3}));
    CHECK(!SamePartyGrantRequest(query,{1,2,4}));
    CHECK(SamePartyAuthorizeRequest({1,grant},{1,grant}));
    CHECK(!SamePartyAuthorizeRequest({1,grant},{2,grant}));
    CHECK(!SamePartyAuthorizeRequest({1,grant},{1,different}));
}
void ArbitraryWireProperties()
{
    std::mt19937_64 rng(20261210);
    std::vector<PartyRpcMessage> seeds{Mutation(),PartyMutationResult{PartyRpcStatus::Ok,Mutation(),PartyMutationSummary{}},
        PartyGrantRequest{1,2,3},PartyGrantResult{PartyRpcStatus::Ok,{1,2,3},Grant()},
        PartyAuthorizeRequest{1,Grant()},PartyAuthorizeResult{PartyRpcStatus::Ok,{1,Grant()},pa::Result::Ok}};
    for (unsigned run = 0; run < 12000; ++run) {
        const auto& seed = seeds[run%seeds.size()];
        const uint16_t type = run%11 == 0 ? uint16_t(rng()) : PartyRpcTypeOf(seed);
        auto bytes = EncodePartyRpc(seed);
        if (run%5 == 0) { bytes.resize(std::size_t(rng()%1100)); for (auto& b : bytes) b = uint8_t(rng()); }
        else {
            const auto count = 1+rng()%5;
            for (uint64_t i = 0; i < count; ++i) bytes[std::size_t(rng()%bytes.size())] = uint8_t(rng());
        }
        auto output = Canary();
        if (DecodePartyRpc(type,bytes,output)) {
            CHECK(ValidPartyRpc(output)); CHECK(PartyRpcTypeOf(output) == type); CHECK(EncodePartyRpc(output) == bytes);
        } else CHECK(Same(output,Canary()));
    }
}
} // namespace

int main()
{
    Golden(); ValidCases(); InvalidCases(); EchoComparators(); ArbitraryWireProperties();
    std::printf("PASS party authority codec: %u checks\n",checks);
}
