#include "ServiceFrame.h"
#include <array>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace mmo::services;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

static Frame Example()
{
    return {0x8123, UINT64_C(0xfedcba9876543210), UINT64_C(0x0123456789abcdef),
        UINT64_C(0x8000000000000001), UINT64_C(0xfffffffffffffffe), {0x00, 0x7f, 0x80, 0xff}};
}

static bool Equal(const Frame& a, const Frame& b)
{
    return a.type == b.type && a.requestHi == b.requestHi && a.requestLo == b.requestLo &&
        a.sourceNode == b.sourceNode && a.sourceBoot == b.sourceBoot && a.payload == b.payload;
}

static void CheckGoldenAndSplits()
{
    const std::vector<uint8_t> golden{
        0x4d, 0x4d, 0x4f, 0x49, 0x01, 0x00, 0x30, 0x00,
        0x34, 0x00, 0x00, 0x00, 0x23, 0x81, 0x00, 0x00,
        0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
        0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01,
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,
        0xfe, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x00, 0x7f, 0x80, 0xff
    };
    CHECK(EncodeFrame(Example()) == golden);
    for (size_t split = 0; split <= golden.size(); ++split)
    {
        FrameDecoder decoder;
        size_t delivered = 0;
        const FrameDecoder::Handler receive = [&](Frame&& frame) {
            ++delivered;
            CHECK(Equal(frame, Example()));
            CHECK(decoder.BufferedBytes() == 0); // decoder handed off its only payload buffer
            return true;
        };
        CHECK(decoder.Feed(golden.data(), split, receive));
        CHECK(delivered == (split == golden.size() ? 1u : 0u));
        CHECK(decoder.Feed(golden.data() + split, golden.size() - split, receive));
        CHECK(delivered == 1 && decoder.BufferedBytes() == 0 && decoder.EndOfInput());
    }
    FrameDecoder decoder;
    size_t delivered = 0;
    for (size_t byte = 0; byte < golden.size(); ++byte)
    {
        CHECK(decoder.Feed(golden.data() + byte, 1, [&](Frame&& frame) {
            ++delivered;
            CHECK(Equal(frame, Example()));
            return true;
        }));
        CHECK(decoder.BufferedBytes() == (byte + 1 == golden.size() ? 0 : byte + 1));
    }
    CHECK(delivered == 1 && decoder.EndOfInput());
}

static void CheckCoalescedAndBoundedInput()
{
    auto first = Example();
    auto second = Example(); second.type = 1; second.requestHi = 0; second.requestLo = 1; second.payload.clear();
    auto third = Example(); third.type = 65535; third.requestHi = 1; third.requestLo = 0; third.payload = {1, 2, 3};
    const std::vector<Frame> expected{first, second, third};
    std::vector<uint8_t> stream;
    for (const auto& frame : expected)
    {
        const auto bytes = EncodeFrame(frame);
        stream.insert(stream.end(), bytes.begin(), bytes.end());
    }
    FrameDecoder decoder;
    size_t count = 0;
    CHECK(decoder.Feed(stream.data(), stream.size(), [&](Frame&& frame) {
        CHECK(count < expected.size() && Equal(frame, expected[count++]));
        CHECK(decoder.BufferedBytes() == 0);
        return true;
    }));
    CHECK(count == expected.size() && decoder.EndOfInput());

    // One Feed call exceeds the parser's entire frame budget. It must stream
    // synchronous callbacks, retaining no batch-sized accumulator internally.
    const auto bytes = EncodeFrame(first);
    constexpr size_t Repetitions = 30000;
    stream.clear();
    stream.reserve(bytes.size() * Repetitions);
    for (size_t i = 0; i < Repetitions; ++i) stream.insert(stream.end(), bytes.begin(), bytes.end());
    CHECK(stream.size() > ServiceMaxFrameBytes);
    count = 0;
    CHECK(decoder.Feed(stream.data(), stream.size(), [&](Frame&& frame) {
        ++count;
        CHECK(Equal(frame, first) && decoder.BufferedBytes() == 0);
        return true;
    }));
    CHECK(count == Repetitions && decoder.BufferedBytes() == 0 && decoder.EndOfInput());
}

static void CheckMaximumPayloadAndEncodeValidation()
{
    auto frame = Example();
    frame.payload.resize(ServiceMaxFrameBytes - ServiceHeaderBytes);
    for (size_t i = 0; i < frame.payload.size(); ++i) frame.payload[i] = static_cast<uint8_t>(i % 251);
    const auto encoded = EncodeFrame(frame);
    CHECK(encoded.size() == ServiceMaxFrameBytes);
    CHECK(encoded[8] == 0 && encoded[9] == 0 && encoded[10] == 0x10 && encoded[11] == 0);
    FrameDecoder decoder;
    size_t delivered = 0;
    constexpr size_t Chunk = 997;
    for (size_t offset = 0; offset < encoded.size();)
    {
        const size_t count = (std::min)(Chunk, encoded.size() - offset);
        CHECK(decoder.Feed(encoded.data() + offset, count, [&](Frame&& decoded) {
            ++delivered;
            CHECK(Equal(decoded, frame));
            return true;
        }));
        CHECK(decoder.BufferedBytes() <= ServiceMaxFrameBytes);
        offset += count;
    }
    CHECK(delivered == 1 && decoder.EndOfInput());

    const auto rejects = [](const Frame& invalid) {
        try { static_cast<void>(EncodeFrame(invalid)); }
        catch (const std::invalid_argument&) { return true; }
        return false;
    };
    frame.payload.push_back(0);
    CHECK(rejects(frame));
    frame = Example(); frame.type = 0;
    CHECK(rejects(frame));
    frame = Example(); frame.requestHi = 0; frame.requestLo = 0;
    CHECK(rejects(frame));
    frame = Example(); frame.sourceNode = 0;
    CHECK(rejects(frame));
    frame = Example(); frame.sourceBoot = 0;
    CHECK(rejects(frame));
}

static void CheckInvalidHeadersAndPoison()
{
    const auto good = EncodeFrame(Example());
    const auto checkInvalid = [&](const std::vector<uint8_t>& bytes, FrameError expected) {
        FrameDecoder decoder;
        size_t callbacks = 0;
        const FrameDecoder::Handler receive = [&](Frame&&) { ++callbacks; return true; };
        CHECK(!decoder.Feed(bytes.data(), bytes.size(), receive));
        CHECK(decoder.Error() == expected && decoder.BufferedBytes() == 0 && callbacks == 0);
        CHECK(!decoder.Feed(good.data(), good.size(), receive));
        CHECK(!decoder.Feed(nullptr, 0, receive) && !decoder.EndOfInput());
        CHECK(decoder.Error() == expected && callbacks == 0);
        decoder.Reset();
        CHECK(decoder.Error() == FrameError::None && decoder.BufferedBytes() == 0);
        CHECK(decoder.Feed(good.data(), good.size(), receive));
        CHECK(callbacks == 1 && decoder.EndOfInput());
    };
    for (size_t offset = 0; offset < 4; ++offset)
    {
        auto bad = good; bad[offset] = 0;
        checkInvalid(bad, FrameError::InvalidHeader);
    }
    for (const size_t offset : {size_t(4), size_t(5), size_t(6), size_t(7), size_t(14), size_t(15)})
    {
        auto bad = good; bad[offset] ^= 0x80;
        checkInvalid(bad, FrameError::InvalidHeader);
    }
    {
        auto bad = good; bad[12] = 0; bad[13] = 0;
        checkInvalid(bad, FrameError::InvalidHeader);
        bad = good;
        std::fill(bad.begin() + 16, bad.begin() + 32, uint8_t(0));
        checkInvalid(bad, FrameError::InvalidHeader);
        bad = good;
        std::fill(bad.begin() + 32, bad.begin() + 40, uint8_t(0));
        checkInvalid(bad, FrameError::InvalidHeader);
        bad = good;
        std::fill(bad.begin() + 40, bad.begin() + 48, uint8_t(0));
        checkInvalid(bad, FrameError::InvalidHeader);
    }
    const uint32_t lengths[] = {0, 1, 47, 1024 * 1024 + 1, (std::numeric_limits<uint32_t>::max)()};
    for (const auto length : lengths)
    {
        // Supply only the header. UINT32_MAX must fail BEFORE reserving a body
        // or waiting for one, rather than throwing bad_alloc on attacker input.
        std::vector<uint8_t> bad(good.begin(), good.begin() + ServiceHeaderBytes);
        for (size_t i = 0; i < 4; ++i) bad[8 + i] = static_cast<uint8_t>(length >> (8 * i));
        checkInvalid(bad, length > ServiceMaxFrameBytes ? FrameError::FrameTooLarge : FrameError::InvalidHeader);
    }
    FrameDecoder decoder;
    CHECK(decoder.Feed(nullptr, 0, {}));
    CHECK(!decoder.Feed(nullptr, 1, {}));
    CHECK(decoder.Error() == FrameError::InvalidHeader);
}

static void CheckRejectedHandlerAndTruncation()
{
    const auto good = EncodeFrame(Example());
    auto stream = good;
    stream.insert(stream.end(), good.begin(), good.end());
    FrameDecoder decoder;
    size_t calls = 0;
    CHECK(!decoder.Feed(stream.data(), stream.size(), [&](Frame&&) { ++calls; return false; }));
    CHECK(calls == 1 && decoder.Error() == FrameError::HandlerRejected && decoder.BufferedBytes() == 0);
    CHECK(!decoder.Feed(stream.data(), stream.size(), [&](Frame&&) { ++calls; return true; }));
    CHECK(calls == 1 && !decoder.EndOfInput());
    decoder.Reset();
    CHECK(!decoder.Feed(good.data(), good.size(), {}));
    CHECK(decoder.Error() == FrameError::HandlerRejected);
    decoder.Reset();
    bool threw = false;
    try
    {
        decoder.Feed(good.data(), good.size(), [](Frame&&) -> bool { throw std::runtime_error("handler failure"); });
    }
    catch (const std::runtime_error&) { threw = true; }
    CHECK(threw && decoder.Error() == FrameError::HandlerRejected);
    CHECK(!decoder.Feed(nullptr, 0, {}));

    for (size_t length = 1; length < good.size(); ++length)
    {
        decoder.Reset();
        CHECK(decoder.Feed(good.data(), length, [](Frame&&) { return true; }));
        CHECK(decoder.Error() == FrameError::None && decoder.BufferedBytes() == length);
        CHECK(!decoder.EndOfInput() && decoder.Error() == FrameError::InvalidHeader);
    }
    decoder.Reset();
    CHECK(decoder.EndOfInput() && decoder.Error() == FrameError::None);
    CHECK(decoder.Feed(good.data(), good.size(), [](Frame&&) { return true; }));
    CHECK(decoder.EndOfInput());
}

int main()
{
    try
    {
        CheckGoldenAndSplits();
        CheckCoalescedAndBoundedInput();
        CheckMaximumPayloadAndEncodeValidation();
        CheckInvalidHeadersAndPoison();
        CheckRejectedHandlerAndTruncation();
    }
    catch (const std::exception& error)
    {
        std::printf("FAIL service_frame_tests: %s\n", error.what());
        return 1;
    }
    std::puts("service_frame_tests: explicit-LE golden, all splits, bounded coalescing, max payload and poisoned errors passed");
    return 0;
}
