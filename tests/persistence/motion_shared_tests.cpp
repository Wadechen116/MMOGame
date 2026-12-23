// R-04 H3 shared encoding: byte-equality of SnapshotBuilder::BuildFromShared (one SharedFrame per view group per
// tick) against the per-recipient encoder BuildPreparedInto, over many observers and ticks (owner: Claude).
// Covers: self excluded, entering/leaving a group (AOI), observers hopping between groups (multiple cells), skipped
// ticks (snapshot interval), forced keyframes, first build, multi-part (>200 entities), empty deltas, unchanged
// entities, invalid frames (fallback reports the same error), oversize lists, and ForgetObserver.
// Built twice more with MMO_H3_MUTANT=1/2 (wrongly shared recipient-specific data); those builds must FAIL.
#include "../../Server/Core/MotionCore.h"
#include <MotionRules.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace mmo::motion;
using Prep = SnapshotBuilder::Prepared;

static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; if (g_failed < 20) std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static std::vector<char> Join(const SnapshotResult& r)
{
    std::vector<char> o;
    for (const auto& p : r.parts) { uint32_t n = uint32_t(p.size()); o.insert(o.end(), (char*)&n, (char*)&n + 4); o.insert(o.end(), p.begin(), p.end()); }
    return o;
}
static std::vector<char> Join(const std::vector<SharedPart>& ps)
{
    std::vector<char> o;
    for (const auto& p : ps) {
        uint32_t n = uint32_t(sizeof(p.header) + p.an + p.bn);
        o.insert(o.end(), (char*)&n, (char*)&n + 4);
        o.insert(o.end(), (const char*)&p.header, (const char*)&p.header + sizeof(p.header));
        if (p.an) o.insert(o.end(), p.a, p.a + p.an);
        if (p.bn) o.insert(o.end(), p.b, p.b + p.bn);
    }
    return o;
}

struct Stats { size_t shared = 0, sharedDelta = 0, sharedKey = 0, fallback = 0, multipart = 0, selfSkipped = 0, emptyDelta = 0, errors = 0; };

struct Ent { uint32_t id; uint8_t kind; float x, y; uint8_t dir, state; };

// One random world run. groups: number of view groups; players/monsters per run; ticks.
static void Run(uint32_t seed, int players, int monsters, int groups, int ticks, Stats& st, bool injectInvalid)
{
    std::mt19937 rng(seed);
    auto U = [&](int a, int b) { return std::uniform_int_distribution<int>(a, b)(rng); };
    std::vector<Ent> pl(players), mo(monsters);
    std::vector<int> grp(players), mgrp(monsters);
    for (int i = 0; i < players; ++i) { pl[i] = { uint32_t(i + 1), 1, float(U(10, 900)) + 0.25f, float(U(10, 900)), uint8_t(U(0, 3)), 0 }; grp[i] = U(0, groups - 1); }
    for (int i = 0; i < monsters; ++i) { mo[i] = { uint32_t(1000 + i), 2, float(U(10, 900)), float(U(10, 900)), 0, 0 }; mgrp[i] = U(0, groups - 1); }
    // A few observers are not in their own group's list (self absent) - e.g. dead/absent self entry.
    std::vector<bool> selfHidden(players);
    for (int i = 0; i < players; ++i) selfHidden[i] = U(0, 19) == 0;
    SnapshotBuilder ref, sh;
    std::vector<SharedFrame> frames(groups);
    std::vector<SnapshotResult> rres(1), sres(1);
    std::vector<SharedPart> parts;
    for (int t = 1; t <= ticks; ++t) {
        const ServerTick tick = ServerTick(t * 7 + seed);
        // Movement: ~60% of players move; some move back to the exact previous spot (unchanged after a skip).
        for (int i = 0; i < players; ++i) {
            int r = U(0, 9);
            if (r < 6) { pl[i].x = std::min(990.f, std::max(1.f, pl[i].x + float(U(-3, 3)) / 8)); pl[i].y = std::min(990.f, std::max(1.f, pl[i].y + float(U(-3, 3)) / 8)); pl[i].state = 1; }
            else if (r == 6) pl[i].state = 0;
            else if (r == 7) pl[i].dir = uint8_t(U(0, 3));
            if (U(0, 30) == 0) grp[i] = U(0, groups - 1);  // hop to another cell (enter/leave AOI)
        }
        for (int i = 0; i < monsters; ++i) { if (U(0, 3) == 0) mo[i].x = std::min(990.f, mo[i].x + 0.5f); if (U(0, 60) == 0) mgrp[i] = U(0, groups - 1); }
        // Group lists (key-sorted: players kind 1 before monsters kind 2, by id).
        std::vector<std::vector<Prep>> lists(groups);
        for (int i = 0; i < players; ++i) if (!selfHidden[i]) lists[grp[i]].push_back(SnapshotBuilder::Prepare({ pl[i].id, 1, pl[i].x, pl[i].y, pl[i].dir, pl[i].state }));
        for (int i = 0; i < monsters; ++i) lists[mgrp[i]].push_back(SnapshotBuilder::Prepare({ mo[i].id, 2, mo[i].x, mo[i].y, 0, 0 }));
        int badGroup = -1;
        if (injectInvalid && t % 5 == 0) {  // out-of-bounds entity: frame !ok, both paths must report InvalidEntity
            badGroup = U(0, groups - 1);
            lists[badGroup].push_back(SnapshotBuilder::Prepare({ 9999, 2, 1e9f, 1e9f, 0, 0 }));
        }
        for (int g = 0; g < groups; ++g) SnapshotBuilder::PrepareShared(frames[g], tick, lists[g].data(), lists[g].size());
        if (badGroup >= 0) CHECK(!frames[badGroup].ok());
        for (int i = 0; i < players; ++i) {
            const uint32_t oid = pl[i].id;
            if (U(0, 3) == 0) continue;  // skipped tick (snapshot interval > 1)
            if (U(0, 200) == 0) { ref.ForgetObserver(oid); sh.ForgetObserver(oid); }
            const bool kf = U(0, 15) == 0;
            const uint64_t selfKey = SnapshotBuilder::KeyOf(1, oid);
            std::vector<Prep> own;
            for (const Prep& p : lists[grp[i]]) if (p.key != selfKey) own.push_back(p);
            SnapshotResult& rr = rres[0];
            const bool rok = ref.BuildPreparedInto(oid, tick, own.data(), own.size(), kf, rr);
            const std::vector<char> want = rok ? Join(rr) : std::vector<char>{};
            std::vector<char> got;
            bool sok;
            const size_t before = sh.LastSentCount(oid);
            const bool hadBase = sh.HasObserver(oid);
            if (sh.BuildFromShared(oid, selfKey, frames[grp[i]], kf, parts)) {
                got = Join(parts); sok = true; ++st.shared;
                (kf || !hadBase) ? ++st.sharedKey : ++st.sharedDelta;
                if (parts.size() > 1) ++st.multipart;
                if (parts.empty()) ++st.emptyDelta;
                for (const auto& p : parts) if (p.bn) ++st.selfSkipped;
            } else {
                CHECK(sh.LastSentCount(oid) == before);  // refused: state untouched
                SnapshotResult& sr = sres[0];
                sok = sh.BuildPreparedInto(oid, tick, own.data(), own.size(), kf, sr);
                if (sok) got = Join(sr);
                else CHECK(sr.error == rr.error);
                ++st.fallback;
            }
            if (!rok) ++st.errors;
            CHECK(sok == rok);
            CHECK(got == want);
            CHECK(sh.LastSentCount(oid) == ref.LastSentCount(oid));
            CHECK(sh.HasObserver(oid) == ref.HasObserver(oid));
        }
    }
}

int main()
{
    Stats st;
    // Small crowds, several cells, many hops.
    for (uint32_t s = 1; s <= 6; ++s) Run(s, 40, 12, 4, 120, st, false);
    // Crowded zone: one group > 200 entities (multi-part), also the self-skip across a part boundary.
    for (uint32_t s = 11; s <= 13; ++s) Run(s, 260, 30, 1, 40, st, false);
    for (uint32_t s = 21; s <= 22; ++s) Run(s, 230, 0, 2, 40, st, false);
    // Invalid frames: fallback reports the same error.
    Run(31, 30, 5, 3, 60, st, true);
    std::printf("shared %zu (delta %zu, keyframe %zu, multipart %zu, self-split parts %zu, empty delta %zu), fallback %zu, errors %zu\n",
                st.shared, st.sharedDelta, st.sharedKey, st.multipart, st.selfSkipped, st.emptyDelta, st.fallback, st.errors);
    // Coverage: every edge actually exercised.
    CHECK(st.sharedDelta > 1000);
    CHECK(st.sharedKey > 100);
    CHECK(st.multipart > 50);
    CHECK(st.selfSkipped > 100);
    CHECK(st.fallback > 100);
    CHECK(st.errors > 0);

    // Directed: empty keyframe for an observer alone in its group (frame = only itself).
    {
        SnapshotBuilder ref, sh; SharedFrame f; std::vector<SharedPart> parts; SnapshotResult r;
        Prep self = SnapshotBuilder::Prepare({ 5, 1, 10, 10, 0, 0 });
        CHECK(SnapshotBuilder::PrepareShared(f, 3, &self, 1));
        CHECK(sh.BuildFromShared(5, self.key, f, false, parts));
        CHECK(ref.BuildPreparedInto(5, 3, nullptr, 0, false, r));
        CHECK(Join(parts) == Join(r));
        CHECK(parts.size() == 1 && parts[0].header.count == 0 && parts[0].header.flags == 1);
        // Next tick, unchanged: empty delta, no part on both.
        CHECK(SnapshotBuilder::PrepareShared(f, 4, &self, 1));
        CHECK(sh.BuildFromShared(5, self.key, f, false, parts));
        CHECK(ref.BuildPreparedInto(5, 4, nullptr, 0, false, r));
        CHECK(parts.empty() && r.parts.empty());
    }
    // Directed: unsorted / duplicate group list is refused by PrepareShared (per-observer path reports it).
    {
        SharedFrame f;
        Prep a = SnapshotBuilder::Prepare({ 2, 1, 10, 10, 0, 0 }), b = SnapshotBuilder::Prepare({ 1, 1, 10, 10, 0, 0 });
        Prep v[2] = { a, b };
        CHECK(!SnapshotBuilder::PrepareShared(f, 1, v, 2));
        Prep d[2] = { a, a };
        CHECK(!SnapshotBuilder::PrepareShared(f, 1, d, 2));
    }
    // Directed: a frame served to one observer is refused for a different self key base (excluded mismatch).
    {
        SnapshotBuilder sh; SharedFrame f; std::vector<SharedPart> parts;
        Prep v[3] = { SnapshotBuilder::Prepare({ 1, 1, 10, 10, 0, 0 }), SnapshotBuilder::Prepare({ 2, 1, 11, 10, 0, 0 }), SnapshotBuilder::Prepare({ 3, 1, 12, 10, 0, 0 }) };
        CHECK(SnapshotBuilder::PrepareShared(f, 1, v, 3));
        CHECK(sh.BuildFromShared(1, v[0].key, f, false, parts));
        CHECK(parts.size() == 1 && parts[0].header.count == 2);
        CHECK(SnapshotBuilder::PrepareShared(f, 2, v, 3));
        CHECK(!sh.BuildFromShared(1, v[1].key, f, false, parts));  // wrong self for this observer's base
    }
    std::printf("motion_shared_tests: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
