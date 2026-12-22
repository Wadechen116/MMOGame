#include "Exp16WireDispatch.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <type_traits>
#include <vector>

namespace w = Exp16WireDispatch;
namespace p = GameplayV2Wire;
static unsigned checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
    std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#condition); std::exit(1); } } while (false)

template<class Bytes> bool Zero(const Bytes& bytes)
{ return std::all_of(bytes.begin(),bytes.end(),[](uint8_t b) { return b == 0; }); }

static w::SendContext Accepted()
{ return {w::Profile::Exp16,true,true,true,true,2}; }

static p::RankingEntry Row()
{
    p::RankingEntry row{};
    row.playerId = 0x01020304u;
    row.name[0] = 'A';
    row.guild[0] = 'G';
    row.level = 1000;
    row.exp = UINT64_C(9007199254740993);
    return row;
}

static void ContextMatrix()
{
    const p::ExpUpdate exp{1,2,3};
    const p::MonsterDeath death{1,0,0,0};
    const std::vector<p::RankingEntry> rows{Row()};
    CHECK(!w::CanPrepare({}));
    for (const auto profile : {w::Profile::Legacy,w::Profile::Exp16,static_cast<w::Profile>(99)}) {
        for (const uint32_t build : {0u,1u,2u,3u,UINT32_MAX}) {
            for (unsigned mask = 0; mask < 16; ++mask) {
                const w::SendContext context{profile,(mask & 1u) != 0,(mask & 2u) != 0,
                    (mask & 4u) != 0,(mask & 8u) != 0,build};
                const bool allowed = profile == w::Profile::Exp16 && mask == 15 && build == 2;
                CHECK(w::CanPrepare(context) == allowed);
                w::ExpFrame ef{}; ef.bytes.fill(0xa5);
                w::DeathFrame df{}; df.bytes.fill(0xa5);
                w::RankingBatch rb{{0xa5,0xa5},777};
                CHECK(w::PrepareExp(context,exp,ef) == allowed);
                CHECK(w::PrepareDeath(context,death,df) == allowed);
                CHECK(w::PrepareRankings(context,rows,rb) == allowed);
                if (!allowed) {
                    CHECK(Zero(ef.bytes)); CHECK(Zero(df.bytes));
                    CHECK(rb.bytes.empty() && rb.entryCount == 0);
                } else {
                    CHECK(ef.bytes[0] == 0x1a && df.bytes[0] == 0x1b);
                    CHECK(rb.entryCount == 1 && rb.bytes.size() == 94);
                }
            }
        }
    }
}

static void LiteralFrames()
{
    static_assert(!std::is_same<w::ExpFrame,w::DeathFrame>::value,"XP and death frames stay different types");
    static_assert(w::ExpFrame::BodySize == 20 && w::DeathFrame::BodySize == 20,"Both bodies are twenty bytes");
    const std::array<uint8_t,26> xp{
        0x1a,0x04,0x14,0,0,0,
        1,0,0,0,0,0,0x20,0,
        0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x7f,
        0xe8,3,0,0};
    w::ExpFrame ef{};
    CHECK(w::PrepareExp(Accepted(),{UINT64_C(9007199254740993),UINT64_C(9223372036854775807),1000},ef));
    CHECK(ef.bytes == xp);

    const std::array<uint8_t,26> die{
        0x1b,0x04,0x14,0,0,0,
        4,3,2,1,8,7,6,5,
        0,0,0,0,1,0,0,0,
        0xff,0xff,0xff,0xff};
    w::DeathFrame df{};
    CHECK(w::PrepareDeath(Accepted(),{0x01020304u,0x05060708u,UINT64_C(4294967296),UINT32_MAX},df));
    CHECK(df.bytes == die);
    CHECK(ef.bytes[0] != df.bytes[0]);

    // A fully hand-written ranking stream: legacy count opcode1023, body4,
    // then one wide entry opcode1052, body78. No native structs/encoder oracle.
    std::vector<uint8_t> expected(94,0);
    expected[0] = 0xff; expected[1] = 3; expected[2] = 4; expected[6] = 1;
    expected[10] = 0x1c; expected[11] = 4; expected[12] = 78;
    expected[16] = 4; expected[17] = 3; expected[18] = 2; expected[19] = 1;
    expected[20] = 'A'; expected[52] = 0xe8; expected[53] = 3;
    expected[54] = 1; expected[60] = 0x20; expected[62] = 'G';
    auto row = Row();
    row.name[2] = 'X'; row.name[31] = static_cast<char>(0xff);
    row.guild[2] = 'Y'; row.guild[31] = static_cast<char>(0xff);
    w::RankingBatch batch{};
    CHECK(w::PrepareRankings(Accepted(),{row},batch));
    CHECK(batch.entryCount == 1 && batch.bytes == expected);
}

static void RankingBoundsAndPublication()
{
    static_assert(w::RankingLimit == 50,"Current product ranking limit is fifty");
    const std::vector<uint8_t> emptyHeader{0xff,3,4,0,0,0,0,0,0,0};
    w::RankingBatch batch{};
    CHECK(w::PrepareRankings(Accepted(),{},batch));
    CHECK(batch.entryCount == 0 && batch.bytes == emptyHeader);

    std::vector<p::RankingEntry> rows(w::RankingLimit,Row());
    CHECK(w::PrepareRankings(Accepted(),rows,batch));
    CHECK(batch.entryCount == 50 && batch.bytes.size() == 4210);
    CHECK(batch.bytes[0] == 0xff && batch.bytes[1] == 3 && batch.bytes[2] == 4);
    CHECK(batch.bytes[6] == 50 && batch.bytes[7] == 0 && batch.bytes[8] == 0 && batch.bytes[9] == 0);
    for (std::size_t n = 0; n < rows.size(); ++n) {
        const std::size_t offset = 10 + n * 84;
        CHECK(batch.bytes[offset] == 0x1c && batch.bytes[offset+1] == 4);
        CHECK(batch.bytes[offset+2] == 78 && batch.bytes[offset+3] == 0 &&
              batch.bytes[offset+4] == 0 && batch.bytes[offset+5] == 0);
    }
    rows.push_back(Row());
    CHECK(!w::PrepareRankings(Accepted(),rows,batch));
    CHECK(batch.bytes.empty() && batch.entryCount == 0);

    rows.assign(w::RankingLimit,Row());
    rows.back().level = 0;
    CHECK(!w::PrepareRankings(Accepted(),rows,batch));
    CHECK(batch.bytes.empty() && batch.entryCount == 0);
    rows.back() = Row();
    CHECK(w::PrepareRankings(Accepted(),rows,batch));
    rows.back().name.fill('x'); // fail only at the final row; no count or prefix escapes
    CHECK(!w::PrepareRankings(Accepted(),rows,batch));
    CHECK(batch.bytes.empty() && batch.entryCount == 0);

    rows.assign(2,Row());
    rows[0].playerId = 2; rows[0].exp = 100;
    rows[1].playerId = 1; rows[1].exp = 10;
    CHECK(w::PrepareRankings(Accepted(),rows,batch));
    CHECK(batch.bytes[16] == 2 && batch.bytes[100] == 1); // preserves caller ranking/visibility order
}

static void DomainsAndUtf8()
{
    w::ExpFrame ef{}; w::DeathFrame df{};
    for (const uint64_t amount : {UINT64_C(0),UINT64_C(4294967295),UINT64_C(4294967296),
                                 UINT64_C(9007199254740993),UINT64_C(9223372036854775807)}) {
        CHECK(w::PrepareExp(Accepted(),{amount,amount,1000},ef));
        CHECK(w::PrepareDeath(Accepted(),{1,0,amount,0},df));
        // Independent octet arithmetic reads the current/reward rather than
        // invoking the product decoder that generated it.
        uint64_t xp = 0, death = 0;
        for (unsigned i = 0; i < 8; ++i) {
            xp += uint64_t(ef.bytes[6+i]) * (UINT64_C(1) << (i*8u));
            death += uint64_t(df.bytes[14+i]) * (UINT64_C(1) << (i*8u));
        }
        CHECK(xp == amount && death == amount);
        auto row = Row(); row.exp = amount;
        w::RankingBatch batch{};
        CHECK(w::PrepareRankings(Accepted(),{row},batch));
        uint64_t ranking = 0;
        for (unsigned i = 0; i < 8; ++i) ranking += uint64_t(batch.bytes[54+i]) * (UINT64_C(1) << (i*8u));
        CHECK(ranking == amount);
    }
    CHECK(!w::PrepareExp(Accepted(),{UINT64_C(9223372036854775808),0,1},ef) && Zero(ef.bytes));
    CHECK(!w::PrepareExp(Accepted(),{0,0,1001},ef) && Zero(ef.bytes));
    CHECK(!w::PrepareDeath(Accepted(),{0,0,0,0},df) && Zero(df.bytes));
    CHECK(!w::PrepareDeath(Accepted(),{1,0,UINT64_MAX,0},df) && Zero(df.bytes));

    const std::vector<std::vector<uint8_t>> bad{
        {0xc0,0x80},{0xc1,0xbf},{0x80},{0xc2,0},{0xe0,0x80,0xaf},
        {0xed,0xa0,0x80},{0xf0,0x80,0x80,0xaf},{0xf4,0x90,0x80,0x80},
        {0xf5,0x80,0x80,0x80},{0xff},{0xe4,0xb8,0},{0xf0,0x9f,0x98,0}};
    for (const auto& bytes : bad) {
        for (const bool guild : {false,true}) {
            auto row = Row(); auto& text = guild ? row.guild : row.name; text = {};
            for (std::size_t i = 0; i < bytes.size(); ++i) text[i] = static_cast<char>(bytes[i]);
            w::RankingBatch batch{{1,2,3},1};
            CHECK(!w::PrepareRankings(Accepted(),{Row(),row},batch));
            CHECK(batch.bytes.empty() && batch.entryCount == 0);
        }
    }
    for (const auto& bytes : std::vector<std::vector<uint8_t>>{
             {0xc2,0x80},{0xdf,0xbf},{0xe0,0xa0,0x80},{0xed,0x9f,0xbf},
             {0xee,0x80,0x80},{0xef,0xbf,0xbf},{0xf0,0x90,0x80,0x80},
             {0xf4,0x8f,0xbf,0xbf},{0xe4,0xb8,0xad}}) {
        auto row = Row(); row.name = {};
        for (std::size_t i = 0; i < bytes.size(); ++i) row.name[i] = static_cast<char>(bytes[i]);
        row.guild = {};
        w::RankingBatch batch{};
        CHECK(w::PrepareRankings(Accepted(),{row},batch));
    }
    auto row = Row(); row.name.fill('A'); row.name.back() = 0;
    w::RankingBatch batch{};
    CHECK(w::PrepareRankings(Accepted(),{row},batch)); // longest terminated ASCII name
    row.name[30] = static_cast<char>(0xc2); // continuation would overwrite the required NUL
    CHECK(!w::PrepareRankings(Accepted(),{row},batch) && batch.bytes.empty());
}

int main()
{
    ContextMatrix(); LiteralFrames(); RankingBoundsAndPublication(); DomainsAndUtf8();
    std::printf("exp16_wire_dispatch_tests: %u checks passed\n",checks);
}
