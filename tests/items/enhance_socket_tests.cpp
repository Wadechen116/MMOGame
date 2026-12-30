// Lane p3enh tests: enhancement + socketing. Mutants P3_MUTANT_NO_COST_ON_FAIL / P3_MUTANT_SOCKET_OVER_CAP must fail.
#include "Enhancement.h"
#include "Socketing.h"
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace mmo::items;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "FAIL line " << __LINE__ << ": " #c "\n"; ++g_fail; } } while (0)

struct ScriptRng : IForgeRng {
    std::deque<uint32_t> values; int calls = 0;
    uint32_t Roll(uint32_t bound) override { ++calls; uint32_t v = values.empty() ? 0 : values.front(); if (!values.empty()) values.pop_front(); return v % bound; }
};

static EnhanceTable LoadEnhance()
{
    std::ifstream f(MMO_P3_DATA_DIR "/enhance_table.txt");
    EnhanceTable t; std::string e;
    if (!ParseEnhanceTable(f, t, e)) { std::cerr << "enhance parse: " << e << "\n"; std::exit(2); }
    return t;
}
static SocketTable LoadSocket()
{
    std::ifstream f(MMO_P3_DATA_DIR "/socket_table.txt");
    SocketTable t; std::string e;
    if (!ParseSocketTable(f, t, e)) { std::cerr << "socket parse: " << e << "\n"; std::exit(2); }
    return t;
}
static bool ParseE(const std::string& s) { std::istringstream in(s); EnhanceTable t; std::string e; return ParseEnhanceTable(in, t, e); }
static bool ParseS(const std::string& s) { std::istringstream in(s); SocketTable t; std::string e; return ParseSocketTable(in, t, e); }

static void TestEnhance()
{
    EnhanceTable t = LoadEnhance();
    CHECK(t.maxLevel == 15 && t.rows.size() == 15 && t.allowBreak);
    const uint32_t FAIL_ROLL = 9999, OK_ROLL = 0;
    ForgeWallet w; w.gold = 100000000; w.stacks = {{70001, 100}, {70002, 100}, {70003, 100}, {70008, 5}, {70009, 5}};
    ScriptRng rng;
    ForgeItem it; it.category = ForgeCategory::Weapon;

    // success path to +5, costs exact once each
    for (int lvl = 1; lvl <= 5; ++lvl) {
        const auto* r = t.Row(static_cast<uint8_t>(lvl));
        uint64_t g0 = w.gold; uint32_t m0 = w.Count(r->materialId);
        rng.values = {OK_ROLL};
        CHECK(TryEnhance(t, it, w, {}, rng) == EnhanceResult::Success);
        CHECK(it.enhanceLevel == lvl && w.gold == g0 - r->gold && w.Count(r->materialId) == m0 - r->materialCount);
    }
    // fail-stay at 5->6? row 6 is downgrade; test stay using row 5 from level 4
    { ForgeItem s; s.enhanceLevel = 4; uint64_t g0 = w.gold; uint32_t m0 = w.Count(70001);
      rng.values = {FAIL_ROLL};
      CHECK(TryEnhance(t, s, w, {}, rng) == EnhanceResult::FailStay);
      CHECK(s.enhanceLevel == 4 && w.gold == g0 - t.Row(5)->gold && w.Count(70001) == m0 - 3); }  // cost charged on fail
    // fail-downgrade at 5->6
    { uint64_t g0 = w.gold; uint32_t m0 = w.Count(70002);
      rng.values = {FAIL_ROLL};
      CHECK(TryEnhance(t, it, w, {}, rng) == EnhanceResult::FailDowngrade);
      CHECK(it.enhanceLevel == 4 && w.gold == g0 - t.Row(6)->gold && w.Count(70002) == m0 - 1); }
    // break row, break roll hits (default policy allow_break=1, 30%)
    { ForgeItem b; b.enhanceLevel = 12; uint64_t g0 = w.gold; rng.values = {FAIL_ROLL, 2999};
      CHECK(TryEnhance(t, b, w, {}, rng) == EnhanceResult::FailBreak && b.broken && b.enhanceLevel == 12);
      CHECK(w.gold == g0 - t.Row(13)->gold);
      uint64_t g1 = w.gold; int calls = rng.calls;
      CHECK(TryEnhance(t, b, w, {}, rng) == EnhanceResult::RejectBroken && w.gold == g1 && rng.calls == calls); }
    // break row, break roll misses -> downgrade
    { ForgeItem b; b.enhanceLevel = 8; rng.values = {FAIL_ROLL, 3000};
      CHECK(TryEnhance(t, b, w, {}, rng) == EnhanceResult::FailDowngrade && b.enhanceLevel == 7 && !b.broken); }
    // allow_break=0: break becomes downgrade
    EnhanceTable nb = t; nb.allowBreak = false;
    { ForgeItem b; b.enhanceLevel = 12; rng.values = {FAIL_ROLL, 0};
      CHECK(TryEnhance(nb, b, w, {}, rng) == EnhanceResult::FailDowngrade && b.enhanceLevel == 11 && !b.broken); }
    // break guard: break -> downgrade, guard consumed once
    { ForgeItem b; b.enhanceLevel = 12; uint32_t p0 = w.Count(70008); rng.values = {FAIL_ROLL, 0};
      CHECK(TryEnhance(t, b, w, {true, false}, rng) == EnhanceResult::FailDowngrade && b.enhanceLevel == 11 && !b.broken);
      CHECK(w.Count(70008) == p0 - 1); }
    // drop guard alone does not stop a break
    { ForgeItem b; b.enhanceLevel = 12; rng.values = {FAIL_ROLL, 0};
      CHECK(TryEnhance(t, b, w, {false, true}, rng) == EnhanceResult::FailBreak && b.broken); }
    // drop guard: downgrade -> stay
    { ForgeItem d; d.enhanceLevel = 7; uint32_t p0 = w.Count(70009); rng.values = {FAIL_ROLL};
      CHECK(TryEnhance(t, d, w, {false, true}, rng) == EnhanceResult::FailStay && d.enhanceLevel == 7 && w.Count(70009) == p0 - 1); }
    // both guards: break roll -> stay, both consumed
    { ForgeItem b; b.enhanceLevel = 12; uint32_t a0 = w.Count(70008), d0 = w.Count(70009); rng.values = {FAIL_ROLL, 0};
      CHECK(TryEnhance(t, b, w, {true, true}, rng) == EnhanceResult::FailStay && b.enhanceLevel == 12 && !b.broken);
      CHECK(w.Count(70008) == a0 - 1 && w.Count(70009) == d0 - 1); }
    // guard consumed on success too; missing guard rejects with nothing consumed
    { ForgeItem b; b.enhanceLevel = 7; uint32_t p0 = w.Count(70009); rng.values = {OK_ROLL};
      CHECK(TryEnhance(t, b, w, {false, true}, rng) == EnhanceResult::Success && w.Count(70009) == p0 - 1);
      int calls = rng.calls;
      ForgeWallet empty; empty.gold = 1000000; empty.stacks = {{70002, 10}};
      CHECK(TryEnhance(t, b, empty, {true, false}, rng) == EnhanceResult::RejectNoProtection);
      CHECK(empty.gold == 1000000 && empty.Count(70002) == 10 && rng.calls == calls);
      EnhanceTable ng = t; ng.guardBreakItem = 0;
      CHECK(TryEnhance(ng, b, w, {true, false}, rng) == EnhanceResult::RejectBadProtection); }
    // points currency rows charge points, not gold
    { EnhanceTable pt = t; pt.rows[0].currency = Currency::Points; pt.rows[0].gold = 50;
      ForgeWallet pw; pw.gold = 0; pw.points = 60; pw.stacks = {{70001, 1}}; ForgeItem p; rng.values = {OK_ROLL};
      CHECK(TryEnhance(pt, p, pw, {}, rng) == EnhanceResult::Success && pw.points == 10 && pw.gold == 0);
      CHECK(t.guardBreakCurrency == Currency::Points && t.guardBreakPrice == 300); }
    // insufficient gold / material: nothing consumed
    { ForgeWallet poor; poor.gold = 10; poor.stacks = {{70001, 5}}; ForgeItem p;
      CHECK(TryEnhance(t, p, poor, {}, rng) == EnhanceResult::RejectNoGold && poor.gold == 10 && poor.Count(70001) == 5);
      ForgeWallet nomat; nomat.gold = 1000000; ForgeItem q;
      CHECK(TryEnhance(t, q, nomat, {}, rng) == EnhanceResult::RejectNoMaterial && nomat.gold == 1000000); }
    // max level
    { ForgeItem m; m.enhanceLevel = 14; rng.values = {OK_ROLL};
      CHECK(TryEnhance(t, m, w, {}, rng) == EnhanceResult::Success && m.enhanceLevel == 15);
      uint64_t g0 = w.gold;
      CHECK(TryEnhance(t, m, w, {}, rng) == EnhanceResult::RejectMaxLevel && w.gold == g0 && m.enhanceLevel == 15); }
    // rate boundary: roll == rate is fail, rate-1 is success (level 2 rate 9500)
    { ForgeItem r1; r1.enhanceLevel = 1; rng.values = {9499};
      CHECK(TryEnhance(t, r1, w, {}, rng) == EnhanceResult::Success);
      ForgeItem r2; r2.enhanceLevel = 1; rng.values = {9500};
      CHECK(TryEnhance(t, r2, w, {}, rng) == EnhanceResult::FailStay); }
    // stat scaling
    CHECK(ScaleStatForLevel(t, 100, 0) == 100);
    CHECK(ScaleStatForLevel(t, 100, 1) == 103);
    CHECK(ScaleStatForLevel(t, 100, 15) == 200);
    CHECK(ScaleStatForLevel(t, 100, 99) == 200);
    CHECK(ScaleStatForLevel(t, 0xFFFFFFFFu, 15) == 0xFFFFFFFFu);
}

static void TestSocket()
{
    SocketTable t = LoadSocket();
    CHECK(t.MaxFor(ForgeCategory::Weapon) == 3 && t.MaxFor(ForgeCategory::Armor) == 2 &&
          t.MaxFor(ForgeCategory::Accessory) == 1 && t.MaxFor(ForgeCategory::Wing) == 0);
    ScriptRng rng;
    ForgeWallet w; w.gold = 10000000; w.stacks = {{70101, 10}, {70102, 2}, {70201, 3}, {70202, 1}};
    ForgeItem it; it.category = ForgeCategory::Weapon;
    // drill fail consumes drill + gold, no socket
    { uint64_t g0 = w.gold; rng.values = {9999};
      CHECK(TryDrill(t, it, w, rng) == SocketResult::DrillFailed && it.socketCount == 0);
      CHECK(w.gold == g0 - t.drillGold && w.Count(70101) == 9); }
    // drill to cap
    for (int i = 0; i < 3; ++i) { rng.values = {0}; CHECK(TryDrill(t, it, w, rng) == SocketResult::Ok); }
    CHECK(it.socketCount == 3 && w.Count(70101) == 6);
    { uint64_t g0 = w.gold; rng.values = {0};
      CHECK(TryDrill(t, it, w, rng) == SocketResult::RejectAtCap && it.socketCount == 3 && w.Count(70101) == 6 && w.gold == g0); }
    { ForgeItem wing; wing.category = ForgeCategory::Wing; rng.values = {0};
      CHECK(TryDrill(t, wing, w, rng) == SocketResult::RejectAtCap && wing.socketCount == 0); }
    { ForgeItem acc; acc.category = ForgeCategory::Accessory; rng.values = {0, 0};
      CHECK(TryDrill(t, acc, w, rng) == SocketResult::Ok);
      CHECK(TryDrill(t, acc, w, rng) == SocketResult::RejectAtCap && acc.socketCount == 1); }
    { ForgeWallet nod; nod.gold = 1000000; ForgeItem a;
      CHECK(TryDrill(t, a, nod, rng) == SocketResult::RejectNoDrill && nod.gold == 1000000); }
    // insert
    CHECK(InsertGem(t, it, w, 0, 70201) == SocketResult::Ok && it.gems[0] == 70201 && w.Count(70201) == 2);
    CHECK(InsertGem(t, it, w, 0, 70201) == SocketResult::RejectSocketFull && w.Count(70201) == 2);
    CHECK(InsertGem(t, it, w, 3, 70201) == SocketResult::RejectBadSocket);
    CHECK(InsertGem(t, it, w, 1, 70101) == SocketResult::RejectNotGem);
    CHECK(InsertGem(t, it, w, 1, 70203) == SocketResult::RejectNoGem);
    CHECK(InsertGem(t, it, w, 1, 70201) == SocketResult::Ok);
    CHECK(InsertGem(t, it, w, 2, 70202) == SocketResult::Ok && w.Count(70202) == 0);
    CHECK(GemStatTotal(t, it, GemStat::Attack) == 24 && GemStatTotal(t, it, GemStat::Defense) == 10);
    // remove (return mode): extractor + gold consumed, gem returned
    { uint64_t g0 = w.gold;
      CHECK(RemoveGem(t, it, w, 2) == SocketResult::Ok && it.gems[2] == 0 && w.Count(70202) == 1);
      CHECK(w.gold == g0 - t.removeGold && w.Count(70102) == 1);
      CHECK(RemoveGem(t, it, w, 2) == SocketResult::RejectSocketEmpty); }
    { ForgeWallet noex; noex.gold = 100000; uint32_t g = it.gems[0];
      CHECK(RemoveGem(t, it, noex, 0) == SocketResult::RejectNoExtractor && it.gems[0] == g && noex.gold == 100000); }
    // remove (destroy mode)
    { SocketTable d = t; d.removeMode = GemRemoveMode::Destroy; uint32_t before = w.Count(70201);
      CHECK(RemoveGem(d, it, w, 0) == SocketResult::Ok && it.gems[0] == 0 && w.Count(70201) == before && w.Count(70102) == 1); }
    // broken item rejects
    { ForgeItem b = it; b.broken = true; rng.values = {0};
      CHECK(TryDrill(t, b, w, rng) == SocketResult::RejectBroken); }
}

static void TestParsers()
{
    const std::string eh = "version 1\nmax_level 2\nallow_break 1\nguard_break_item 8 points 1\nguard_drop_item 9 gold 2\n";
    CHECK(ParseE(eh + "level 1 10000 stay 0 gold 0 1 1 100\nlevel 2 5000 break 3000 gold 10 1 1 200\n"));
    CHECK(!ParseE(""));
    CHECK(!ParseE("version 2\n"));
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gold 0 1 1 100\n"));                                  // missing row 2
    CHECK(!ParseE(eh + "level 2 5000 stay 0 gold 0 1 1 100\nlevel 1 10000 stay 0 gold 0 1 1 100\n"));      // order
    CHECK(!ParseE(eh + "level 1 10001 stay 0 gold 0 1 1 100\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));      // rate > 100%
    CHECK(!ParseE(eh + "level 1 0 stay 0 gold 0 1 1 100\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));          // rate 0
    CHECK(!ParseE(eh + "level 1 10000 explode 0 gold 0 1 1 100\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));   // bad outcome
    CHECK(!ParseE(eh + "level 1 10000 downgrade 0 gold 0 1 1 100\nlevel 2 5000 stay 0 gold 0 1 1 200\n")); // lvl1 downgrade
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gold -5 1 1 100\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));     // sign
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gold 0 1 1 300\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));      // decreasing bonus
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gold 0 1 1 100 extra\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));
    CHECK(!ParseE(eh + "bogus 1\nlevel 1 10000 stay 0 gold 0 1 1 100\nlevel 2 5000 stay 0 gold 0 1 1 200\n"));
    CHECK(!ParseE("version 1\nmax_level 2\nmax_level 3\n"));
    CHECK(!ParseE("version 1\nmax_level 1\nallow_break 1\nguard_break_item 8 points 1\nguard_drop_item 8 points 1\nlevel 1 10000 stay 0 gold 0 1 1 1\n"));
    CHECK(!ParseE("version 1\nmax_level 99\n"));
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gold 0 1 1 100\nlevel 2 5000 break 0 gold 10 1 1 200\n"));   // break w/o chance
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gold 0 1 1 100\nlevel 2 5000 downgrade 5 gold 10 1 1 200\n")); // chance on non-break
    CHECK(!ParseE(eh + "level 1 10000 stay 0 gems 0 1 1 100\nlevel 2 5000 stay 0 gold 10 1 1 200\n"));    // bad currency
    CHECK(ParseE(eh + "level 1 10000 stay 0 points 5 1 1 100\nlevel 2 5000 break 10000 gold 10 1 1 200\n"));

    const std::string sh = "version 1\nmax_sockets weapon 3\nmax_sockets armor 2\nmax_sockets accessory 1\nmax_sockets wing 0\ndrill 5 7000 10\n";
    CHECK(ParseS(sh + "remove destroy 0\ngem 10 A attack 1\n"));
    CHECK(ParseS(sh + "remove return 6 0\ngem 10 A attack 1\n"));
    CHECK(!ParseS(sh + "remove return 0 0\ngem 10 A attack 1\n"));
    CHECK(!ParseS(sh + "remove destroy 0\ngem 10 A luck 1\n"));
    CHECK(!ParseS(sh + "remove destroy 0\ngem 10 A attack 1\ngem 10 B attack 2\n"));
    CHECK(!ParseS(sh + "remove destroy 0\ngem 5 A attack 1\n"));   // collides with drill
    CHECK(!ParseS(sh + "remove destroy 0\n"));                      // no gems
    CHECK(!ParseS(sh + "remove destroy 0\ngem 10 A attack 0\n"));
    CHECK(!ParseS(sh + "max_sockets weapon 2\nremove destroy 0\ngem 10 A attack 1\n"));
    CHECK(!ParseS("version 1\nmax_sockets weapon 5\n"));
    CHECK(!ParseS("version 1\nmax_sockets weapon 3\ndrill 5 7000 10\nremove destroy 0\ngem 10 A attack 1\n")); // missing cats
    CHECK(!ParseS(sh + "remove destroy 0\ngem 10 A attack 1\nwhat 1\n"));
}

int main()
{
    TestEnhance();
    TestSocket();
    TestParsers();
    if (g_fail) { std::cerr << g_fail << " check(s) failed\n"; return 1; }
    std::cout << "enhance_socket_tests: all passed\n";
    return 0;
}
