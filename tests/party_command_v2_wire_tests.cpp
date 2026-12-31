#include "PartyCommandV2Wire.h"
#include <cstdio>
#include <limits>

namespace {
namespace w = PartyCommandV2Wire;
unsigned checks = 0, failures = 0;
void Check(bool pass,const char* label)
{ ++checks; if (!pass) { ++failures; std::printf("FAIL %s\n",label); } }
bool Same(const w::Request& a,const w::Request& b)
{
    return a.version == b.version && a.requestId == b.requestId && a.episode == b.episode &&
        a.partyRef == b.partyRef && a.generation == b.generation && a.viewSerial == b.viewSerial &&
        a.targetCharRef == b.targetCharRef && a.targetMemberEpoch == b.targetMemberEpoch &&
        a.targetPresenceSeq == b.targetPresenceSeq && a.targetAlias == b.targetAlias;
}
bool Same(const w::Result& a,const w::Result& b)
{
    return a.version == b.version && a.requestId == b.requestId && a.command == b.command &&
        a.code == b.code && a.episode == b.episode && a.partyRef == b.partyRef &&
        a.generation == b.generation && a.targetCharRef == b.targetCharRef;
}
void BadRequest(const w::Request& value,const w::RequestBytes& raw,const w::Request& sentinel)
{
    w::RequestBytes out{}; out.fill(0xa5); const auto before = out;
    Check(!w::EncodeRequest(value,out) && out == before,"invalid request encode is transactional");
    w::Request decoded = sentinel;
    Check(!w::DecodeRequest(raw.data(),raw.size(),decoded) && Same(decoded,sentinel),
          "invalid request decode is transactional");
}
void BadResult(const w::Result& value,const w::ResultBytes& raw,const w::Result& sentinel)
{
    w::ResultBytes out{}; out.fill(0xa5); const auto before = out;
    Check(!w::EncodeResult(value,out) && out == before,"invalid result encode is transactional");
    w::Result decoded = sentinel;
    Check(!w::DecodeResult(raw.data(),raw.size(),decoded) && Same(decoded,sentinel),
          "invalid result decode is transactional");
}
}
int main()
{
    const w::Request request{1,0x04030201u,0x0c0b0a0908070605ULL,0x14131211100f0e0dULL,
        0x1c1b1a1918171615ULL,0x24232221201f1e1dULL,0x2c2b2a2928272625ULL,
        0x34333231302f2e2dULL,0x3c3b3a3938373635ULL,0x403f3e3du};
    // Independent wire fixture: version bytes followed by the integers 1..64.
    w::RequestBytes golden{}; golden[0] = 1;
    for (std::size_t i = 2; i < golden.size(); ++i) golden[i] = std::uint8_t(i-1);
    w::RequestBytes bytes{}; w::Request decoded;
    Check(w::EncodeRequest(request,bytes) && bytes == golden,"66-byte request LE golden");
    Check(w::DecodeRequest(golden.data(),golden.size(),decoded) && Same(decoded,request),"request golden decode");
    const w::Result result{1,0x04030201u,w::Command::Delegate,w::Code::RateLimited,
        0x0807060504030201ULL,0x1817161514131211ULL,0x2827262524232221ULL,0x3837363534333231ULL};
    constexpr w::ResultBytes resultGolden{1,0,1,2,3,4,63,6,
        1,2,3,4,5,6,7,8,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,
        0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x28,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38};
    w::ResultBytes resultBytes{}; w::Result resultDecoded;
    Check(w::EncodeResult(result,resultBytes) && resultBytes == resultGolden,"40-byte result LE golden");
    Check(w::DecodeResult(resultGolden.data(),resultGolden.size(),resultDecoded) && Same(resultDecoded,result),"result golden decode");
    Check(w::kKickOpcode == 62 && w::kDelegateOpcode == 63 && w::kResultOpcode == 1070,"reserved opcode constants only");

    for (std::size_t n = 0; n < 80; ++n) {
        if (n != w::kRequestSize) {
            decoded = request;
            Check(!w::DecodeRequest(golden.data(),n,decoded) && Same(decoded,request),"request exact size and no prefix acceptance");
        }
        if (n != w::kResultSize) {
            resultDecoded = result;
            Check(!w::DecodeResult(resultGolden.data(),n,resultDecoded) && Same(resultDecoded,result),"result exact size and no prefix acceptance");
        }
    }
    decoded = request; resultDecoded = result;
    Check(!w::DecodeRequest(nullptr,w::kRequestSize,decoded) && Same(decoded,request),"request null refused before read");
    Check(!w::DecodeResult(nullptr,w::kResultSize,resultDecoded) && Same(resultDecoded,result),"result null refused before read");
    Check(!w::DecodeRequest(golden.data(),(std::numeric_limits<std::size_t>::max)(),decoded) && Same(decoded,request),"request huge size refused");
    Check(!w::DecodeResult(resultGolden.data(),(std::numeric_limits<std::size_t>::max)(),resultDecoded) && Same(resultDecoded,result),"result huge size refused");

    std::uint64_t w::Request::* const requestMembers[] = {&w::Request::episode,&w::Request::partyRef,
        &w::Request::generation,&w::Request::viewSerial,&w::Request::targetCharRef,
        &w::Request::targetMemberEpoch,&w::Request::targetPresenceSeq};
    for (std::size_t i = 0; i < 7; ++i) {
        auto invalid = request; invalid.*requestMembers[i] = 0;
        auto raw = golden;
        for (std::size_t j = 0; j < 8; ++j) raw[6+i*8+j] = 0;
        Check(w::EncodeRequest(invalid,bytes) && bytes == raw &&
              w::DecodeRequest(raw.data(),raw.size(),decoded) && Same(decoded,invalid),
              "zero opaque request field reaches handler validation");
        invalid.*requestMembers[i] = UINT64_MAX;
        Check(w::EncodeRequest(invalid,bytes) && w::DecodeRequest(bytes.data(),bytes.size(),decoded) &&
              Same(decoded,invalid),"full-width opaque request field reaches handler validation");
    }
    {
        auto invalid = request; invalid.version = 2; auto raw = golden; raw[0] = 2;
        BadRequest(invalid,raw,request);
        invalid = request; invalid.requestId = 0; raw = golden;
        for (std::size_t i = 2; i < 6; ++i) raw[i] = 0;
        BadRequest(invalid,raw,request);
    }
    std::uint64_t w::Result::* const resultMembers[] = {&w::Result::episode,&w::Result::partyRef,
        &w::Result::generation,&w::Result::targetCharRef};
    for (std::size_t i = 0; i < 4; ++i) {
        auto invalid = result; invalid.*resultMembers[i] = 0;
        auto raw = resultGolden;
        for (std::size_t j = 0; j < 8; ++j) raw[8+i*8+j] = 0;
        if (i == 0) BadResult(invalid,raw,result);
        else Check(w::EncodeResult(invalid,resultBytes) && resultBytes == raw &&
                   w::DecodeResult(raw.data(),raw.size(),resultDecoded) && Same(resultDecoded,invalid),
                   "zero request context echoed in result");
    }
    {
        auto invalid = result; invalid.version = 2; auto raw = resultGolden; raw[0] = 2;
        BadResult(invalid,raw,result);
        invalid = result; invalid.requestId = 0; raw = resultGolden;
        for (std::size_t i = 2; i < 6; ++i) raw[i] = 0;
        BadResult(invalid,raw,result);
    }
    for (unsigned command = 0; command < 256; ++command) {
        auto value = result; value.command = w::Command(command);
        if (command == 62 || command == 63) {
            Check(w::EncodeResult(value,resultBytes) && w::DecodeResult(resultBytes.data(),resultBytes.size(),resultDecoded) && Same(value,resultDecoded),"both defined command tags");
        } else {
            auto raw = resultGolden; raw[6] = std::uint8_t(command); BadResult(value,raw,result);
        }
    }
    for (unsigned code = 0; code < 256; ++code) {
        auto value = result; value.code = w::Code(code);
        if (code <= 6) {
            Check(w::EncodeResult(value,resultBytes) && w::DecodeResult(resultBytes.data(),resultBytes.size(),resultDecoded) && Same(value,resultDecoded),"all defined result codes");
        } else {
            auto raw = resultGolden; raw[7] = std::uint8_t(code); BadResult(value,raw,result);
        }
    }
    auto upper = request;
    upper.requestId = UINT32_MAX; upper.episode = UINT64_MAX; upper.partyRef = UINT64_MAX;
    upper.generation = UINT64_MAX; upper.viewSerial = UINT64_MAX;
    upper.targetCharRef = UINT64_MAX;
    upper.targetMemberEpoch = UINT64_MAX; upper.targetPresenceSeq = UINT64_MAX; upper.targetAlias = UINT32_MAX;
    Check(w::EncodeRequest(upper,bytes) && w::DecodeRequest(bytes.data(),bytes.size(),decoded) && Same(upper,decoded),"full-width request unsigned boundaries");
    upper.targetAlias = 0;
    Check(w::EncodeRequest(upper,bytes) && w::DecodeRequest(bytes.data(),bytes.size(),decoded) && Same(upper,decoded),"zero target alias allowed");
    auto upperResult = result;
    upperResult.requestId = UINT32_MAX; upperResult.episode = UINT64_MAX; upperResult.partyRef = UINT64_MAX;
    upperResult.generation = UINT64_MAX; upperResult.targetCharRef = upper.targetCharRef;
    Check(w::EncodeResult(upperResult,resultBytes) && w::DecodeResult(resultBytes.data(),resultBytes.size(),resultDecoded) && Same(upperResult,resultDecoded),"result context is not truncated to u32");
    for (const auto code : {w::Code::StaleParty,w::Code::StaleTarget}) {
        auto stale = result; stale.code = code; stale.partyRef = 0;
        stale.generation = 0; stale.targetCharRef = 0;
        Check(w::EncodeResult(stale,resultBytes) && w::DecodeResult(resultBytes.data(),resultBytes.size(),resultDecoded) &&
              Same(stale,resultDecoded),"stale error echoes zero request fields");
        stale.partyRef = stale.generation = stale.targetCharRef = UINT64_MAX;
        Check(w::EncodeResult(stale,resultBytes) && w::DecodeResult(resultBytes.data(),resultBytes.size(),resultDecoded) &&
              Same(stale,resultDecoded),"stale error echoes high-bit request fields");
    }
    w::Request zeroContext; zeroContext.requestId = 1;
    Check(w::EncodeRequest(zeroContext,bytes) && w::DecodeRequest(bytes.data(),bytes.size(),decoded) &&
          Same(zeroContext,decoded),"all-zero context and diagnostic serial parse for handler disposition");
    for (std::uint64_t i = 1; i <= 5000; ++i) {
        auto value = upper; value.episode -= i; value.partyRef -= i*3; value.generation -= i*5;
        value.targetCharRef -= i*7; value.targetMemberEpoch -= i*11; value.targetPresenceSeq -= i*13;
        value.targetAlias = std::uint32_t(i*17);
        Check(w::EncodeRequest(value,bytes) && w::DecodeRequest(bytes.data(),bytes.size(),decoded) && Same(value,decoded),"request sampled full-width roundtrip");
        auto reply = upperResult; reply.partyRef = value.partyRef; reply.targetCharRef = value.targetCharRef;
        reply.code = w::Code(i%7); reply.command = i%2 ? w::Command::Kick : w::Command::Delegate;
        Check(w::EncodeResult(reply,resultBytes) && w::DecodeResult(resultBytes.data(),resultBytes.size(),resultDecoded) && Same(reply,resultDecoded),"result sampled full-width roundtrip");
    }
    std::printf("party_command_v2_wire_tests: %u checks, %u failures\n",checks,failures);
    return failures ? 1 : 0;
}
