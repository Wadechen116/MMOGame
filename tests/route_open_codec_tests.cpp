#include "RouteOpenCodec.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace mmo::services;
static unsigned checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

static RouteOpenRequest Request()
{
    return {UINT64_C(0x0102030405060708), UINT64_C(0x1112131415161718),
        UINT64_C(0x2122232425262728), UINT64_C(0x3132333435363738),
        {UINT64_C(0x4142434445464748), UINT64_C(0x5152535455565758), UINT64_C(0x6162636465666768)},
        UINT64_C(0x7172737475767778), UINT64_C(0x8182838485868788), UINT64_C(0x9192939495969798)};
}

static std::vector<uint8_t> Hex(const char* text)
{
    const auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    std::vector<uint8_t> output;
    for (std::size_t i = 0; text[i]; i += 2)
        output.push_back(static_cast<uint8_t>(digit(text[i]) * 16 + digit(text[i + 1])));
    return output;
}

template <typename Function>
static bool ThrowsInvalid(Function function)
{
    try { function(); }
    catch (const std::invalid_argument&) { return true; }
    return false;
}

// Frozen v1 decoder oracle: literal version1 and all original reserved bytes
// must be zero. Do not use the production HeaderMatches/ValidFlags helpers here
// because those now intentionally accept v2. Existing binding/status syntax is
// unchanged; reading the original ten u64 fields defaults assurance to v1/false.
static bool LegacyV1Header(const uint8_t* data, uint8_t kind, uint16_t size)
{
    return data[0] == 'M' && data[1] == 'M' && data[2] == 'O' && data[3] == kind &&
        route_open_detail::ReadLe<uint16_t>(data, 4) == 1 && route_open_detail::ReadLe<uint16_t>(data, 6) == size;
}
static bool DecodeLegacyV1Request(const RouteOpenRequestRecord& bytes, RouteOpenRequest& output)
{
    if (!LegacyV1Header(bytes.data(), 'R', 96) || !route_open_detail::Zero(bytes.data(), 8, 16)) return false;
    const auto candidate = route_open_detail::ReadRequest(bytes.data());
    if (!ValidRouteOpenRequest(candidate)) return false;
    output = candidate; return true;
}
static bool DecodeLegacyV1Reply(const RouteOpenReplyRecord& bytes, RouteOpenReply& output)
{
    if (!LegacyV1Header(bytes.data(), 'A', 104) || !route_open_detail::Zero(bytes.data(), 10, 16) ||
        !route_open_detail::Zero(bytes.data(), 96, 104)) return false;
    const RouteOpenReply candidate{route_open_detail::ReadRequest(bytes.data()),
        static_cast<RouteOpenStatus>(route_open_detail::ReadLe<uint16_t>(bytes.data(), 8))};
    if (!ValidRouteOpenRequest(candidate.request) || !route_open_detail::ValidStatus(candidate.status)) return false;
    output = candidate; return true;
}

static void GoldenAndBounds()
{
    const auto request = Request();
    const auto golden = Hex("4d4d4f52010060000000000000000000"
        "0807060504030201181716151413121128272625242322213837363534333231"
        "4847464544434241585756555453525168676665646362617877767574737271"
        "88878685848382819897969594939291");
    const auto bytes = EncodeRouteOpenRequest(request);
    CHECK(RouteOpenVersion == 1 && RouteOpenAssuranceVersion == 2);
    CHECK(request.version == RouteOpenVersion && !request.frontendTls);
    CHECK(RouteOpenRequestBytes == 96 && RouteOpenReplyBytes == 104);
    CHECK(golden.size() == bytes.size() && std::equal(golden.begin(), golden.end(), bytes.begin()));
    RouteOpenRequest decoded;
    CHECK(DecodeRouteOpenRequest(bytes, decoded) && SameRouteOpenRequest(request, decoded));
    const auto reply = EncodeRouteOpenReply({request, RouteOpenStatus::NotOwner});
    const auto replyGolden = Hex("4d4d4f41010068000200000000000000"
        "0807060504030201181716151413121128272625242322213837363534333231"
        "4847464544434241585756555453525168676665646362617877767574737271"
        "888786858483828198979695949392910000000000000000");
    CHECK(replyGolden.size() == reply.size() && std::equal(replyGolden.begin(), replyGolden.end(), reply.begin()));
    RouteOpenReply replyDecoded;
    CHECK(DecodeRouteOpenReply(reply, replyDecoded));
    CHECK(replyDecoded.status == RouteOpenStatus::NotOwner && SameRouteOpenRequest(replyDecoded.request, request));
    CHECK(!MatchesRouteOpenReply(request, replyDecoded));
    CHECK(DecodeLegacyV1Request(bytes, decoded));
    CHECK(decoded.version == 1 && !decoded.frontendTls);
    CHECK(DecodeLegacyV1Reply(reply, replyDecoded));

    auto maximum = request;
    maximum.gatewayNode = maximum.ownerNode = maximum.ownerEpoch = (std::numeric_limits<uint64_t>::max)();
    maximum.region = {maximum.ownerNode, maximum.ownerNode, maximum.ownerNode};
    maximum.gatewayBoot = maximum.ownerBoot = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    maximum.nonceHi = maximum.nonceLo = maximum.ownerNode;
    CHECK(ValidRouteOpenRequest(maximum));
    CHECK(DecodeRouteOpenRequest(EncodeRouteOpenRequest(maximum), decoded) && SameRouteOpenRequest(decoded, maximum));
    maximum.nonceHi = 0;
    CHECK(DecodeRouteOpenRequest(EncodeRouteOpenRequest(maximum), decoded));
    maximum.nonceHi = maximum.nonceLo; maximum.nonceLo = 0;
    CHECK(DecodeRouteOpenRequest(EncodeRouteOpenRequest(maximum), decoded));
}

static void FrontendTlsVersionAndFlags()
{
    const auto legacy = Request();
    const auto legacyBytes = EncodeRouteOpenRequest(legacy);
    const auto legacyReply = EncodeRouteOpenReply({legacy, RouteOpenStatus::Ok});
    // A v1 record must clear any previous v2 assurance, never inherit it from
    // the caller's output object or interpret a reserved bit as TLS evidence.
    auto output = legacy; output.version = 2; output.frontendTls = true;
    CHECK(DecodeRouteOpenRequest(legacyBytes, output));
    CHECK(output.version == 1 && !output.frontendTls && SameRouteOpenRequest(output, legacy));
    RouteOpenReply replyOutput{output, RouteOpenStatus::Unavailable};
    replyOutput.request.version = 2; replyOutput.request.frontendTls = true;
    CHECK(DecodeRouteOpenReply(legacyReply, replyOutput));
    CHECK(replyOutput.request.version == 1 && !replyOutput.request.frontendTls);
    auto badLegacy = legacyBytes; badLegacy[8] = RouteOpenFrontendTlsFlag;
    CHECK(!DecodeRouteOpenRequest(badLegacy, output));
    auto badLegacyReply = legacyReply; badLegacyReply[10] = RouteOpenFrontendTlsFlag;
    CHECK(!DecodeRouteOpenReply(badLegacyReply, replyOutput));
    auto invalid = legacy; invalid.frontendTls = true;
    CHECK(!ValidRouteOpenRequest(invalid));
    CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenRequest(invalid)); }));
    CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenReply({invalid, RouteOpenStatus::Ok})); }));

    for (bool frontendTls : {false, true}) {
        auto request = legacy; request.version = RouteOpenAssuranceVersion; request.frontendTls = frontendTls;
        const auto bytes = EncodeRouteOpenRequest(request);
        const auto answer = EncodeRouteOpenReply({request, RouteOpenStatus::Ok});
        CHECK(bytes.size() == 96 && answer.size() == 104);
        CHECK(bytes[4] == 2 && bytes[5] == 0 && answer[4] == 2 && answer[5] == 0);
        CHECK(bytes[8] == uint8_t(frontendTls) && answer[10] == uint8_t(frontendTls));
        CHECK(route_open_detail::Zero(bytes.data(), 9, 16));
        CHECK(route_open_detail::Zero(answer.data(), 11, 16) && route_open_detail::Zero(answer.data(), 96, 104));
        CHECK(DecodeRouteOpenRequest(bytes, output) && SameRouteOpenRequest(output, request));
        CHECK(DecodeRouteOpenReply(answer, replyOutput) && MatchesRouteOpenReply(request, replyOutput));
        // Old receivers fail closed for BOTH v2/true and v2/false: no implicit
        // downgrade is implied by the unchanged record sizes or a zero flag.
        CHECK(!DecodeLegacyV1Request(bytes, output));
        CHECK(!DecodeLegacyV1Reply(answer, replyOutput));
        auto differentFlag = answer; differentFlag[10] ^= RouteOpenFrontendTlsFlag;
        CHECK(DecodeRouteOpenReply(differentFlag, replyOutput));
        CHECK(!MatchesRouteOpenReply(request, replyOutput));
        auto differentVersion = answer; differentVersion[4] = 1;
        if (frontendTls) CHECK(!DecodeRouteOpenReply(differentVersion, replyOutput));
        else {
            CHECK(DecodeRouteOpenReply(differentVersion, replyOutput));
            CHECK(!MatchesRouteOpenReply(request, replyOutput));
        }
        for (unsigned flags = 2; flags <= 255; ++flags) {
            auto bad = bytes; bad[8] = static_cast<uint8_t>(flags);
            output = request;
            CHECK(!DecodeRouteOpenRequest(bad, output) && SameRouteOpenRequest(output, request));
            auto badReply = answer; badReply[10] = static_cast<uint8_t>(flags);
            replyOutput = {request, RouteOpenStatus::Unavailable};
            CHECK(!DecodeRouteOpenReply(badReply, replyOutput));
            CHECK(SameRouteOpenRequest(replyOutput.request, request) && replyOutput.status == RouteOpenStatus::Unavailable);
        }
        for (std::size_t offset = 9; offset < 16; ++offset) {
            auto bad = bytes; bad[offset] = 1; CHECK(!DecodeRouteOpenRequest(bad, output));
        }
        for (std::size_t offset = 11; offset < 16; ++offset) {
            auto bad = answer; bad[offset] = 1; CHECK(!DecodeRouteOpenReply(bad, replyOutput));
        }
        for (std::size_t offset = 96; offset < 104; ++offset) {
            auto bad = answer; bad[offset] = 1; CHECK(!DecodeRouteOpenReply(bad, replyOutput));
        }
        for (uint16_t version : {uint16_t(0), uint16_t(3), uint16_t(255), uint16_t(65535)}) {
            auto bad = bytes; route_open_detail::WriteLe<uint16_t>(bad.data(), 4, version);
            CHECK(!DecodeRouteOpenRequest(bad, output));
            auto badReply = answer; route_open_detail::WriteLe<uint16_t>(badReply.data(), 4, version);
            CHECK(!DecodeRouteOpenReply(badReply, replyOutput));
            invalid = request; invalid.version = version; CHECK(!ValidRouteOpenRequest(invalid));
            CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenRequest(invalid)); }));
        }
    }
    auto assured = legacy; assured.version = 2; assured.frontendTls = true;
    const auto expected = Hex("4d4d4f52020060000100000000000000"
        "0807060504030201181716151413121128272625242322213837363534333231"
        "4847464544434241585756555453525168676665646362617877767574737271"
        "88878685848382819897969594939291");
    const auto encoded = EncodeRouteOpenRequest(assured);
    CHECK(expected.size() == encoded.size() && std::equal(expected.begin(), expected.end(), encoded.begin()));
    const auto expectedAnswer = Hex("4d4d4f41020068000000010000000000"
        "0807060504030201181716151413121128272625242322213837363534333231"
        "4847464544434241585756555453525168676665646362617877767574737271"
        "888786858483828198979695949392910000000000000000");
    const auto answer = EncodeRouteOpenReply({assured, RouteOpenStatus::Ok});
    CHECK(expectedAnswer.size() == answer.size() && std::equal(expectedAnswer.begin(), expectedAnswer.end(), answer.begin()));
    // Complete single-bit mutation coverage, including version and assurance,
    // must either reject syntax or lose exact reply/request correlation.
    for (std::size_t offset = 0; offset < answer.size(); ++offset) for (uint8_t bit = 1; bit; bit = uint8_t(bit << 1)) {
        auto bad = answer; bad[offset] ^= bit;
        if (DecodeRouteOpenReply(bad, replyOutput)) CHECK(!MatchesRouteOpenReply(assured, replyOutput));
    }
    for (std::size_t offset = 0; offset < encoded.size(); ++offset) for (uint8_t bit = 1; bit; bit = uint8_t(bit << 1)) {
        auto bad = encoded; bad[offset] ^= bit;
        if (DecodeRouteOpenRequest(bad, output)) CHECK(!SameRouteOpenRequest(assured, output));
    }
}

static void ExactRecordsAndAtomicFailure()
{
    const auto request = Request();
    const auto bytes = EncodeRouteOpenRequest(request);
    const auto reply = EncodeRouteOpenReply({request, RouteOpenStatus::Ok});
    auto sentinel = request; sentinel.nonceLo ^= 1;
    const RouteOpenReply replySentinel{sentinel, RouteOpenStatus::Unavailable};
    for (std::size_t count = 0; count < bytes.size(); ++count) {
        auto output = sentinel;
        CHECK(!DecodeRouteOpenRequest(bytes.data(), count, output));
        CHECK(SameRouteOpenRequest(output, sentinel));
    }
    for (std::size_t count = 0; count < reply.size(); ++count) {
        auto output = replySentinel;
        CHECK(!DecodeRouteOpenReply(reply.data(), count, output));
        CHECK(output.status == replySentinel.status && SameRouteOpenRequest(output.request, sentinel));
    }
    auto output = sentinel;
    auto replyOutput = replySentinel;
    CHECK(!DecodeRouteOpenRequest(nullptr, RouteOpenRequestBytes, output));
    CHECK(!DecodeRouteOpenReply(nullptr, RouteOpenReplyBytes, replyOutput));
    CHECK(SameRouteOpenRequest(output, sentinel));
    CHECK(SameRouteOpenRequest(replyOutput.request, sentinel) && replyOutput.status == replySentinel.status);
    std::vector<uint8_t> extra(bytes.begin(), bytes.end()); extra.push_back(0);
    CHECK(!DecodeRouteOpenRequest(extra.data(), extra.size(), output));
    extra.assign(reply.begin(), reply.end()); extra.push_back(0);
    CHECK(!DecodeRouteOpenReply(extra.data(), extra.size(), replyOutput));
    CHECK(!DecodeRouteOpenRequest(reply.data(), reply.size(), output));
    CHECK(!DecodeRouteOpenReply(bytes.data(), bytes.size(), replyOutput));

    // Every header/reserved byte is rejected independently, including future
    // flags: v1 never silently negotiates fallback to the raw player protocol.
    for (std::size_t index = 0; index < 16; ++index) {
        auto bad = bytes; bad[index] ^= 0x80;
        output = sentinel;
        CHECK(!DecodeRouteOpenRequest(bad, output) && SameRouteOpenRequest(output, sentinel));
    }
    for (std::size_t index = 0; index < reply.size(); ++index) {
        if (index >= 16 && index < 96) continue;
        auto bad = reply; bad[index] ^= 0x80;
        replyOutput = replySentinel;
        CHECK(!DecodeRouteOpenReply(bad, replyOutput));
        CHECK(replyOutput.status == replySentinel.status && SameRouteOpenRequest(replyOutput.request, sentinel));
    }
}

static void InvalidBindings()
{
    const auto request = Request();
    for (unsigned field = 0; field < 10; ++field) {
        auto invalid = request;
        switch (field) {
        case 0: invalid.gatewayNode = 0; break;
        case 1: invalid.gatewayBoot = 0; break;
        case 2: invalid.ownerNode = 0; break;
        case 3: invalid.ownerBoot = 0; break;
        case 4: invalid.region.world = 0; break;
        case 5: invalid.region.map = 0; break;
        case 6: invalid.region.region = 0; break;
        case 7: invalid.ownerEpoch = 0; break;
        case 8: invalid.nonceHi = invalid.nonceLo = 0; break;
        case 9: invalid.gatewayBoot = UINT64_C(1) << 63; break;
        }
        CHECK(!ValidRouteOpenRequest(invalid));
        CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenRequest(invalid)); }));
        CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenReply({invalid, RouteOpenStatus::Refused})); }));
        CHECK(!MatchesRouteOpenReply(invalid, {invalid, RouteOpenStatus::Ok}));
    }
    auto invalid = request; invalid.ownerBoot = (std::numeric_limits<uint64_t>::max)();
    CHECK(!ValidRouteOpenRequest(invalid));
    CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenRequest(invalid)); }));
    CHECK(ThrowsInvalid([&] { static_cast<void>(EncodeRouteOpenReply({request, static_cast<RouteOpenStatus>(4)})); }));

    const auto validBytes = EncodeRouteOpenRequest(request);
    const auto validReplyBytes = EncodeRouteOpenReply({request, RouteOpenStatus::Ok});
    // Zero mandatory u64 fields in externally supplied records (not via encoder).
    for (std::size_t offset = 16; offset <= 72; offset += 8) {
        auto bad = validBytes;
        std::fill_n(bad.begin() + static_cast<std::ptrdiff_t>(offset), 8, uint8_t{0});
        auto output = request;
        CHECK(!DecodeRouteOpenRequest(bad, output) && SameRouteOpenRequest(output, request));
        auto badReply = validReplyBytes;
        std::fill_n(badReply.begin() + static_cast<std::ptrdiff_t>(offset), 8, uint8_t{0});
        RouteOpenReply replyOutput{request, RouteOpenStatus::Unavailable};
        CHECK(!DecodeRouteOpenReply(badReply, replyOutput));
        CHECK(SameRouteOpenRequest(replyOutput.request, request) && replyOutput.status == RouteOpenStatus::Unavailable);
    }
    for (std::size_t offset : {std::size_t{24}, std::size_t{40}, std::size_t{80}}) {
        auto bad = validBytes;
        auto badReply = validReplyBytes;
        if (offset == 80) {
            std::fill(bad.begin() + 80, bad.end(), uint8_t{0});
            std::fill(badReply.begin() + 80, badReply.begin() + 96, uint8_t{0});
        } else {
            bad[offset + 7] |= 0x80;
            badReply[offset + 7] |= 0x80;
        }
        auto output = request;
        RouteOpenReply replyOutput;
        CHECK(!DecodeRouteOpenRequest(bad, output));
        CHECK(!DecodeRouteOpenReply(badReply, replyOutput));
    }
    for (unsigned status = 0; status <= 255; ++status) {
        auto bytes = validReplyBytes; bytes[8] = static_cast<uint8_t>(status);
        RouteOpenReply output;
        CHECK(DecodeRouteOpenReply(bytes, output) == (status <= 3));
        if (status <= 3) CHECK(MatchesRouteOpenReply(request, output) == (status == 0));
    }
}

static void CorrelationAndMutations()
{
    const auto request = Request();
    CHECK(MatchesRouteOpenReply(request, {request, RouteOpenStatus::Ok}));
    for (unsigned field = 0; field < 10; ++field) {
        auto different = request;
        switch (field) {
        case 0: different.gatewayNode ^= 1; break;
        case 1: different.gatewayBoot ^= 1; break;
        case 2: different.ownerNode ^= 1; break;
        case 3: different.ownerBoot ^= 1; break;
        case 4: different.region.world ^= 1; break;
        case 5: different.region.map ^= 1; break;
        case 6: different.region.region ^= 1; break;
        case 7: different.ownerEpoch ^= 1; break;
        case 8: different.nonceHi ^= 1; break;
        case 9: different.nonceLo ^= 1; break;
        }
        CHECK(ValidRouteOpenRequest(different));
        CHECK(!SameRouteOpenRequest(request, different));
        CHECK(!MatchesRouteOpenReply(request, {different, RouteOpenStatus::Ok}));
    }
    for (auto status : {RouteOpenStatus::Refused, RouteOpenStatus::NotOwner, RouteOpenStatus::Unavailable}) {
        RouteOpenReply decoded;
        CHECK(DecodeRouteOpenReply(EncodeRouteOpenReply({request, status}), decoded));
        CHECK(SameRouteOpenRequest(request, decoded.request) && !MatchesRouteOpenReply(request, decoded));
    }

    // The caller supplies exact records; malformed complete records cannot
    // replace previously authenticated state. Successful parses are canonical.
    std::mt19937 random(840120);
    for (unsigned attempt = 0; attempt < 10000; ++attempt) {
        auto bytes = EncodeRouteOpenRequest(request);
        auto replyBytes = EncodeRouteOpenReply({request, RouteOpenStatus::Ok});
        for (unsigned change = 0; change < 1 + attempt % 5; ++change) {
            bytes[random() % bytes.size()] ^= static_cast<uint8_t>(random());
            replyBytes[random() % replyBytes.size()] ^= static_cast<uint8_t>(random());
        }
        RouteOpenRequest output = request;
        RouteOpenReply replyOutput{request, RouteOpenStatus::Unavailable};
        if (DecodeRouteOpenRequest(bytes, output)) CHECK(EncodeRouteOpenRequest(output) == bytes);
        else CHECK(SameRouteOpenRequest(output, request));
        if (DecodeRouteOpenReply(replyBytes, replyOutput)) CHECK(EncodeRouteOpenReply(replyOutput) == replyBytes);
        else CHECK(SameRouteOpenRequest(replyOutput.request, request) && replyOutput.status == RouteOpenStatus::Unavailable);
    }
}

int main()
{
    try {
        GoldenAndBounds();
        ExactRecordsAndAtomicFailure();
        InvalidBindings();
        CorrelationAndMutations();
        FrontendTlsVersionAndFlags();
        std::printf("route_open_codec_tests: %u checks passed (codec/binding only; no TLS/authority guarantee)\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "route_open_codec_tests: %s\n", error.what());
        return 1;
    }
}
