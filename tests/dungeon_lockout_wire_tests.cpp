#include "DungeonLockoutWire.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>

namespace {
namespace w = DungeonLockoutWire;
int checks = 0;
int failures = 0;
void Check(bool condition, const char* label)
{
    ++checks;
    if (!condition) { ++failures; std::printf("FAIL %s\n", label); }
}
bool Equal(const w::Message& a, const w::Message& b)
{
    if (a.kind != b.kind || a.complete != b.complete || a.status != b.status || a.requestId != b.requestId ||
        a.snapshotVersion != b.snapshotVersion || a.periodEndsInMs != b.periodEndsInMs || a.count != b.count)
        return false;
    for (std::size_t i = 0; i < w::kMaxRows; ++i)
        if (a.rows[i].templateMap != b.rows[i].templateMap || a.rows[i].difficulty != b.rows[i].difficulty ||
            a.rows[i].entriesLeft != b.rows[i].entriesLeft || a.rows[i].boundSeq != b.rows[i].boundSeq) return false;
    return true;
}
w::Message Sentinel()
{
    w::Message value{};
    value.kind = w::Kind::QueryReply;
    value.complete = true;
    value.status = 0x101;
    value.requestId = 0x12345678;
    value.snapshotVersion = 0xabcdef01;
    value.periodEndsInMs = 0x98765432;
    value.count = 16;
    for (std::size_t i = 0; i < w::kMaxRows; ++i)
        value.rows[i] = {static_cast<std::uint32_t>(i + 1), 3, 255, 17};
    return value;
}
void RejectDecode(const void* data, std::size_t size, const char* label)
{
    const auto before = Sentinel();
    auto value = before;
    Check(!w::Decode(data, size, value), label);
    Check(Equal(value, before), "decode failure leaves full output unchanged");
}
void RejectEncode(const w::Message& value, const char* label)
{
    w::Body body{};
    body.bytes.fill(0xa5);
    body.size = 0x1234;
    const auto before = body;
    Check(!w::Encode(value, body), label);
    Check(body.bytes == before.bytes && body.size == before.size, "encode failure leaves full output unchanged");
}
w::Message OneRow()
{
    w::Message value{};
    value.snapshotVersion = 42;
    value.periodEndsInMs = 3600000;
    value.count = 1;
    value.rows[0] = {0x1001, 1, 2, 5};
    return value;
}
void RoundTrip(const w::Message& value)
{
    w::Body body{};
    Check(w::Encode(value, body), "valid encode");
    Check(body.size == w::kHeaderSize + w::kRowSize * value.count, "exact encoded length");
    w::Message decoded{};
    Check(w::Decode(body.bytes.data(), body.size, decoded) && Equal(value, decoded), "all fields roundtrip");
    w::Body second{};
    Check(w::Encode(decoded, second) && body.bytes == second.bytes && body.size == second.size,
          "canonical byte roundtrip including zero unused buffer");
}
void TestGolden()
{
    const std::array<std::uint8_t, 32> push{
        1,1,0,0,0,0,0,0,0,0,0,0,0x2a,0,0,0,0x80,0xee,0x36,0,
        1,0x10,0,0,1,2,0,0,5,0,0,0};
    const std::array<std::uint8_t, 20> error{1,0,1,0,1,1,0,0,9,0,0,0,0,0,0,0,0,0,0,0};
    w::Body body{};
    Check(w::Encode(OneRow(), body) && body.size == push.size() &&
          std::equal(push.begin(), push.end(), body.bytes.begin()), "Rev4 push golden");
    w::Message value{};
    Check(w::Decode(push.data(), push.size(), value) && Equal(value, OneRow()), "push golden decode");
    value = {};
    value.kind = w::Kind::QueryReply;
    value.status = 0x101;
    value.requestId = 9;
    Check(w::Encode(value, body) && body.size == error.size() &&
          std::equal(error.begin(), error.end(), body.bytes.begin()), "Rev4 query error golden");
    w::Message decoded{};
    Check(w::Decode(error.data(), error.size(), decoded) && Equal(value, decoded), "error golden decode");
    // Independent multibyte vector, including each high byte and unlimited count.
    const std::array<std::uint8_t, 32> endian{
        1,1,1,1,0,0,0,0,0x78,0x56,0x34,0x12,0xef,0xcd,0xab,0x89,0xff,0xff,0xff,0xff,
        0x98,0xba,0xdc,0xfe,3,255,0,0,0xff,0xff,0xff,0x7f};
    Check(w::Decode(endian.data(), endian.size(), decoded) && decoded.kind == w::Kind::QueryReply &&
          decoded.complete && decoded.requestId == 0x12345678 && decoded.snapshotVersion == 0x89abcdef &&
          decoded.periodEndsInMs == UINT32_MAX && decoded.rows[0].templateMap == 0xfedcba98 &&
          decoded.rows[0].difficulty == 3 && decoded.rows[0].entriesLeft == 255 &&
          decoded.rows[0].boundSeq == 0x7fffffff, "independent LE high-byte decode");
    Check(w::Encode(decoded, body) && std::equal(endian.begin(), endian.end(), body.bytes.begin()),
          "independent LE encode");
    RoundTrip(decoded);
}
void TestMalformed()
{
    w::Body good{};
    Check(w::Encode(OneRow(), good), "malformed fixture encode");
    for (std::size_t size = 0; size < w::kMaxBodySize + 10; ++size)
        if (size != good.size) RejectDecode(good.bytes.data(), size, "reject every wrong fixture size");
    RejectDecode(nullptr, good.size, "null input");
    RejectDecode(good.bytes.data(), std::numeric_limits<std::size_t>::max(), "maximum size rejected before read");
    for (unsigned version = 0; version < 256; ++version) {
        if (version == 1) continue;
        auto bad = good; bad.bytes[0] = static_cast<std::uint8_t>(version);
        RejectDecode(bad.bytes.data(), bad.size, "unknown version");
    }
    for (const std::size_t offset : {std::size_t(6), std::size_t(7), std::size_t(26), std::size_t(27)})
        for (unsigned bit = 0; bit < 8; ++bit) {
            auto bad = good; bad.bytes[offset] = static_cast<std::uint8_t>(1u << bit);
            RejectDecode(bad.bytes.data(), bad.size, "reserved bit nonzero");
        }
    for (unsigned flag = 2; flag < 256; ++flag) {
        auto bad = good; bad.bytes[3] = static_cast<std::uint8_t>(flag);
        RejectDecode(bad.bytes.data(), bad.size, "unknown flag bits");
    }
    for (unsigned kind = 2; kind < 256; ++kind) {
        auto bad = good; bad.bytes[2] = static_cast<std::uint8_t>(kind);
        RejectDecode(bad.bytes.data(), bad.size, "unknown kind");
    }
    for (unsigned count = 17; count < 256; ++count) {
        auto bad = good; bad.bytes[1] = static_cast<std::uint8_t>(count);
        RejectDecode(bad.bytes.data(), bad.size, "row count out of bounds");
    }
    for (unsigned difficulty = 4; difficulty < 256; ++difficulty) {
        auto bad = good; bad.bytes[24] = static_cast<std::uint8_t>(difficulty);
        RejectDecode(bad.bytes.data(), bad.size, "difficulty out of bounds");
    }
    auto bad = good; bad.bytes[3] = 1;
    RejectDecode(bad.bytes.data(), bad.size, "Push cannot be Complete");
    bad = good; bad.bytes[8] = 1;
    RejectDecode(bad.bytes.data(), bad.size, "Push requestId must be zero");
    bad = good; bad.bytes[4] = 1;
    RejectDecode(bad.bytes.data(), bad.size, "Push status must be zero");
    bad = good; bad.bytes[12] = 0;
    RejectDecode(bad.bytes.data(), bad.size, "successful snapshot version cannot be zero");
    bad = good; bad.bytes[20] = bad.bytes[21] = 0;
    RejectDecode(bad.bytes.data(), bad.size, "templateMap cannot be zero");
    bad = good; bad.bytes[31] = 0x80;
    RejectDecode(bad.bytes.data(), bad.size, "boundSeq high bit is invalid");
    bad = good; bad.bytes[2] = 1;
    RejectDecode(bad.bytes.data(), bad.size, "QueryReply requestId cannot be zero");

    auto value = OneRow(); value.count = 17; RejectEncode(value, "encode oversized rows");
    value = OneRow(); value.kind = static_cast<w::Kind>(2); RejectEncode(value, "encode bad kind");
    value = OneRow(); value.complete = true; RejectEncode(value, "encode Complete push");
    value = OneRow(); value.requestId = 1; RejectEncode(value, "encode push requestId");
    value = OneRow(); value.status = 1; RejectEncode(value, "encode nonzero push status");
    value = OneRow(); value.snapshotVersion = 0; RejectEncode(value, "encode zero version");
    value = OneRow(); value.rows[0].templateMap = 0; RejectEncode(value, "encode zero template");
    value = OneRow(); value.rows[0].difficulty = 4; RejectEncode(value, "encode bad difficulty");
    value = OneRow(); value.rows[0].boundSeq = 0x80000000; RejectEncode(value, "encode bad sequence");
    value = OneRow(); value.count = 2; value.rows[1] = value.rows[0];
    RejectEncode(value, "duplicate row keys rejected");
    // Construct duplicate row wire without relying on the rejecting encoder.
    bad = good; bad.bytes[1] = 2; bad.size += w::kRowSize;
    std::copy_n(good.bytes.begin() + 20, 12, bad.bytes.begin() + 32);
    RejectDecode(bad.bytes.data(), bad.size, "duplicate wire keys rejected as whole packet");
    value.rows[1].difficulty = 2; RoundTrip(value); // same map, different difficulty is a different key.
    value.rows[1].difficulty = 1; value.rows[1].templateMap += 1; RoundTrip(value);
}
void TestStatuses()
{
    // Independent explicit set, including the removed 0x103 and every undefined u16.
    for (unsigned status = 0; status <= 65535; ++status) {
        const bool known = status <= 17 || status == 256 || status == 257 || status == 258 ||
            status == 260 || status == 261;
        w::Message value{};
        value.kind = w::Kind::QueryReply;
        value.requestId = UINT32_MAX;
        value.status = static_cast<std::uint16_t>(status);
        value.snapshotVersion = status == 0 ? 1 : 0;
        w::Body body{};
        if (known) {
            RoundTrip(value);
            // Owner clarification: Complete on errors is malformed; successful
            // QueryReply may describe a complete catalog.
            value.complete = true;
            if (status == 0) RoundTrip(value);
            else RejectEncode(value, "error Complete flag refused");
        } else {
            RejectEncode(value, "unknown/removed status refused");
        }
        // Build raw error/success header independently to exercise decoder too.
        body.size = 20;
        body.bytes[0] = 1; body.bytes[2] = 1;
        body.bytes[4] = static_cast<std::uint8_t>(status);
        body.bytes[5] = static_cast<std::uint8_t>(status >> 8);
        body.bytes[8] = 1; body.bytes[12] = status == 0 ? 1 : 0;
        if (known) {
            w::Message decoded{};
            Check(w::Decode(body.bytes.data(), body.size, decoded) && decoded.status == status,
                  "every defined status decode");
            if (status != 0) {
                body.bytes[3] = 1;
                RejectDecode(body.bytes.data(), body.size, "every defined error rejects Complete flag");
            }
        } else RejectDecode(body.bytes.data(), body.size, "every unknown status decode refused");
    }
    w::Message error{};
    error.kind = w::Kind::QueryReply; error.requestId = 1; error.status = 0x101;
    auto bad = error; bad.snapshotVersion = 1; RejectEncode(bad, "error snapshot must be zero");
    bad = error; bad.periodEndsInMs = 1; RejectEncode(bad, "error period must be zero");
    bad = error; bad.requestId = 0; RejectEncode(bad, "error requestId cannot be zero");
    bad = error; bad.count = 1; bad.rows[0] = {1,0,1,0}; RejectEncode(bad, "error cannot contain rows");
    w::Body body{};
    Check(w::Encode(error, body), "error fixture encode");
    for (const std::size_t offset : {std::size_t(12), std::size_t(16)}) {
        auto bytes = body; bytes.bytes[offset] = 1;
        RejectDecode(bytes.bytes.data(), bytes.size, "error nonzero version or period");
    }
    auto bytes = body; bytes.bytes[1] = 1; bytes.size = 32; bytes.bytes[20] = 1;
    RejectDecode(bytes.bytes.data(), bytes.size, "error wire cannot contain rows");
}
void TestLimitsAndSamples()
{
    for (unsigned count = 0; count <= w::kMaxRows; ++count)
        for (unsigned left = 0; left <= 255; ++left) {
            w::Message value{};
            value.kind = w::Kind::QueryReply;
            value.requestId = 1;
            value.complete = (left & 1u) != 0;
            value.snapshotVersion = UINT32_MAX;
            value.periodEndsInMs = UINT32_MAX;
            value.count = static_cast<std::uint8_t>(count);
            for (unsigned i = 0; i < count; ++i)
                value.rows[i] = {UINT32_MAX - i, static_cast<std::uint8_t>(i % 4),
                                 static_cast<std::uint8_t>(left), i % 2 ? 0x7fffffffU : 0};
            RoundTrip(value);
        }
    std::uint32_t sample = 0x12345678;
    for (unsigned run = 0; run < 5000; ++run) {
        sample = sample * 1664525u + 1013904223u; // deterministic non-security fixture values.
        w::Message value{};
        value.count = static_cast<std::uint8_t>(sample % 17);
        value.snapshotVersion = sample ? sample : 1;
        value.periodEndsInMs = sample ^ 0x98765432;
        value.kind = run % 2 ? w::Kind::QueryReply : w::Kind::Push;
        value.requestId = value.kind == w::Kind::Push ? 0 : value.snapshotVersion;
        value.complete = value.kind == w::Kind::QueryReply && (run & 2u) != 0;
        for (unsigned i = 0; i < value.count; ++i)
            value.rows[i] = {i + 1, static_cast<std::uint8_t>((sample >> i) % 4),
                static_cast<std::uint8_t>(sample >> i), (sample >> i) & 0x7fffffffU};
        RoundTrip(value);
    }
}
} // namespace

int main()
{
    TestGolden();
    TestMalformed();
    TestStatuses();
    TestLimitsAndSamples();
    std::printf("dungeon_lockout_wire_tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
