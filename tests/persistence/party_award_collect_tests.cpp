// Party lane D1: Server/Core/PartyAwardCollect.h (Mode A LocalRoster collector). Pure, no I/O.
#include "PartyAwardCollect.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace pa = mmo::core::partyaward;

static int g_fail = 0, g_checks = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static pa::MemberSnapshot M(int64_t id, int64_t lvl, double x, double y, bool alive = true, bool online = true, uint32_t map = 1)
{
    pa::MemberSnapshot m; m.id = id; m.level = lvl; m.alive = alive; m.online = online; m.mapId = map; m.x = x; m.y = y;
    return m;
}
static pa::KillContext K(int64_t killer, int64_t mlvl, int64_t exp, uint32_t gold, double x = 100, double y = 100)
{
    pa::KillContext k; k.killer = killer; k.monsterLevel = mlvl; k.baseExp = exp; k.gold = gold; k.mapId = 1; k.x = x; k.y = y;
    return k;
}
static bool Has(const pa::Result& r, int64_t id)
{
    return std::any_of(r.entries.begin(), r.entries.end(), [&](const pa::Entry& e) { return e.id == id; });
}
static const pa::Entry* Get(const pa::Result& r, int64_t id)
{
    for (const auto& e : r.entries) if (e.id == id) return &e;
    return nullptr;
}

static void Range()
{
    // Exactly 18 tiles (axis and 3-4-5 style diagonal) is inside; just past is outside.
    auto r = pa::Collect(K(1, 10, 1000, 10), { M(1, 10, 100, 100), M(2, 10, 118, 100), M(3, 10, 100, 82),
                                               M(4, 10, 82, 100), M(5, 10, 118.0001, 100),
                                               M(6, 10, 100 + 12.73, 100 + 12.73) });
    CHECK(r.status == pa::Status::Ok);
    CHECK(Has(r, 2) && Has(r, 3) && Has(r, 4));
    CHECK(!Has(r, 5));
    CHECK(!Has(r, 6));  // 12.73*sqrt2 = 18.003 > 18
    CHECK(r.n == 4);
    // Killer itself out of range is excluded too (death position is the centre, not the killer).
    auto r2 = pa::Collect(K(1, 10, 1000, 10), { M(1, 10, 119, 100), M(2, 10, 100, 100) });
    CHECK(r2.n == 1 && !Has(r2, 1) && Has(r2, 2) && Get(r2, 2)->gold == 10);
}

static void Exclusions()
{
    auto r = pa::Collect(K(1, 10, 1000, 7), { M(1, 10, 100, 100), M(2, 10, 100, 100, false),
                                              M(3, 10, 100, 100, true, false), M(4, 10, 100, 100, true, true, 2) });
    CHECK(r.status == pa::Status::Ok && r.n == 1 && r.entries.size() == 1 && r.entries[0].id == 1);
    CHECK(r.entries[0].exp == 1000 && r.entries[0].gold == 7);
}

static void PartyPercent()
{
    const int64_t pct[8] = { 0, 100, 95, 90, 85, 80, 75, 70 };
    for (int n = 1; n <= 7; ++n) {
        std::vector<pa::MemberSnapshot> ros;
        for (int i = 1; i <= n; ++i) ros.push_back(M(i, 10, 100, 100));
        auto r = pa::Collect(K(1, 10, 1000, 0), ros);
        CHECK(r.status == pa::Status::Ok && r.n == (size_t)n && r.entries.size() == (size_t)n);
        for (const auto& e : r.entries) CHECK(e.exp == pct[n] * 10);
    }
    // 8 members: invalid roster (party cap 7), fail closed.
    std::vector<pa::MemberSnapshot> ros8;
    for (int i = 1; i <= 8; ++i) ros8.push_back(M(i, 10, 100, 100));
    CHECK(pa::Collect(K(1, 10, 1000, 0), ros8).status == pa::Status::InvalidRoster);
}

static void LevelDiffTable()
{
    struct Row { int64_t d; int64_t expect; };  // base 1000, N=1, d = monster - member
    const Row rows[] = { { 0, 1000 }, { -1, 1000 }, { -5, 1000 }, { -6, 900 }, { -7, 800 }, { -14, 100 },
                         { -15, 1 }, { -40, 1 }, { 1, 1050 }, { 9, 1050 }, { 10, 1100 }, { 19, 1100 }, { 20, 1200 },
                         { 30, 1300 }, { 40, 1400 }, { 49, 1400 }, { 50, 1500 }, { 99, 1500 } };
    for (const Row& row : rows) {
        const int64_t member = 100, monster = member + row.d;
        auto r = pa::Collect(K(1, monster, 1000, 0), { M(1, member, 100, 100) });
        CHECK(r.status == pa::Status::Ok && r.entries.size() == 1 && r.entries[0].exp == row.expect);
        if (!(r.entries.size() == 1 && r.entries[0].exp == row.expect)) std::printf("  d=%lld\n", (long long)row.d);
    }
    // Each member uses its OWN level difference in the same kill.
    auto r = pa::Collect(K(1, 20, 1000, 0), { M(1, 20, 100, 100), M(2, 10, 100, 100), M(3, 30, 100, 100), M(4, 40, 100, 100) });
    CHECK(r.n == 4 && Get(r, 1)->exp == 850 && Get(r, 2)->exp == 935 && Get(r, 3)->exp == 425 && Get(r, 4)->exp == 1);
    // Invalid member level -> InvalidExp, nothing granted.
    CHECK(pa::Collect(K(1, 20, 1000, 0), { M(1, 0, 100, 100) }).status == pa::Status::InvalidExp);
}

static void SingleFloor()
{
    // Design example: base 21, N=2 (95%), d=+1 (105%) -> floor(20.9475) = 20 (double floor would give 21*95/100=19 -> 19*105/100=19).
    auto r = pa::Collect(K(1, 11, 21, 0), { M(1, 10, 100, 100), M(2, 10, 100, 100) });
    CHECK(r.n == 2 && Get(r, 1)->exp == 20 && Get(r, 2)->exp == 20);
    // base 3, N=7 (70%), d=-6 (90%): 1.89 -> 1 (double floor: 2 -> 1.8 -> 1; use base 7 N=3 d=+1: 7*.9=6.3->6*1.05=6.3->6 vs 6.615->6)
    // base 19, N=2, d=+1: single 18.9525->18; double 18 (floor 18.05)->18.9->18. base 41,N=2,d=+1: 40.89->40; double 38->39.9->39.
    auto r2 = pa::Collect(K(1, 11, 41, 0), { M(1, 10, 100, 100), M(2, 10, 100, 100) });
    CHECK(Get(r2, 1)->exp == 40);
    // Min 1 for positive base, 0 for zero base.
    auto r3 = pa::Collect(K(1, 10, 1, 0), { M(1, 16, 100, 100), M(2, 10, 100, 100), M(3, 10, 100, 100) });  // d=-6 90%*90%
    CHECK(Get(r3, 1)->exp == 1 && Get(r3, 2)->exp == 1);
    auto r4 = pa::Collect(K(1, 10, 0, 5), { M(1, 10, 100, 100), M(2, 30, 100, 100) });
    CHECK(Get(r4, 1)->exp == 0 && Get(r4, 2)->exp == 0);
}

static void Gold()
{
    // 10 gold / 3 -> 4,3,3 ; remainder to the smallest CharId regardless of roster order or killer.
    auto r = pa::Collect(K(30, 10, 0, 10), { M(30, 10, 100, 100), M(7, 10, 100, 100), M(12, 10, 100, 100) });
    CHECK(r.n == 3 && r.entries[0].id == 7 && r.entries[1].id == 12 && r.entries[2].id == 30);
    CHECK(r.entries[0].gold == 4 && r.entries[1].gold == 3 && r.entries[2].gold == 3);
    // 12 / 7 -> 2,2,2,2,2,1,1
    std::vector<pa::MemberSnapshot> ros;
    for (int i = 7; i >= 1; --i) ros.push_back(M(i * 10, 10, 100, 100));
    auto r7 = pa::Collect(K(10, 10, 0, 12), ros);
    uint32_t sum = 0;
    for (size_t i = 0; i < r7.entries.size(); ++i) { CHECK(r7.entries[i].gold == (i < 5 ? 2u : 1u)); sum += r7.entries[i].gold; }
    CHECK(sum == 12);
    // gold < n: first members get 1, rest 0.
    auto r2 = pa::Collect(K(1, 10, 0, 1), { M(2, 10, 100, 100), M(1, 10, 100, 100) });
    CHECK(Get(r2, 1)->gold == 1 && Get(r2, 2)->gold == 0);
    // UINT32_MAX conserved.
    auto rm = pa::Collect(K(1, 10, 0, UINT32_MAX), { M(1, 10, 100, 100), M(2, 10, 100, 100) });
    CHECK((uint64_t)Get(rm, 1)->gold + Get(rm, 2)->gold == UINT32_MAX && Get(rm, 1)->gold == Get(rm, 2)->gold + 1);
    // Nobody eligible -> killer gets all gold, no EXP (user decision 2026-12-22).
    auto re = pa::Collect(K(5, 10, 1000, 77), { M(5, 10, 100, 100, false), M(6, 10, 500, 500) });
    CHECK(re.status == pa::Status::EmptyEligible && re.n == 0 && re.entries.size() == 1);
    CHECK(re.entries[0].id == 5 && re.entries[0].gold == 77 && re.entries[0].exp == 0);
}

static void Invalid()
{
    CHECK(pa::Collect(K(9, 10, 10, 1), { M(1, 10, 100, 100) }).status == pa::Status::InvalidRoster);  // killer missing
    CHECK(pa::Collect(K(1, 10, 10, 1), { M(1, 10, 100, 100), M(1, 10, 100, 100) }).status == pa::Status::InvalidRoster);
    CHECK(pa::Collect(K(0, 10, 10, 1), { M(0, 10, 100, 100) }).status == pa::Status::InvalidRoster);
    auto k = K(1, 10, 10, 1); k.x = NAN;
    CHECK(pa::Collect(k, { M(1, 10, 100, 100) }).status == pa::Status::InvalidRoster);
    auto k0 = K(1, 10, 10, 1); k0.mapId = 0;
    CHECK(pa::Collect(k0, { M(1, 10, 100, 100, true, true, 0) }).status == pa::Status::InvalidRoster);
    CHECK(!pa::Collect(K(1, 10, -1, 1), { M(1, 10, 100, 100) }));
}

static void OrderIndependence()
{
    std::vector<pa::MemberSnapshot> ros = { M(44, 12, 105, 100), M(3, 9, 90, 95), M(17, 30, 100, 117), M(8, 10, 100, 100),
                                            M(21, 10, 130, 100), M(5, 10, 100, 100, false) };
    std::sort(ros.begin(), ros.end(), [](auto& a, auto& b) { return a.id < b.id; });
    const auto base = pa::Collect(K(8, 15, 333, 11), ros);
    CHECK(base.status == pa::Status::Ok && base.n == 4);
    int perms = 0;
    do {
        const auto r = pa::Collect(K(8, 15, 333, 11), ros);
        bool same = r.status == base.status && r.n == base.n && r.entries.size() == base.entries.size();
        for (size_t i = 0; same && i < r.entries.size(); ++i)
            same = r.entries[i].id == base.entries[i].id && r.entries[i].exp == base.entries[i].exp &&
                   r.entries[i].gold == base.entries[i].gold;
        CHECK(same);
        ++perms;
    } while (std::next_permutation(ros.begin(), ros.end(), [](auto& a, auto& b) { return a.id < b.id; }));
    CHECK(perms == 720);
    for (size_t i = 1; i < base.entries.size(); ++i) CHECK(base.entries[i - 1].id < base.entries[i].id);
}

static void SoloEqualsLegacy()
{
    // Legacy single-player award: killer gets ComposeApproved(base, 1, mlvl, own level) EXP and all gold.
    for (int64_t lvl : { 1, 5, 10, 25, 60 })
        for (int64_t exp : { 0, 1, 7, 21, 1000, 123456789 })
            for (uint32_t gold : { 0u, 1u, 5u, 99u }) {
                const auto r = pa::Collect(K(42, 10, exp, gold), { M(42, lvl, 100, 100) });
                const auto legacy = LevelDifferenceExpRules::ComposeApproved(exp, 1, 10, lvl);
                CHECK(r.status == pa::Status::Ok && r.n == 1 && r.entries.size() == 1);
                CHECK(r.entries[0].id == 42 && r.entries[0].exp == legacy.experience && r.entries[0].gold == gold);
            }
    // Same level: exactly base EXP (100% * 100%).
    CHECK(pa::Collect(K(42, 10, 1000, 3), { M(42, 10, 100, 100) }).entries[0].exp == 1000);
}

int main()
{
    Range(); Exclusions(); PartyPercent(); LevelDiffTable(); SingleFloor(); Gold(); Invalid(); OrderIndependence();
    SoloEqualsLegacy();
    std::printf("party_award_collect_tests: %d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
