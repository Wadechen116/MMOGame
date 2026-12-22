#include "GameplayV2Wire.h"
#include "Protocol.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <type_traits>

namespace {
using namespace GameplayV2Wire;
unsigned checks = 0;
void Check(bool yes, int line)
{
    ++checks;
    if (!yes) { std::fprintf(stderr,"FAIL gameplay v2 wire line %d\n",line); std::exit(1); }
}
#define CHECK(value) Check(bool(value),__LINE__)
template<class Bytes> bool Zero(const Bytes& bytes)
{ return std::all_of(bytes.begin(),bytes.end(),[](uint8_t b) { return b == 0; }); }
const auto known = [](uint16_t id) { return id <= 6 || id == 0x1234 || id == 65535; };

void GoldenPackets()
{
    // Hand-written little-endian fixtures, independent of native structure layout.
    ExpBytes xp{};
    const ExpBytes xpGolden{8,7,6,5,4,3,2,1, 24,23,22,21,20,19,18,17, 1,2,0,0};
    CHECK(EncodeExp(2,{UINT64_C(0x0102030405060708),UINT64_C(0x1112131415161718),513},xp));
    CHECK(xp == xpGolden);
    ExpUpdate e{}; CHECK(DecodeExp(2,xpGolden.data(),xpGolden.size(),e));
    CHECK(e.current == UINT64_C(0x0102030405060708) && e.required == UINT64_C(0x1112131415161718) && e.level == 513);

    DeathBytes death{};
    const DeathBytes deathGolden{4,3,2,1, 8,7,6,5, 1,0,0,0,0,0,32,0, 255,255,255,255};
    CHECK(EncodeDeath(2,{0x01020304,0x05060708,UINT64_C(9007199254740993),UINT32_MAX},death));
    CHECK(death == deathGolden);
    MonsterDeath d{}; CHECK(DecodeDeath(2,deathGolden.data(),deathGolden.size(),d));
    CHECK(d.monsterId == 0x01020304 && d.killerId == 0x05060708 && d.exp == UINT64_C(9007199254740993) && d.gold == UINT32_MAX);

    RankingEntry r{}; r.playerId = 0x01020304; r.name[0] = 'A'; r.guild[0] = 'G'; r.level = 1000; r.exp = UINT64_C(9007199254740993);
    RankingBytes ranking{}, rankingGolden{};
    rankingGolden[0] = 4; rankingGolden[1] = 3; rankingGolden[2] = 2; rankingGolden[3] = 1;
    rankingGolden[4] = 'A'; rankingGolden[36] = 232; rankingGolden[37] = 3;
    rankingGolden[38] = 1; rankingGolden[44] = 32; rankingGolden[46] = 'G';
    CHECK(EncodeRanking(2,r,ranking)); CHECK(ranking == rankingGolden);
    RankingEntry rd{}; CHECK(DecodeRanking(2,rankingGolden.data(),rankingGolden.size(),rd));
    CHECK(rd.playerId == r.playerId && rd.name == r.name && rd.guild == r.guild && rd.exp == r.exp && rd.level == 1000);

    const MonsterSpawn s{0x01020304,0x1234,1.5f,-2.5f,1000,0x12345678,INT32_MAX};
    const SpawnBytes spawnGolden{4,3,2,1,52,18, 0,0,192,63, 0,0,32,192, 232,3, 120,86,52,18, 255,255,255,127};
    SpawnBytes spawn{}; CHECK(EncodeSpawn(2,s,spawn,known)); CHECK(spawn == spawnGolden);
    MonsterSpawn sd{}; CHECK(DecodeSpawn(2,spawnGolden.data(),spawnGolden.size(),sd,known));
    CHECK(sd.monsterId == s.monsterId && sd.typeId == 0x1234 && sd.x == 1.5f && sd.y == -2.5f && sd.level == 1000 && sd.hp == s.hp && sd.maxHp == INT32_MAX);
}

void ProfilesAndLengths()
{
    ExpBytes e{}; DeathBytes d{}; RankingBytes r{}; SpawnBytes s{};
    RankingEntry ranking{}; ranking.playerId = 1; ranking.name[0] = 'A'; ranking.level = 1;
    const MonsterSpawn spawn{1,0,1,2,1,5,5};
    CHECK(EncodeExp(2,{0,0,1},e)); CHECK(EncodeDeath(2,{1,0,0,0},d));
    CHECK(EncodeRanking(2,ranking,r)); CHECK(EncodeSpawn(2,spawn,s,known));
    for (uint32_t build : {0u,1u,3u,UINT32_MAX}) {
        CHECK(!Supports(build));
        ExpUpdate eo{1,1,1}; MonsterDeath dd{1,1,1,1}; RankingEntry rr = ranking; MonsterSpawn ss = spawn;
        CHECK(!DecodeExp(build,e.data(),e.size(),eo) && eo.current == 0 && eo.level == 0);
        CHECK(!DecodeDeath(build,d.data(),d.size(),dd) && dd.monsterId == 0);
        CHECK(!DecodeRanking(build,r.data(),r.size(),rr) && rr.playerId == 0);
        unsigned lookups = 0;
        const auto lookup = [&](uint16_t) { ++lookups; return true; };
        CHECK(!DecodeSpawn(build,s.data(),s.size(),ss,lookup) && ss.monsterId == 0 && lookups == 0);
        ExpBytes eb{}; eb.fill(255); DeathBytes db{}; db.fill(255); RankingBytes rb{}; rb.fill(255); SpawnBytes sb{}; sb.fill(255);
        CHECK(!EncodeExp(build,{0,0,1},eb) && Zero(eb));
        CHECK(!EncodeDeath(build,{1,0,0,0},db) && Zero(db));
        CHECK(!EncodeRanking(build,ranking,rb) && Zero(rb));
        CHECK(!EncodeSpawn(build,spawn,sb,lookup) && Zero(sb) && lookups == 0);
    }
    ExpUpdate eo{}; MonsterDeath dd{}; RankingEntry rr{}; MonsterSpawn ss{};
    for (std::size_t n = 0; n <= 80; ++n) {
        if (n != e.size()) CHECK(!DecodeExp(2,e.data(),n,eo));
        if (n != d.size()) CHECK(!DecodeDeath(2,d.data(),n,dd));
        if (n != r.size()) CHECK(!DecodeRanking(2,r.data(),n,rr));
        if (n != s.size()) CHECK(!DecodeSpawn(2,s.data(),n,ss,known));
    }
    CHECK(!DecodeExp(2,nullptr,e.size(),eo)); CHECK(!DecodeDeath(2,nullptr,d.size(),dd));
    CHECK(!DecodeRanking(2,nullptr,r.size(),rr)); CHECK(!DecodeSpawn(2,nullptr,s.size(),ss,known));
    // Decoders accept unaligned input and never cast wire bytes to native structs.
    std::array<uint8_t,79> unaligned{}; std::copy(r.begin(),r.end(),unaligned.begin()+1);
    CHECK(DecodeRanking(2,unaligned.data()+1,r.size(),rr));
}

void Domains()
{
    ExpBytes bytes{}; ExpUpdate e{};
    for (uint64_t xp : {uint64_t(0),uint64_t(UINT32_MAX),uint64_t(UINT32_MAX)+1,UINT64_C(9007199254740991),UINT64_C(9007199254740992),UINT64_C(9007199254740993),MaxExp}) {
        CHECK(EncodeExp(2,{xp,xp,1000},bytes)); CHECK(DecodeExp(2,bytes.data(),bytes.size(),e));
        CHECK(e.current == xp && e.required == xp);
        DeathBytes death{}; MonsterDeath d{};
        CHECK(EncodeDeath(2,{1,0,xp,0},death)); CHECK(DecodeDeath(2,death.data(),death.size(),d) && d.exp == xp);
    }
    for (uint64_t xp : {MaxExp+1,UINT64_MAX}) {
        CHECK(!EncodeExp(2,{xp,0,1},bytes) && Zero(bytes));
        CHECK(!EncodeExp(2,{0,xp,1},bytes) && Zero(bytes));
        DeathBytes death{}; CHECK(!EncodeDeath(2,{1,0,xp,0},death) && Zero(death));
    }
    for (uint32_t level : {0u,1001u,UINT32_MAX}) CHECK(!EncodeExp(2,{0,0,level},bytes));
    CHECK(EncodeExp(2,{MaxExp,0,1},bytes)); // visual clamping/required=0 is a consumer policy, not truncation
    bytes[7] = 128; CHECK(!DecodeExp(2,bytes.data(),bytes.size(),e) && e.current == 0);
    CHECK(EncodeExp(2,{0,0,1},bytes)); bytes[15] = 128; CHECK(!DecodeExp(2,bytes.data(),bytes.size(),e));
    CHECK(EncodeExp(2,{0,0,1},bytes)); bytes[16] = 0; CHECK(!DecodeExp(2,bytes.data(),bytes.size(),e));

    RankingEntry ranking{}; ranking.playerId = 1; ranking.name[0] = 'N'; ranking.level = 1;
    RankingBytes rb{}; CHECK(EncodeRanking(2,ranking,rb));
    ranking.name.fill('X'); CHECK(!EncodeRanking(2,ranking,rb));
    ranking.name.fill(0); CHECK(!EncodeRanking(2,ranking,rb));
    ranking.name[0] = 'N'; ranking.guild.fill('X'); CHECK(!EncodeRanking(2,ranking,rb));
    ranking.guild.fill(0); ranking.exp = MaxExp+1; CHECK(!EncodeRanking(2,ranking,rb));
    ranking.exp = MaxExp; ranking.playerId = 0; CHECK(!EncodeRanking(2,ranking,rb));
    ranking.playerId = 1; CHECK(EncodeRanking(2,ranking,rb));
    rb[45] = 128; RankingEntry decoded{}; CHECK(!DecodeRanking(2,rb.data(),rb.size(),decoded) && decoded.playerId == 0);
    CHECK(EncodeRanking(2,ranking,rb)); std::fill(rb.begin()+4,rb.begin()+36,uint8_t('X'));
    CHECK(!DecodeRanking(2,rb.data(),rb.size(),decoded));
    DeathBytes death{}; CHECK(!EncodeDeath(2,{0,1,1,1},death));
    CHECK(EncodeDeath(2,{1,1,1,1},death)); death[15] = 128; MonsterDeath dead{};
    CHECK(!DecodeDeath(2,death.data(),death.size(),dead));

    SpawnBytes sb{}; MonsterSpawn spawn{1,65535,1,2,520,0,INT32_MAX}, sd{};
    CHECK(EncodeSpawn(2,spawn,sb,known)); CHECK(DecodeSpawn(2,sb.data(),sb.size(),sd,known) && sd.typeId == 65535);
    spawn.typeId = 300; CHECK(!EncodeSpawn(2,spawn,sb,known));
    spawn.typeId = 0; CHECK(EncodeSpawn(2,spawn,sb,known)); // preserve legacy Slime type0
    CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,[](uint16_t) { return false; }) && sd.monsterId == 0);
    for (float bad : {(std::numeric_limits<float>::infinity)(),-(std::numeric_limits<float>::infinity)(),(std::numeric_limits<float>::quiet_NaN)()}) {
        spawn.x = bad; CHECK(!EncodeSpawn(2,spawn,sb,known));
        spawn.x = 1; spawn.y = bad; CHECK(!EncodeSpawn(2,spawn,sb,known)); spawn.y = 2;
    }
    spawn.hp = -1; CHECK(!EncodeSpawn(2,spawn,sb,known));
    spawn.hp = 2; spawn.maxHp = 1; CHECK(!EncodeSpawn(2,spawn,sb,known));
    spawn.hp = 0; spawn.maxHp = 0; CHECK(!EncodeSpawn(2,spawn,sb,known));
    spawn.maxHp = INT32_MAX; CHECK(EncodeSpawn(2,spawn,sb,known)); sb[19] = 128;
    CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known));
    CHECK(EncodeSpawn(2,spawn,sb,known)); sb[23] = 128; CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known));
    CHECK(EncodeSpawn(2,spawn,sb,known)); sb[8] = 128; sb[9] = 127; // binary32 +infinity
    CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known));
    CHECK(EncodeSpawn(2,spawn,sb,known)); sb[4] = 44; sb[5] = 1; CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known));
}

bool Cleared(const RankingEntry& v)
{ return v.playerId == 0 && v.level == 0 && v.exp == 0 && v.name == std::array<char,32>{} && v.guild == std::array<char,32>{}; }
bool Cleared(const MonsterSpawn& v)
{ return v.monsterId == 0 && v.typeId == 0 && v.level == 0 && v.x == 0 && v.y == 0 && v.hp == 0 && v.maxHp == 0; }
void CanonicalTextAndDecodeAlias()
{
    RankingEntry r{}; r.playerId = 1; r.level = 1;
    r.name.fill('x'); r.name[0] = 'A'; r.name[1] = 0;
    r.guild.fill('y'); r.guild[0] = 0; // reused application buffers, not wire data
    RankingBytes b{}; CHECK(EncodeRanking(2,r,b));
    for (std::size_t i = 1; i < 32; ++i) CHECK(b[4+i] == 0);
    for (std::size_t i = 0; i < 32; ++i) CHECK(b[46+i] == 0);
    CHECK(r.name.back() == 'x' && r.guild.back() == 'y'); // encode does not mutate caller state
    RankingEntry out{}; CHECK(DecodeRanking(2,b.data(),b.size(),out));
    auto dirty = b; dirty[35] = 'X'; out = r;
    CHECK(!DecodeRanking(2,dirty.data(),dirty.size(),out) && Cleared(out));
    dirty = b; dirty[77] = 'X'; out = r;
    CHECK(!DecodeRanking(2,dirty.data(),dirty.size(),out) && Cleared(out));

    // Capture input before clearing out: valid aliased decode for every body.
    ExpBytes eb{}; CHECK(EncodeExp(2,{MaxExp,MaxExp,1000},eb));
    ExpUpdate e{}; static_assert(sizeof e >= sizeof eb);
    static_assert(std::is_trivially_copyable<ExpUpdate>::value);
    std::memcpy(static_cast<void*>(&e),eb.data(),eb.size()); CHECK(DecodeExp(2,&e,eb.size(),e) && e.current == MaxExp && e.level == 1000);
    DeathBytes db{}; CHECK(EncodeDeath(2,{7,8,MaxExp,9},db));
    MonsterDeath d{}; static_assert(sizeof d >= sizeof db);
    static_assert(std::is_trivially_copyable<MonsterDeath>::value);
    std::memcpy(static_cast<void*>(&d),db.data(),db.size()); CHECK(DecodeDeath(2,&d,db.size(),d) && d.monsterId == 7 && d.exp == MaxExp && d.gold == 9);
    static_assert(sizeof out >= sizeof b && std::is_trivially_copyable<RankingEntry>::value);
    std::memcpy(static_cast<void*>(&out),b.data(),b.size());
    CHECK(DecodeRanking(2,&out,b.size(),out) && out.playerId == 1 && out.name[0] == 'A');
    SpawnBytes sb{}; CHECK(EncodeSpawn(2,{7,65535,-0.0f,1,520,3,5},sb,known));
    MonsterSpawn s{}; static_assert(sizeof s >= sizeof sb && std::is_trivially_copyable<MonsterSpawn>::value);
    std::memcpy(static_cast<void*>(&s),sb.data(),sb.size());
    CHECK(DecodeSpawn(2,&s,sb.size(),s,known) && s.typeId == 65535 && s.hp == 3 && std::signbit(s.x));
}
void RemainingDomainControls()
{
    RankingEntry r{}; r.playerId = 1; r.name[0] = 'A'; r.level = 1; r.exp = MaxExp;
    RankingBytes rb{};
    for (uint16_t level : {uint16_t(0),uint16_t(1001)}) {
        auto bad = r; bad.level = level;
        CHECK(!EncodeRanking(2,bad,rb) && Zero(rb));
        CHECK(EncodeRanking(2,r,rb)); rb[36] = uint8_t(level & 255u); rb[37] = uint8_t(level >> 8);
        bad = r; CHECK(!DecodeRanking(2,rb.data(),rb.size(),bad) && Cleared(bad));
    }
    CHECK(EncodeRanking(2,r,rb)); rb[4] = 0; auto rd = r;
    CHECK(!DecodeRanking(2,rb.data(),rb.size(),rd) && Cleared(rd)); // empty name
    CHECK(EncodeRanking(2,r,rb)); std::fill(rb.begin()+46,rb.end(),uint8_t('X')); rd = r;
    CHECK(!DecodeRanking(2,rb.data(),rb.size(),rd) && Cleared(rd)); // guild has no terminator
    MonsterDeath d{7,8,MaxExp,9}; DeathBytes db{}; CHECK(EncodeDeath(2,d,db));
    std::fill(db.begin(),db.begin()+4,uint8_t(0));
    CHECK(!DecodeDeath(2,db.data(),db.size(),d) && d.monsterId == 0 && d.killerId == 0 && d.exp == 0 && d.gold == 0);
    CHECK(EncodeDeath(2,{7,8,MaxExp,9},db)); db[15] = 128; d = {7,8,9,10};
    CHECK(!DecodeDeath(2,db.data(),db.size(),d) && d.exp == 0 && d.gold == 0 && d.monsterId == 0);

    const MonsterSpawn base{7,0,1,2,520,3,5}; SpawnBytes sb{};
    for (uint16_t level : {uint16_t(0),uint16_t(1001)}) {
        auto bad = base; bad.level = level; CHECK(!EncodeSpawn(2,bad,sb,known) && Zero(sb));
        CHECK(EncodeSpawn(2,base,sb,known)); sb[14] = uint8_t(level & 255u); sb[15] = uint8_t(level >> 8);
        bad = base; CHECK(!DecodeSpawn(2,sb.data(),sb.size(),bad,known) && Cleared(bad));
    }
    CHECK(EncodeSpawn(2,base,sb,known)); std::fill(sb.begin(),sb.begin()+4,uint8_t(0)); auto sd = base;
    CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known) && Cleared(sd));
    CHECK(EncodeSpawn(2,base,sb,known)); sb[16] = 6; sd = base;
    CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known) && Cleared(sd)); // hp > max, wire decode
    CHECK(EncodeSpawn(2,base,sb,known)); sb[19] = 128; sd = base;
    CHECK(!DecodeSpawn(2,sb.data(),sb.size(),sd,known) && Cleared(sd));
    const auto denorm = (std::numeric_limits<float>::denorm_min)();
    CHECK(EncodeSpawn(2,{7,0,-0.0f,denorm,520,3,5},sb,known));
    CHECK(sb[9] == 128 && sb[10] == 1 && sb[11] == 0 && sb[12] == 0 && sb[13] == 0);
    CHECK(DecodeSpawn(2,sb.data(),sb.size(),sd,known) && std::signbit(sd.x) && sd.y == denorm);
}
void TypedFrames()
{
    static_assert(!std::is_same<EncodedFrame<ExpUpdate>,EncodedFrame<MonsterDeath>>::value);
    EncodedFrame<ExpUpdate> e{}; CHECK(EncodeFrame(2,ExpUpdate{17,33,1},e));
    const std::array<uint8_t,6> xpHeader{26,4,20,0,0,0};
    CHECK(std::equal(xpHeader.begin(),xpHeader.end(),e.bytes.begin()));
    ExpUpdate xp{}; CHECK(DecodeFrame(2,e.bytes.data(),e.bytes.size(),xp) && xp.current == 17);
    EncodedFrame<MonsterDeath> d{}; CHECK(EncodeFrame(2,MonsterDeath{7,8,17,9},d));
    CHECK(d.bytes[0] == 27 && d.bytes[1] == 4 && d.bytes[2] == 20);
    MonsterDeath dead{}; CHECK(DecodeFrame(2,d.bytes.data(),d.bytes.size(),dead) && dead.exp == 17);
    CHECK(!DecodeFrame(2,d.bytes.data(),d.bytes.size(),xp) && xp.current == 0); // same size, wrong opcode
    CHECK(!DecodeFrame(2,e.bytes.data(),e.bytes.size(),dead) && dead.monsterId == 0);
    for (std::size_t size = 0; size <= e.bytes.size()+1; ++size)
        if (size != e.bytes.size()) CHECK(!DecodeFrame(2,e.bytes.data(),size,xp));
    auto bad = e.bytes; bad[2] = 19; CHECK(!DecodeFrame(2,bad.data(),bad.size(),xp));
    bad = e.bytes; bad[5] = 255; CHECK(!DecodeFrame(2,bad.data(),bad.size(),xp));
    CHECK(!DecodeFrame(2,nullptr,e.bytes.size(),xp));
    for (uint32_t build : {0u,1u,3u,UINT32_MAX}) {
        CHECK(!DecodeFrame(build,e.bytes.data(),e.bytes.size(),xp));
        EncodedFrame<ExpUpdate> refused{}; refused.bytes.fill(255);
        CHECK(!EncodeFrame(build,ExpUpdate{17,33,1},refused) && Zero(refused.bytes));
    }
    RankingEntry r{}; r.playerId = 1; r.name[0] = 'A'; r.level = 1;
    EncodedFrame<RankingEntry> rank{}; CHECK(EncodeFrame(2,r,rank));
    CHECK(rank.bytes[0] == 28 && rank.bytes[1] == 4 && rank.bytes[2] == 78);
    RankingEntry rd{}; CHECK(DecodeFrame(2,rank.bytes.data(),rank.bytes.size(),rd) && rd.name[0] == 'A');
    auto wrongRank = rank.bytes; wrongRank[0] = 27;
    CHECK(!DecodeFrame(2,wrongRank.data(),wrongRank.size(),rd) && Cleared(rd));
    EncodedFrame<MonsterSpawn> spawn{}; const MonsterSpawn s{7,65535,1,2,520,3,5};
    CHECK(EncodeFrame(2,s,spawn,known));
    CHECK(spawn.bytes[0] == 29 && spawn.bytes[1] == 4 && spawn.bytes[2] == 24);
    MonsterSpawn sd{}; CHECK(DecodeFrame(2,spawn.bytes.data(),spawn.bytes.size(),sd,known) && sd.typeId == 65535);
    unsigned callbacks = 0; const auto lookup = [&](uint16_t) { ++callbacks; return true; };
    CHECK(!DecodeFrame(1,spawn.bytes.data(),spawn.bytes.size(),sd,lookup) && Cleared(sd) && callbacks == 0);
}
}

// Published Build1 payloads and HitEvent remain byte-for-byte their old sizes.
static_assert(sizeof(S2C_ExpUpdate) == 12 && sizeof(S2C_MonsterDie) == 16);
static_assert(sizeof(LeaderboardEntry) == 74 && sizeof(S2C_MonsterSpawn) == 23);
static_assert(sizeof(S2C_HitEvent) == 15 && uint16_t(PacketType::S2C_HitEvent) == 1049);
int main()
{
    GoldenPackets(); ProfilesAndLengths(); Domains(); CanonicalTextAndDecodeAlias(); RemainingDomainControls(); TypedFrames();
    std::printf("gameplay_v2_wire_tests: %u checks passed\n",checks);
}
