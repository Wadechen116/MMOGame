#include "ServerProbeWire.h"
#include <cstdio>
#include <limits>

namespace {
int checks = 0, failures = 0;
void Check(bool value, const char* label)
{
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n", label); }
}
}
int main()
{
    namespace w = ServerProbeWire;
    constexpr w::Bytes golden{0x08,0x07,0x06,0x05,0x04,0x03,0x02,0x01,0x0d,0x0c,0x0b,0x0a};
    w::Bytes bytes{};
    Check(w::EncodePing({0x0102030405060708ULL,0x0a0b0c0dU}, bytes) && bytes == golden,
          "ping exact LE golden");
    w::Ping ping;
    Check(w::DecodePing(golden.data(),golden.size(),ping) && ping.nonce == 0x0102030405060708ULL &&
          ping.seq == 0x0a0b0c0dU,"ping LE decode");
    // A client copies both fields; no client clock or claimed RTT is included.
    Check(w::EncodePong({ping.nonce,ping.seq},bytes) && bytes == golden,"pong exact echo golden");
    w::Pong pong;
    Check(w::DecodePong(bytes.data(),bytes.size(),pong) && pong.nonce == ping.nonce && pong.seq == ping.seq,
          "pong LE decode");
    Check(w::EncodePing({1,0},bytes) && w::DecodePing(bytes.data(),bytes.size(),ping) && ping.seq == 0,
          "sequence zero is valid after wrap");
    Check(w::EncodePong({UINT64_MAX,UINT32_MAX},bytes) && w::DecodePong(bytes.data(),bytes.size(),pong) &&
          pong.nonce == UINT64_MAX && pong.seq == UINT32_MAX,"unsigned maximum roundtrip");
    bytes.fill(0xff);
    Check(!w::EncodePing({},bytes) && bytes == w::Bytes{},"invalid ping clears output");
    bytes.fill(0xff);
    Check(!w::EncodePong({},bytes) && bytes == w::Bytes{},"invalid pong clears output");
    ping = {1,1}; pong = {1,1};
    Check(!w::DecodePing(nullptr,w::kBodySize,ping) && ping.nonce == 0 && ping.seq == 0,"null ping clears output");
    Check(!w::DecodePong(nullptr,w::kBodySize,pong) && pong.nonce == 0 && pong.seq == 0,"null pong clears output");
    const w::Bytes zero{};
    Check(!w::DecodePing(zero.data(),zero.size(),ping),"zero nonce ping rejected");
    Check(!w::DecodePong(zero.data(),zero.size(),pong),"zero nonce pong rejected");
    for (std::size_t size = 0; size < 32; ++size) {
        if (size == w::kBodySize) continue;
        ping = {1,1}; pong = {1,1};
        Check(!w::DecodePing(golden.data(),size,ping) && ping.nonce == 0 && ping.seq == 0,"ping exact size");
        Check(!w::DecodePong(golden.data(),size,pong) && pong.nonce == 0 && pong.seq == 0,"pong exact size");
    }
    Check(!w::DecodePing(golden.data(),std::numeric_limits<std::size_t>::max(),ping),"oversized ping refused before read");
    Check(!w::DecodePong(golden.data(),std::numeric_limits<std::size_t>::max(),pong),"oversized pong refused before read");
    std::uint64_t sample = 0x917ac3be529146dfULL;
    for (unsigned i = 0; i < 5000; ++i) {
        // Deterministic test data only, not a production random source.
        sample ^= sample << 13; sample ^= sample >> 7; sample ^= sample << 17;
        const std::uint64_t nonce = sample ? sample : 1;
        const auto seq = std::uint32_t(sample >> 32);
        Check(w::EncodePing({nonce,seq},bytes) && w::DecodePing(bytes.data(),bytes.size(),ping) &&
              ping.nonce == nonce && ping.seq == seq,"ping sampled roundtrip");
        Check(w::EncodePong({ping.nonce,ping.seq},bytes) && w::DecodePong(bytes.data(),bytes.size(),pong) &&
              pong.nonce == nonce && pong.seq == seq,"pong sampled roundtrip");
    }
    std::printf("server_probe_wire_tests: %d checks, %d failures\n",checks,failures);
    return failures ? 1 : 0;
}
