#include "Exp16WireDispatch.h"
#include "PacketStream.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace w = Exp16WireDispatch;
namespace v2 = GameplayV2Wire;
using mmo::client::PacketStream;
using mmo::client::ServerFrame;
static unsigned checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr, "FAIL wire stream line %d\n", __LINE__); std::exit(1); } } while (false)

static w::SendContext Accepted()
{ return {w::Profile::Exp16, true, true, true, true, 2}; }

// The real server-side preparation output enters the real client framer.
// This is a component interoperability test; it does not authorize a session or
// open a listener, and cannot establish database commit or startup readiness.
static std::vector<uint8_t> Stream(uint64_t value, std::size_t count)
{
    w::ExpFrame xp;
    w::DeathFrame death;
    CHECK(w::PrepareExp(Accepted(), {value, v2::MaxExp, 1000}, xp));
    CHECK(w::PrepareDeath(Accepted(), {17, 23, value, 31}, death));
    std::vector<v2::RankingEntry> rows(count);
    for (std::size_t i = 0; i < count; ++i) {
        rows[i].playerId = static_cast<uint32_t>(i + 1);
        rows[i].name[0] = 'A';
        rows[i].guild[0] = 'G';
        rows[i].level = 1000;
        rows[i].exp = value;
    }
    w::RankingBatch ranking;
    CHECK(w::PrepareRankings(Accepted(), rows, ranking));
    std::vector<uint8_t> bytes(xp.bytes.begin(), xp.bytes.end());
    bytes.insert(bytes.end(), death.bytes.begin(), death.bytes.end());
    bytes.insert(bytes.end(), ranking.bytes.begin(), ranking.bytes.end());
    return bytes;
}

static void Consume(const ServerFrame& frame, std::size_t index, uint64_t value, std::size_t count)
{
    if (index == 0) {
        CHECK(frame.type == PacketType::S2C_ExpUpdate64 && frame.payload.size() == 20);
        v2::ExpUpdate xp;
        CHECK(v2::DecodeExp(2, frame.payload.data(), frame.payload.size(), xp));
        CHECK(xp.current == value && xp.required == v2::MaxExp && xp.level == 1000);
    } else if (index == 1) {
        CHECK(frame.type == PacketType::S2C_MonsterDie64 && frame.payload.size() == 20);
        v2::MonsterDeath death;
        CHECK(v2::DecodeDeath(2, frame.payload.data(), frame.payload.size(), death));
        CHECK(death.monsterId == 17 && death.killerId == 23 && death.exp == value && death.gold == 31);
    } else if (index == 2) {
        CHECK(frame.type == PacketType::S2C_LeaderboardData && frame.payload.size() == 4);
        // Independent little-endian read: do not use a ranking encoder as oracle.
        uint32_t actual = 0;
        for (unsigned i = 0; i < 4; ++i)
            actual |= uint32_t(static_cast<unsigned char>(frame.payload[i])) << (8u * i);
        CHECK(actual == count);
    } else {
        CHECK(index < 3 + count);
        CHECK(frame.type == PacketType::S2C_LeaderboardEntry64 && frame.payload.size() == 78);
        v2::RankingEntry row;
        CHECK(v2::DecodeRanking(2, frame.payload.data(), frame.payload.size(), row));
        CHECK(row.playerId == index - 2 && row.level == 1000 && row.exp == value);
        CHECK(row.name[0] == 'A' && row.guild[0] == 'G');
    }
}

static void Drain(PacketStream& parser, std::size_t& received, uint64_t value, std::size_t count)
{
    ServerFrame frame;
    for (;;) {
        const auto result = parser.Next(frame);
        CHECK(result != PacketStream::Result::Invalid);
        if (result == PacketStream::Result::Pending) break;
        Consume(frame, received++, value, count);
    }
}

int main()
{
    for (uint64_t value : {UINT64_C(4294967295), UINT64_C(4294967296),
                           UINT64_C(9007199254740993), v2::MaxExp}) {
        // Every possible split traverses both the six-byte outer header and all
        // payload boundaries, including the count-header / first-entry seam.
        const auto bytes = Stream(value, 1);
        for (std::size_t split = 0; split <= bytes.size(); ++split) {
            PacketStream parser(2);
            std::size_t received = 0;
            CHECK(parser.Append(reinterpret_cast<const char*>(bytes.data()), split));
            Drain(parser, received, value, 1);
            CHECK(parser.Append(reinterpret_cast<const char*>(bytes.data() + split), bytes.size() - split));
            Drain(parser, received, value, 1);
            CHECK(received == 4 && parser.BufferedBytes() == 0);
        }
        // Empty and maximum ranking batches, one byte at a time as well as
        // coalesced reads, exercise actual framing compaction and reset.
        for (std::size_t count : {std::size_t{0}, w::RankingLimit}) {
            const auto batch = Stream(value, count);
            for (std::size_t chunk : {std::size_t{1}, std::size_t{7}, std::size_t{97}, batch.size()}) {
                PacketStream parser(2);
                std::size_t received = 0;
                for (std::size_t offset = 0; offset < batch.size();) {
                    const auto length = (std::min)(chunk, batch.size() - offset);
                    CHECK(parser.Append(reinterpret_cast<const char*>(batch.data() + offset), length));
                    offset += length;
                    Drain(parser, received, value, count);
                }
                CHECK(received == count + 3 && parser.BufferedBytes() == 0);
                parser.Clear();
                CHECK(!parser.Failed());
            }
        }
        for (uint32_t build : {0u, 1u, 3u}) {
            PacketStream parser(build);
            CHECK(!parser.Append(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
            CHECK(parser.Failed());
        }
    }
    std::printf("PASS exp16 wire stream: %u checks\n", checks);
}
