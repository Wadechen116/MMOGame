#include "RoutePrefaceCodec.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <vector>

using namespace mmo::services::route_preface;
namespace {
std::size_t checks = 0;
void Check(bool value,int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr,"FAIL route preface check %zu line %d\n",checks,line); std::exit(1); }
}
#define CHECK(value) Check(bool(value),__LINE__)
bool Same(const Selection& a,const Selection& b)
{ return a.world == b.world && a.map == b.map && a.region == b.region; }
bool Same(const Result& a,const Result& b)
{ return a.status == b.status && a.retryAfterMs == b.retryAfterMs; }
template<std::size_t N> void Hex(const char* label,const std::array<uint8_t,N>& bytes)
{
    std::printf("%s=",label);
    for (auto byte : bytes) std::printf("%02x",unsigned(byte));
    std::puts("");
}
void GoldenAndRoundTrip()
{
    const Selection request{UINT64_C(0x0102030405060708),UINT64_C(0x1234),UINT64_C(0x1122334455667788)};
    RequestRecord encoded{};
    CHECK(EncodeRequest(request,encoded));
    constexpr RequestRecord golden{{
        0x4d,0x4d,0x52,0x47,0x01,0x00,0x00,0x00,
        0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01,
        0x34,0x12,0x00,0x00,0x88,0x77,0x66,0x55,
        0x44,0x33,0x22,0x11,0x00,0x00,0x00,0x00}};
    CHECK(encoded == golden);
    Selection decoded;
    CHECK(DecodeRequestExact(encoded.data(),encoded.size(),decoded)); CHECK(Same(request,decoded));
    const Result result{Status::RetryLater,1500};
    ResultRecord encodedResult{};
    CHECK(EncodeResult(result,encodedResult));
    constexpr ResultRecord goldenResult{{0x4d,0x4d,0x52,0x52,0x01,0x00,0x01,0x00,0xdc,0x05,0x00,0x00}};
    CHECK(encodedResult == goldenResult);
    Result decodedResult;
    CHECK(DecodeResultExact(encodedResult.data(),encodedResult.size(),decodedResult)); CHECK(Same(result,decodedResult));
    Hex("REQUEST_GOLDEN",encoded); Hex("RESULT_GOLDEN",encodedResult);
}
void TruncationAndStream()
{
    RequestRecord request{}; CHECK(EncodeRequest({1,701,1},request));
    ResultRecord result{}; CHECK(EncodeResult({Status::Ok,0},result));
    const Selection sentinel{9,8,7};
    for (std::size_t size = 0; size < request.size(); ++size) {
        Selection out = sentinel;
        CHECK(!DecodeRequestExact(request.data(),size,out)); CHECK(Same(out,sentinel));
        const auto prefix = DecodeRequestPrefix(request.data(),size);
        CHECK(prefix.state == DecodeState::Incomplete && prefix.consumed == 0 && !prefix.value);
    }
    const Result resultSentinel{Status::Unavailable,99};
    for (std::size_t size = 0; size < result.size(); ++size) {
        Result out = resultSentinel;
        CHECK(!DecodeResultExact(result.data(),size,out)); CHECK(Same(out,resultSentinel));
        const auto prefix = DecodeResultPrefix(result.data(),size);
        CHECK(prefix.state == DecodeState::Incomplete && prefix.consumed == 0 && !prefix.value);
    }
    // Existing player login frame: 6-byte header (type1, 64-byte body), followed
    // by inert fixture bytes. The preface decoder must leave every byte intact.
    std::array<uint8_t,70> login{}; login[0] = 1; login[2] = 64; login[6] = 'u'; login[38] = 'p';
    std::vector<uint8_t> requestStream(request.begin(),request.end());
    requestStream.insert(requestStream.end(),login.begin(),login.end());
    const auto original = requestStream;
    for (std::size_t available = 0; available <= requestStream.size(); ++available) {
        const auto value = DecodeRequestPrefix(requestStream.data(),available);
        if (available < RequestBytes) CHECK(value.state == DecodeState::Incomplete && value.consumed == 0 && !value.value);
        else {
            CHECK(value.state == DecodeState::Ready && value.consumed == RequestBytes && value.value);
            CHECK(Same(*value.value,{1,701,1}));
            CHECK(std::equal(requestStream.begin()+std::ptrdiff_t(value.consumed),
                             requestStream.begin()+std::ptrdiff_t(available),login.begin()));
        }
    }
    CHECK(requestStream == original);
    Selection out = sentinel;
    CHECK(!DecodeRequestExact(requestStream.data(),requestStream.size(),out)); CHECK(Same(out,sentinel));
    auto requestPrefix = DecodeRequestPrefix(requestStream.data(),requestStream.size());
    requestStream.erase(requestStream.begin(),requestStream.begin()+std::ptrdiff_t(requestPrefix.consumed));
    CHECK(requestStream.size() == login.size() && std::equal(requestStream.begin(),requestStream.end(),login.begin()));
    std::vector<uint8_t> resultStream(result.begin(),result.end()); resultStream.insert(resultStream.end(),login.begin(),login.end());
    const auto resultPrefix = DecodeResultPrefix(resultStream.data(),resultStream.size());
    CHECK(resultPrefix.state == DecodeState::Ready && resultPrefix.consumed == ResultBytes && Same(*resultPrefix.value,{Status::Ok,0}));
    Result outResult = resultSentinel;
    CHECK(!DecodeResultExact(resultStream.data(),resultStream.size(),outResult)); CHECK(Same(outResult,resultSentinel));
    CHECK(std::equal(resultStream.begin()+std::ptrdiff_t(resultPrefix.consumed),resultStream.end(),login.begin()));
    // Byte-wise unaligned input is supported; no reinterpret_cast to packed POD.
    std::vector<uint8_t> unaligned{0xff}; unaligned.insert(unaligned.end(),request.begin(),request.end());
    CHECK(DecodeRequestExact(unaligned.data()+1,request.size(),out)); CHECK(Same(out,{1,701,1}));
    CHECK(DecodeRequestPrefix(nullptr,0).state == DecodeState::Incomplete);
    CHECK(DecodeResultPrefix(nullptr,0).state == DecodeState::Incomplete);
    CHECK(DecodeRequestPrefix(nullptr,RequestBytes).state == DecodeState::Invalid);
    CHECK(DecodeResultPrefix(nullptr,ResultBytes).state == DecodeState::Invalid);
    CHECK(!DecodeRequestExact(nullptr,RequestBytes,out)); CHECK(!DecodeResultExact(nullptr,ResultBytes,outResult));
}
void RequestCorruptionAndBounds()
{
    RequestRecord good{}; CHECK(EncodeRequest({MaxDatabaseId,MaxMapId,MaxDatabaseId},good));
    const Selection sentinel{9,8,7};
    for (std::size_t index : {std::size_t{0},std::size_t{1},std::size_t{2},std::size_t{3},
                             std::size_t{4},std::size_t{5},std::size_t{6},std::size_t{7},
                             std::size_t{28},std::size_t{29},std::size_t{30},std::size_t{31}}) {
        for (unsigned byte = 0; byte < 256; ++byte) {
            auto bad = good; bad[index] = uint8_t(byte);
            if (bad == good) continue;
            Selection out = sentinel;
            CHECK(!DecodeRequestExact(bad.data(),bad.size(),out)); CHECK(Same(out,sentinel));
            const auto prefix = DecodeRequestPrefix(bad.data(),index+1);
            CHECK(prefix.state == DecodeState::Invalid && prefix.consumed == 0 && !prefix.value);
        }
    }
    for (Selection bad : {Selection{0,1,1},Selection{1,0,1},Selection{1,1,0},
                          Selection{MaxDatabaseId+1,1,1},Selection{1,1,MaxDatabaseId+1},
                          Selection{UINT64_MAX,1,1},Selection{1,1,UINT64_MAX},
                          Selection{1,65536,1},Selection{1,UINT64_C(0x100000001),1},Selection{1,UINT64_MAX,1}}) {
        auto output = good;
        CHECK(!Valid(bad)); CHECK(!EncodeRequest(bad,output)); CHECK(output == good);
    }
    for (uint64_t world : {uint64_t{0},MaxDatabaseId+1,UINT64_MAX}) {
        auto bad = good; detail::Put(bad,8,world);
        const auto decoded = DecodeRequestPrefix(bad.data(),bad.size());
        CHECK(decoded.state == DecodeState::Invalid && decoded.consumed == 0 && !decoded.value);
    }
    for (uint64_t region : {uint64_t{0},MaxDatabaseId+1,UINT64_MAX}) {
        auto bad = good; detail::Put(bad,20,region);
        CHECK(DecodeRequestPrefix(bad.data(),bad.size()).state == DecodeState::Invalid);
    }
    for (uint32_t map : {uint32_t{0},uint32_t{65536},UINT32_MAX}) {
        auto bad = good; detail::Put(bad,16,map);
        CHECK(DecodeRequestPrefix(bad.data(),bad.size()).state == DecodeState::Invalid);
    }
    for (Selection edge : {Selection{1,1,1},Selection{MaxDatabaseId,65535,MaxDatabaseId}}) {
        RequestRecord output{}; Selection decoded;
        CHECK(Valid(edge) && EncodeRequest(edge,output)); CHECK(DecodeRequestExact(output.data(),output.size(),decoded)); CHECK(Same(edge,decoded));
    }
}
void ResultCorruptionAndBounds()
{
    ResultRecord good{}; CHECK(EncodeResult({Status::RetryLater,1},good));
    const Result sentinel{Status::Unavailable,99};
    for (std::size_t index = 0; index < 6; ++index) for (unsigned byte = 0; byte < 256; ++byte) {
        auto bad = good; bad[index] = uint8_t(byte); if (bad == good) continue;
        Result output = sentinel;
        CHECK(!DecodeResultExact(bad.data(),bad.size(),output)); CHECK(Same(output,sentinel));
        CHECK(DecodeResultPrefix(bad.data(),index+1).state == DecodeState::Invalid);
    }
    for (uint16_t status = 0; status < 8; ++status) for (uint32_t delay : {uint32_t{0},uint32_t{1},uint32_t{60000},uint32_t{60001},UINT32_MAX}) {
        const Result candidate{Status(status),delay};
        const bool expected = status <= 5 && delay <= 60000 &&
            ((status == 0 || status == 3 || status == 5) ? delay == 0 :
             (status == 1 || status == 4) ? delay > 0 : true);
        CHECK(Valid(candidate) == expected);
        auto record = good; CHECK(EncodeResult(candidate,record) == expected);
        if (!expected) CHECK(record == good);
        auto received = good; detail::Put(received,6,status); detail::Put(received,8,delay);
        Result output = sentinel;
        CHECK(DecodeResultExact(received.data(),received.size(),output) == expected);
        if (expected) CHECK(Same(candidate,output)); else CHECK(Same(output,sentinel));
    }
    for (uint16_t bad : {uint16_t{6},uint16_t{255},uint16_t{256},uint16_t{UINT16_MAX}}) {
        auto record = good; detail::Put(record,6,bad);
        CHECK(DecodeResultPrefix(record.data(),record.size()).state == DecodeState::Invalid);
    }
    RequestRecord request{}; CHECK(EncodeRequest({1,1,1},request));
    CHECK(DecodeResultPrefix(request.data(),request.size()).state == DecodeState::Invalid);
    CHECK(DecodeRequestPrefix(good.data(),good.size()).state == DecodeState::Invalid);
}
void RandomizedRoundTrips()
{
    std::mt19937_64 random(UINT64_C(0x6d6d726f757465));
    for (unsigned round = 0; round < 10000; ++round) {
        Selection request{(random()&MaxDatabaseId)|1,(random()%MaxMapId)+1,(random()&MaxDatabaseId)|1};
        RequestRecord bytes{}; Selection decoded;
        CHECK(EncodeRequest(request,bytes)); CHECK(DecodeRequestExact(bytes.data(),bytes.size(),decoded)); CHECK(Same(request,decoded));
        const auto split = std::size_t(random()%RequestBytes);
        CHECK(DecodeRequestPrefix(bytes.data(),split).state == DecodeState::Incomplete);
        const auto full = DecodeRequestPrefix(bytes.data(),bytes.size());
        CHECK(full.state == DecodeState::Ready && full.consumed == RequestBytes && Same(*full.value,request));
        const uint16_t status = uint16_t(random()%6);
        const uint32_t delay = status == 0 || status == 3 || status == 5 ? 0 :
            status == 2 ? uint32_t(random()%60001) : uint32_t(random()%60000)+1;
        const Result result{Status(status),delay}; ResultRecord resultBytes{}; Result resultDecoded;
        CHECK(EncodeResult(result,resultBytes)); CHECK(DecodeResultExact(resultBytes.data(),resultBytes.size(),resultDecoded)); CHECK(Same(result,resultDecoded));
    }
}
}
int main()
{
    GoldenAndRoundTrip(); TruncationAndStream(); RequestCorruptionAndBounds(); ResultCorruptionAndBounds(); RandomizedRoundTrips();
    std::printf("RoutePrefaceCodecTests PASS: %zu checks\n",checks);
}
