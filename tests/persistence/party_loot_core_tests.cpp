// PartyLootCore: every mode, exact window boundaries, leader-only SetMode, rotation fairness and join/leave,
// Random reproducibility + uniformity, exact money split, empty eligible list, state freeing, and a seeded 10k-op
// model test of the invariants.
#include "PartyLootCore.h"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <map>
#include <random>
#include <set>

using namespace mmo::core::partyloot;

static int g_pass = 0, g_fail = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static uint64_t Sum(const std::vector<std::pair<CharId, uint64_t>>& v)
{
    uint64_t s = 0;
    for (auto& p : v) s += p.second;  // shares never overflow: they sum to a uint64 amount
    return s;
}

static void TestBasicAndWindows()
{
    PartyLootCore lc;
    CHECK(lc.ModeOf(5) == Mode::Basic);
    const uint64_t t = 1000;
    Assignment a = lc.AssignDrop(5, 1, 11, {12, 11, 13}, t);
    CHECK(a.owner == 11 && a.party == 5);
    CHECK(a.ownerUntilMs == t + 30000 && a.partyUntilMs == t + 60000);
    CHECK(lc.States().empty());  // Basic by default keeps no state
    // owner window
    CHECK(PartyLootCore::CanPickUp(a, 11, 5, t));
    CHECK(!PartyLootCore::CanPickUp(a, 12, 5, t));
    CHECK(!PartyLootCore::CanPickUp(a, 12, 5, t + 29999));
    CHECK(!PartyLootCore::CanPickUp(a, 99, 0, t + 29999));
    // party window: exact boundary
    CHECK(PartyLootCore::CanPickUp(a, 12, 5, t + 30000));
    CHECK(PartyLootCore::CanPickUp(a, 11, 5, t + 30000));
    CHECK(!PartyLootCore::CanPickUp(a, 99, 0, t + 30000));
    CHECK(!PartyLootCore::CanPickUp(a, 98, 6, t + 59999));
    CHECK(PartyLootCore::CanPickUp(a, 12, 5, t + 59999));
    // public
    CHECK(PartyLootCore::CanPickUp(a, 99, 0, t + 60000));
    CHECK(PartyLootCore::CanPickUp(a, 98, 6, t + 60000));
    CHECK(!PartyLootCore::CanPickUp(a, 0, 0, t + 60000));
    // killer not in eligible list still owns in Basic
    a = lc.AssignDrop(5, 2, 40, {12, 13}, t);
    CHECK(a.owner == 40);
    // solo (party 0): party window does not open for pickerParty 0
    Assignment s = lc.AssignDrop(0, 3, 7, {}, t);
    CHECK(s.owner == 7 && s.party == 0);
    CHECK(!PartyLootCore::CanPickUp(s, 8, 0, t + 30000));
    CHECK(PartyLootCore::CanPickUp(s, 8, 0, t + 60000));
    // saturating windows
    Assignment big = lc.AssignDrop(5, 4, 11, {}, std::numeric_limits<uint64_t>::max() - 10);
    CHECK(big.ownerUntilMs == std::numeric_limits<uint64_t>::max());
    CHECK(big.partyUntilMs == std::numeric_limits<uint64_t>::max());
    // custom config + clamp publicAfter >= ownerWindow
    Config c; c.ownerWindowMs = 500; c.publicAfterMs = 100;
    PartyLootCore lc2(c);
    Assignment b = lc2.AssignDrop(1, 1, 3, {}, 0);
    CHECK(b.ownerUntilMs == 500 && b.partyUntilMs == 500);
    CHECK(!PartyLootCore::CanPickUp(b, 4, 0, 499) && PartyLootCore::CanPickUp(b, 4, 0, 500));
}

static void TestSetMode()
{
    Config c; c.maxParties = 2;
    PartyLootCore lc(c);
    CHECK(lc.SetMode(1, 2, 1, Mode::Sequential) == Result::NotLeader);
    CHECK(lc.ModeOf(1) == Mode::Basic && lc.States().empty());
    CHECK(lc.SetMode(0, 1, 1, Mode::Random) == Result::InvalidId);
    CHECK(lc.SetMode(1, 0, 0, Mode::Random) == Result::InvalidId);
    CHECK(lc.SetMode(1, -1, -1, Mode::Random) == Result::InvalidId);
    CHECK(lc.SetMode(1, 1, 1, Mode::Sequential) == Result::Ok);
    CHECK(lc.ModeOf(1) == Mode::Sequential);
    CHECK(lc.SetMode(1, 3, 1, Mode::Basic) == Result::NotLeader);
    CHECK(lc.ModeOf(1) == Mode::Sequential);
    CHECK(lc.SetMode(2, 5, 5, Mode::Random) == Result::Ok);
    CHECK(lc.SetMode(3, 6, 6, Mode::Random) == Result::CapReached);
    CHECK(lc.ModeOf(3) == Mode::Basic && lc.States().size() == 2);
    CHECK(lc.SetMode(2, 5, 5, Mode::Basic) == Result::Ok);  // existing entry at the cap: allowed
    lc.OnPartyDeleted(1);
    CHECK(lc.States().size() == 1 && lc.ModeOf(1) == Mode::Basic);
    lc.OnPartyDeleted(1);  // idempotent
    lc.OnPartyDeleted(77);
    CHECK(lc.States().size() == 1);
    CHECK(lc.SetMode(3, 6, 6, Mode::Random) == Result::Ok);
    lc.OnPartyDeleted(2); lc.OnPartyDeleted(3);
    CHECK(lc.States().empty());
}

static void TestSequential()
{
    PartyLootCore lc;
    CHECK(lc.SetMode(9, 30, 30, Mode::Sequential) == Result::Ok);
    std::vector<CharId> m{30, 10, 70, 20, 50, 40, 60};  // Members order (leader 30 first)
    std::map<CharId, int> cnt;
    // first cycle is ascending id
    std::vector<CharId> expect{10, 20, 30, 40, 50, 60, 70, 10};
    for (std::size_t i = 0; i < expect.size(); ++i) CHECK(lc.AssignDrop(9, i, 30, m, 0).owner == expect[i]);
    for (int i = 0; i < 6993; ++i) ++cnt[lc.AssignDrop(9, 100 + i, 30, m, 0).owner];
    int mn = 1 << 30, mx = 0;
    for (CharId c : m) { mn = std::min(mn, cnt[c]); mx = std::max(mx, cnt[c]); }
    CHECK(cnt.size() == 7 && mx - mn <= 1);  // each served within +-1
    // Assignment window/party also set in Sequential
    Assignment a = lc.AssignDrop(9, 1, 30, m, 5);
    CHECK(a.party == 9 && a.ownerUntilMs == 30005 && a.partyUntilMs == 60005);
    CHECK(PartyLootCore::CanPickUp(a, a.owner, 9, 5));
    CHECK(!PartyLootCore::CanPickUp(a, a.owner == 30 ? 10 : 30, 9, 5));

    // leave / join
    PartyLootCore r;
    CHECK(r.SetMode(1, 1, 1, Mode::Sequential) == Result::Ok);
    CHECK(r.AssignDrop(1, 0, 1, {1, 2, 3, 4}, 0).owner == 1);
    CHECK(r.AssignDrop(1, 0, 1, {1, 2, 3, 4}, 0).owner == 2);
    // 2 (the cursor) leaves: next is 3, not skipped
    CHECK(r.AssignDrop(1, 0, 1, {1, 3, 4}, 0).owner == 3);
    // 3 leaves, 5 joins
    CHECK(r.AssignDrop(1, 0, 1, {1, 4, 5}, 0).owner == 4);
    CHECK(r.AssignDrop(1, 0, 1, {1, 4, 5}, 0).owner == 5);
    CHECK(r.AssignDrop(1, 0, 1, {1, 4, 5}, 0).owner == 1);
    // a joiner with a low id waits until the cursor wraps; reordering (Delegate) changes nothing
    CHECK(r.AssignDrop(1, 0, 1, {5, 4, 1, 2}, 0).owner == 2);
    CHECK(r.AssignDrop(1, 0, 1, {5, 4, 1, 2}, 0).owner == 4);
    // with any fixed set after churn, each member served exactly once per n drops
    std::set<CharId> cyc;
    for (int i = 0; i < 4; ++i) cyc.insert(r.AssignDrop(1, 0, 1, {5, 4, 1, 2}, 0).owner);
    CHECK(cyc.size() == 4);
    // empty eligible -> killer; cursor follows
    CHECK(r.AssignDrop(1, 0, 3, {}, 0).owner == 3);
    CHECK(r.AssignDrop(1, 0, 3, {0, -5}, 0).owner == 3);
    // mode change keeps the cursor
    CHECK(r.SetMode(1, 1, 1, Mode::Basic) == Result::Ok);
    CHECK(r.AssignDrop(1, 0, 2, {1, 2, 4, 5}, 0).owner == 2);
    CHECK(r.SetMode(1, 1, 1, Mode::Sequential) == Result::Ok);
    CHECK(r.AssignDrop(1, 0, 2, {1, 2, 4, 5}, 0).owner == 4);
    // deletion frees and resets
    r.OnPartyDeleted(1);
    CHECK(r.States().empty() && r.ModeOf(1) == Mode::Basic);
    CHECK(r.AssignDrop(1, 0, 2, {1, 2, 4, 5}, 0).owner == 2);  // Basic: killer
    CHECK(r.SetMode(1, 1, 1, Mode::Sequential) == Result::Ok);
    CHECK(r.AssignDrop(1, 0, 2, {1, 2, 4, 5}, 0).owner == 1);  // fresh cursor
}

static void TestRandom()
{
    std::vector<CharId> m{30, 10, 70, 20, 50, 40, 60};
    PartyLootCore a, b;
    CHECK(a.SetMode(4, 30, 30, Mode::Random) == Result::Ok);
    CHECK(b.SetMode(4, 30, 30, Mode::Random) == Result::Ok);
    std::map<CharId, int> cnt;
    bool same = true;
    for (uint64_t d = 0; d < 7000; ++d) {
        CharId o = a.AssignDrop(4, d, 30, m, 0).owner;
        // reproducible: other instance, called in reverse-ish order, and repeated call
        same = same && o == b.AssignDrop(4, d, 30, m, 123).owner && o == a.AssignDrop(4, d, 30, m, 0).owner;
        ++cnt[o];
    }
    CHECK(same);
    CHECK(cnt.size() == 7);
    // Expected 1000 each, binomial sd = sqrt(7000 * 1/7 * 6/7) ~= 30.9. Tolerance +-150 ~= 4.85 sd: a fair
    // generator fails it with probability < 1e-5 per member; the run is deterministic anyway.
    for (CharId c : m) CHECK(cnt[c] >= 850 && cnt[c] <= 1150);
    // the seed matters, the party matters
    Config c2; c2.seed = 42;
    PartyLootCore s(c2);
    CHECK(s.SetMode(4, 30, 30, Mode::Random) == Result::Ok);
    CHECK(s.SetMode(5, 30, 30, Mode::Random) == Result::Ok);
    int diffSeed = 0, diffParty = 0;
    for (uint64_t d = 0; d < 100; ++d) {
        diffSeed += s.AssignDrop(4, d, 30, m, 0).owner != a.AssignDrop(4, d, 30, m, 0).owner;
        diffParty += s.AssignDrop(4, d, 30, m, 0).owner != s.AssignDrop(5, d, 30, m, 0).owner;
    }
    CHECK(diffSeed > 50 && diffParty > 50);
    // owner always eligible; empty -> killer
    CHECK(a.AssignDrop(4, 9, 77, {}, 0).owner == 77);
    CHECK(a.AssignDrop(4, 9, 77, {12}, 0).owner == 12);
    CHECK(a.AssignDrop(4, 9, 77, {12, 12, 12}, 0).owner == 12);
}

static void TestMoney()
{
    auto v = PartyLootCore::SplitMoney(10, 1, {5, 3, 9});
    CHECK(v.size() == 3 && v[0] == std::make_pair(CharId(5), uint64_t(4)) && v[1].second == 3 && v[2].second == 3);
    CHECK(v[1].first == 3 && v[2].first == 9 && Sum(v) == 10);
    v = PartyLootCore::SplitMoney(13, 1, {1, 2, 3, 4, 5, 6, 7});  // 13 = 7*1 + 6
    CHECK(Sum(v) == 13);
    for (int i = 0; i < 6; ++i) CHECK(v[i].second == 2);
    CHECK(v[6].second == 1);
    v = PartyLootCore::SplitMoney(0, 1, {1, 2, 3});
    CHECK(v.size() == 3 && Sum(v) == 0 && v[0].second == 0);
    v = PartyLootCore::SplitMoney(2, 1, {1, 2, 3});
    CHECK(v[0].second == 1 && v[1].second == 1 && v[2].second == 0);
    const uint64_t M = std::numeric_limits<uint64_t>::max();  // = 7 * 2635249153387078802 + 1
    v = PartyLootCore::SplitMoney(M, 1, {1, 2, 3, 4, 5, 6, 7});
    CHECK(Sum(v) == M && v[0].second == M / 7 + 1);
    for (int i = 1; i < 7; ++i) CHECK(v[i].second == M / 7);
    v = PartyLootCore::SplitMoney(M - 1, 1, {1, 2, 3, 4, 5, 6});
    CHECK(Sum(v) == M - 1);
    for (int i = 0; i < 6; ++i) CHECK(v[i].second == (M - 1) / 6 + (uint64_t(i) < (M - 1) % 6 ? 1 : 0));
    // empty eligible -> killer takes all
    v = PartyLootCore::SplitMoney(M, 42, {});
    CHECK(v.size() == 1 && v[0].first == 42 && v[0].second == M);
    // sanitize: invalid ids and duplicates dropped, order kept
    v = PartyLootCore::SplitMoney(5, 42, {3, 0, 3, -1, 2});
    CHECK(v.size() == 2 && v[0].first == 3 && v[0].second == 3 && v[1].first == 2 && v[1].second == 2);
}

static void TestModel()
{
    std::mt19937_64 rng(20261210);
    Config c; c.maxParties = 6;
    PartyLootCore lc(c);
    std::map<PartyId, Mode> modeM;
    std::map<PartyId, CharId> curM;
    bool ok = true;
    for (int op = 0; op < 10000; ++op) {
        PartyId p = PartyId(rng() % 9);  // includes 0
        int k = int(rng() % 6);
        if (k == 0) {
            CharId leader = CharId(rng() % 8), actor = rng() % 3 ? leader : CharId(rng() % 8);
            Mode m = Mode(rng() % 3);
            Result r = lc.SetMode(p, actor, leader, m);
            Result e = (p == 0 || actor <= 0 || leader <= 0) ? Result::InvalidId
                : actor != leader ? Result::NotLeader
                : (!modeM.count(p) && modeM.size() >= c.maxParties) ? Result::CapReached : Result::Ok;
            ok = ok && r == e;
            if (e == Result::Ok) { modeM[p] = m; curM.emplace(p, 0); }
        } else if (k == 1) {
            lc.OnPartyDeleted(p);
            modeM.erase(p); curM.erase(p);
        } else {
            std::vector<CharId> el;
            int n = int(rng() % 9);
            for (int i = 0; i < n; ++i) el.push_back(CharId(rng() % 12) - 1);
            CharId killer = CharId(rng() % 11) + 1;
            uint64_t now = rng() % 1000000, drop = rng();
            std::vector<CharId> s = PartyLootCore::Sanitize(el, killer);
            Assignment a = lc.AssignDrop(p, drop, killer, el, now);
            ok = ok && a.party == p && a.ownerUntilMs == now + 30000 && a.partyUntilMs == now + 60000;
            Mode m = modeM.count(p) ? modeM[p] : Mode::Basic;
            if (m == Mode::Basic) ok = ok && a.owner == killer;
            else ok = ok && std::find(s.begin(), s.end(), a.owner) != s.end();
            if (m == Mode::Sequential) {
                CharId cur = curM[p], best = 0, low = 0;
                for (CharId x : s) { if (!low || x < low) low = x; if (x > cur && (!best || x < best)) best = x; }
                ok = ok && a.owner == (best ? best : low);
                curM[p] = a.owner;
            }
            if (m == Mode::Random) ok = ok && a.owner == lc.AssignDrop(p, drop, killer, el, now).owner;
            // pickup windows
            CharId other = a.owner + 100;
            ok = ok && PartyLootCore::CanPickUp(a, a.owner, 0, now);
            ok = ok && !PartyLootCore::CanPickUp(a, other, p, now + 29999);
            ok = ok && PartyLootCore::CanPickUp(a, other, p, now + 30000) == (p != 0);
            ok = ok && !PartyLootCore::CanPickUp(a, other, p + 1, now + 59999);
            ok = ok && PartyLootCore::CanPickUp(a, other, p + 1, now + 60000);
            // money
            uint64_t amt = rng() % 4 == 0 ? std::numeric_limits<uint64_t>::max() - rng() % 100 : rng() % 100000;
            auto v = PartyLootCore::SplitMoney(amt, killer, el);
            ok = ok && v.size() == s.size() && Sum(v) == amt;
            for (std::size_t i = 0; i < v.size(); ++i)
                ok = ok && v[i].first == s[i] && v[i].second == amt / s.size() + (i < amt % s.size() ? 1 : 0);
        }
        // state invariants
        ok = ok && lc.States().size() == modeM.size() && lc.States().size() <= c.maxParties;
        for (auto& [pp, st] : lc.States()) ok = ok && modeM.count(pp) && modeM[pp] == st.mode && curM[pp] == st.cursor;
        if (!ok) { std::printf("model diverged at op %d\n", op); break; }
    }
    CHECK(ok);
}

int main()
{
    TestBasicAndWindows();
    TestSetMode();
    TestSequential();
    TestRandom();
    TestMoney();
    TestModel();
    std::printf("party_loot_core_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
