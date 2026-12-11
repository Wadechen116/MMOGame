#include "PartyAuthorityCapabilities.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <random>

using namespace mmo::services;
namespace {
unsigned checks = 0;
void Check(bool ok, int line)
{
    ++checks;
    if (!ok) { std::fprintf(stderr, "FAIL party capability line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)
constexpr uint64_t SignedMax = UINT64_C(0x7fffffffffffffff);
bool Same(const PartyCapabilityMessage& a, const PartyCapabilityMessage& b)
{
    if (a.index() != b.index()) return false;
    if (const auto* x = std::get_if<PartyCapabilityRequest>(&a))
        return SamePartyCapabilityRequest(*x, std::get<PartyCapabilityRequest>(b));
    const auto& x = std::get<PartyCapabilityResult>(a);
    const auto& y = std::get<PartyCapabilityResult>(b);
    return SamePartyCapabilityRequest(x.request, y.request) && x.status == y.status && x.selectedSchema == y.selectedSchema;
}
template<class Fn> bool Throws(Fn fn)
{
    try { fn(); } catch (const std::invalid_argument&) { return true; }
    return false;
}
PartyCapabilityMessage Canary()
{ return PartyCapabilityResult{{SignedMax, 17, 65535}, PartyRpcStatus::Unauthorized, 0}; }
void Reject(uint16_t type, const std::vector<uint8_t>& bytes)
{
    const auto before = Canary(); auto after = before;
    CHECK(!DecodePartyCapability(type, bytes, after)); CHECK(Same(before, after));
}
void RoundTrip(const PartyCapabilityMessage& value)
{
    CHECK(ValidPartyCapabilityMessage(value)); const auto bytes = EncodePartyCapability(value);
    CHECK(bytes.size() == (value.index() == 0 ? 16 : 20));
    auto output = Canary(); CHECK(DecodePartyCapability(PartyCapabilityTypeOf(value), bytes, output));
    CHECK(Same(value, output)); CHECK(EncodePartyCapability(output) == bytes);
}
void GoldenAndShape()
{
    const PartyCapabilityRequest request{UINT64_C(0x0102030405060708), 1, 0x1234};
    const std::vector<uint8_t> golden{2,0,0,0,8,7,6,5,4,3,2,1,1,0,0x34,0x12};
    CHECK(EncodePartyCapability(request) == golden);
    CHECK(PartyCapabilityTypeOf(request) == 206); RoundTrip(request);
    const PartyCapabilityResult result{request, PartyRpcStatus::Ok, 2};
    auto resultGolden = golden; resultGolden.insert(resultGolden.end(), {0,0,2,0});
    CHECK(EncodePartyCapability(result) == resultGolden);
    CHECK(PartyCapabilityTypeOf(result) == 207); RoundTrip(result);
    for (const auto status : {PartyRpcStatus::Unauthorized, PartyRpcStatus::Unavailable}) {
        const PartyCapabilityResult refused{request, status, 0};
        auto expected = golden; expected.insert(expected.end(), {static_cast<uint8_t>(status),0,0,0});
        CHECK(EncodePartyCapability(refused) == expected); RoundTrip(refused);
    }
    for (const PartyCapabilityMessage value : {PartyCapabilityMessage{request}, PartyCapabilityMessage{result}}) {
        const auto bytes = EncodePartyCapability(value); const auto type = PartyCapabilityTypeOf(value);
        for (std::size_t n = 0; n < bytes.size(); ++n) Reject(type, {bytes.begin(), bytes.begin() + n});
        auto extra = bytes; extra.push_back(0); Reject(type, extra);
        extra.resize(1024, 0); Reject(type, extra); extra.push_back(0); Reject(type, extra);
        for (const auto badType : {0,1,200,201,202,203,204,205,208,65535}) Reject(static_cast<uint16_t>(badType), bytes);
        Reject(type == 206 ? 207 : 206, bytes);
        for (std::size_t offset : {0U,1U,2U,3U}) {
            auto bad = bytes; bad[offset] ^= 0x80; Reject(type, bad);
        }
    }
    PartyRpcMessage legacy = PartyGrantRequest{1,2,3};
    const auto legacyBytes = EncodePartyRpc(legacy);
    Reject(206, legacyBytes); Reject(207, legacyBytes);
    const auto before = legacy;
    CHECK(!DecodePartyRpc(206, golden, legacy));
    CHECK(std::get<PartyGrantRequest>(legacy).world == std::get<PartyGrantRequest>(before).world);
    CHECK(!DecodePartyRpc(207, resultGolden, legacy));
    CHECK(!DecodePartyRpc(202, golden, legacy));
    CHECK(std::get<PartyGrantRequest>(legacy).sender == 2 && std::get<PartyGrantRequest>(legacy).recipient == 3);
}
void BoundariesAndMalformed()
{
    for (uint64_t world : {UINT64_C(1), SignedMax}) {
        for (const PartyCapabilityRequest request : {PartyCapabilityRequest{world,1,1}, {world,1,65535}, {world,2,2}, {world,65535,65535}}) {
            RoundTrip(request);
            RoundTrip(PartyCapabilityResult{request,PartyRpcStatus::Unauthorized,0});
            RoundTrip(PartyCapabilityResult{request,PartyRpcStatus::Unavailable,0});
        }
    }
    for (uint64_t world : {UINT64_C(0), SignedMax + 1, UINT64_MAX}) {
        const PartyCapabilityRequest invalid{world,1,2};
        CHECK(!ValidPartyCapabilityRequest(invalid)); CHECK(Throws([&] { (void)EncodePartyCapability(invalid); }));
        auto raw = EncodePartyCapability(PartyCapabilityRequest{1,1,2});
        for (unsigned i=0; i<8; ++i) raw[4+i] = static_cast<uint8_t>(world >> (8*i));
        Reject(206,raw); raw.insert(raw.end(),{0,0,2,0}); Reject(207,raw);
    }
    for (const PartyCapabilityRequest invalid : {PartyCapabilityRequest{1,0,0}, {1,0,2}, {1,2,1}, {1,65535,65534}}) {
        CHECK(!ValidPartyCapabilityRequest(invalid)); CHECK(Throws([&] { (void)EncodePartyCapability(invalid); }));
        std::vector<uint8_t> raw{2,0,0,0,1,0,0,0,0,0,0,0,
            static_cast<uint8_t>(invalid.minSchema),static_cast<uint8_t>(invalid.minSchema>>8),
            static_cast<uint8_t>(invalid.maxSchema),static_cast<uint8_t>(invalid.maxSchema>>8)};
        Reject(206,raw); raw.insert(raw.end(),{1,0,0,0}); Reject(207,raw);
    }
    // Exhaust every status value and every selected version independently.
    auto raw = EncodePartyCapability(PartyCapabilityResult{{1,1,2},PartyRpcStatus::Unauthorized,0});
    for (uint32_t status=0; status<=65535; ++status) {
        raw[16]=static_cast<uint8_t>(status); raw[17]=static_cast<uint8_t>(status>>8);
        PartyCapabilityMessage output = Canary();
        const bool valid = status==1 || status==2;
        CHECK(DecodePartyCapability(207,raw,output)==valid);
        if (!valid) CHECK(Same(output,Canary()));
        CHECK(ValidPartyCapabilityResult({{1,1,2},static_cast<PartyRpcStatus>(status),0})==valid);
    }
    for (const auto status : {PartyRpcStatus::Ok,PartyRpcStatus::Unauthorized,PartyRpcStatus::Unavailable}) {
        for (uint32_t selected=0; selected<=65535; ++selected) {
            const PartyCapabilityResult result{{1,1,2},status,static_cast<uint16_t>(selected)};
            const bool valid = selected == (status==PartyRpcStatus::Ok ? 2U : 0U);
            CHECK(ValidPartyCapabilityResult(result)==valid);
            if (!valid) CHECK(Throws([&] { (void)EncodePartyCapability(result); }));
            raw[16]=static_cast<uint8_t>(status); raw[17]=0;
            raw[18]=static_cast<uint8_t>(selected); raw[19]=static_cast<uint8_t>(selected>>8);
            PartyCapabilityMessage output=Canary(); CHECK(DecodePartyCapability(207,raw,output)==valid);
            if (!valid) CHECK(Same(output,Canary()));
        }
    }
    for (const PartyCapabilityRequest request : {PartyCapabilityRequest{1,1,1}, {1,3,65535}}) {
        const PartyCapabilityResult invalid{request,PartyRpcStatus::Ok,2};
        CHECK(!ValidPartyCapabilityResult(invalid)); CHECK(Throws([&] { (void)EncodePartyCapability(invalid); }));
        auto bytes=EncodePartyCapability(request); bytes.insert(bytes.end(),{0,0,2,0}); Reject(207,bytes);
    }
}
void ChooserTruthTable()
{
    const std::array<uint64_t,6> worlds{0,1,2,SignedMax,SignedMax+1,UINT64_MAX};
    const std::array<uint16_t,6> schemas{0,1,2,3,65534,65535};
    for (uint64_t world : worlds) for (uint64_t configured : worlds)
        for (uint16_t min : schemas) for (uint16_t max : schemas) for (bool usable : {false,true}) {
            const PartyCapabilityRequest request{world,min,max};
            const bool invalid=world==0 || world>SignedMax || configured==0 || configured>SignedMax || min==0 || max<min;
            if (invalid) { CHECK(Throws([&] { (void)ChoosePartyCapability(request,configured,usable); })); continue; }
            // Independent specification truth table; health never overrides a world/range refusal.
            const auto expected=world!=configured || !(min<=2 && 2<=max) ? PartyRpcStatus::Unauthorized :
                !usable ? PartyRpcStatus::Unavailable : PartyRpcStatus::Ok;
            const auto result=ChoosePartyCapability(request,configured,usable);
            CHECK(result.status==expected); CHECK(result.selectedSchema==(expected==PartyRpcStatus::Ok ? 2 : 0));
            CHECK(SamePartyCapabilityRequest(result.request,request)); RoundTrip(result);
        }
    std::mt19937_64 rng(0x206207);
    for (unsigned i=0;i<3000;++i) {
        const uint64_t world=(rng() & SignedMax) | 1;
        const uint16_t first=static_cast<uint16_t>(rng() | 1), last=static_cast<uint16_t>(rng());
        const PartyCapabilityRequest request{world,std::min(first,last) ? std::min(first,last) : uint16_t{1},std::max(first,last)};
        RoundTrip(request); RoundTrip(ChoosePartyCapability(request,world,true));
    }
}
} // namespace
int main()
{
    GoldenAndShape(); BoundariesAndMalformed(); ChooserTruthTable();
    std::printf("party_authority_capabilities_tests: %u checks PASS (syntax and local selection only; no authority or production dispatch)\n",checks);
}
