// Motion v1 server core helpers (owner: Claude). Pure unit tests, no network/DB. Usage: motion_core_tests
#include "../../Server/Core/MotionCore.h"
#include <MotionRules.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <limits>
#include <random>
#include <unordered_map>
#include <set>

using namespace mmo::motion;

static int g_checks = 0, g_failed = 0;
#define CHECK(c) do { ++g_checks; if (!(c)) { ++g_failed; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

static C2S_MoveInput In(uint32_t seq, float x = 1.f, float y = 2.f)
{ C2S_MoveInput p{}; p.seq = seq; p.x = x; p.y = y; p.direction = 1; return p; }

static S2C_WorldSnapshot Header(const std::vector<char>& b)
{ S2C_WorldSnapshot h{}; std::memcpy(&h, b.data(), sizeof h); return h; }

static std::vector<AoiEntity> Many(size_t n)
{
    std::vector<AoiEntity> v; v.reserve(n);
    for (size_t i = 0; i < n; ++i) v.push_back({uint32_t(i + 1), uint8_t(1 + i % 2), float(i % 500), float(i / 500), 0, 0});
    return v;
}

static void TestSession()
{
    MotionSession s;
    CHECK(s.Push(In(1)) == PushResult::Disabled);
    CHECK(!s.Enable(2) && !s.Enabled());
    CHECK(s.Enable(1) && s.Enabled() && s.Version() == 1);
    CHECK(s.Push(In(0)) == PushResult::Invalid);
    CHECK(s.Push(In(1, NAN)) == PushResult::Invalid);
    CHECK(s.Push(In(5)) == PushResult::Queued);
    CHECK(s.Push(In(5)) == PushResult::Stale);  // duplicate
    CHECK(s.Push(In(4)) == PushResult::Stale);  // <= last queued
    CHECK(s.Push(In(6)) == PushResult::Queued);
    auto a = s.PopForTick(); CHECK(a && a->ackSeq == 5 && a->input.seq == 5 && s.LastSeq() == 5);
    auto b = s.PopForTick(); CHECK(b && b->ackSeq == 6);
    CHECK(!s.PopForTick());
    CHECK(s.Push(In(6)) == PushResult::Stale);  // <= lastSeq
    CHECK(s.Push(In(3)) == PushResult::Stale);
    // Bound: 8 queued, 9th drops oldest.
    for (uint32_t q = 10; q < 18; ++q) CHECK(s.Push(In(q)) == PushResult::Queued);
    CHECK(s.Queued() == MaxQueuedInputs);
    CHECK(s.Push(In(18)) == PushResult::QueuedDroppedOldest);
    CHECK(s.Queued() == MaxQueuedInputs);
    auto c = s.PopForTick(); CHECK(c && c->ackSeq == 11);    // 10 dropped
    CHECK(s.Queued() == 7);                                  // exactly one per pop
    s.Disable(); CHECK(!s.PopForTick() && s.Push(In(100)) == PushResult::Disabled);
}

static void TestClock()
{
    TickCounter t; t.tick = 0xFFFFFFFFu; CHECK(t.Advance() == 0); CHECK(TickDiff(2, 0xFFFFFFFEu) == 4);
    ServerClock c(1000); CHECK(c.TimeMs(1500) == 500);
    CHECK(c.TimeMs(1000 + 0x100000005ull) == 5);               // wraps u32
    CHECK(ElapsedMs(3, 0xFFFFFFFEu) == 5);
}

static void TestQuantize()
{
    int32_t q = 0;
    const float samples[] = {0.f, 1.f, -1.f, 0.0078125f, -0.0078125f, 123.456f, -987.654f, 4095.99f, 1e5f + 0.3f, 1e7f, -1e7f};
    for (float v : samples) { CHECK(Quantize(v, q)); CHECK(std::abs(double(Dequantize(q)) - double(v)) <= 1.0 / 128 + 1e-9); }
    for (int i = -20000; i <= 20000; ++i) {
        float v = i * 0.0137f; Quantize(v, q);
        if (std::abs(double(Dequantize(q)) - double(v)) > 1.0 / 128 + 1e-9) { CHECK(false); break; }
    }
    CHECK(Quantize(0.0078125f, q) && q == 1);   // +0.5 rounds away from zero
    CHECK(Quantize(-0.0078125f, q) && q == -1);
    CHECK(Quantize(1e7f, q) && q == 640000000);
    q = 77;
    CHECK(!Quantize(std::numeric_limits<float>::quiet_NaN(), q) && q == 77);
    CHECK(!Quantize(std::numeric_limits<float>::infinity(), q));
    CHECK(!Quantize(-std::numeric_limits<float>::infinity(), q));
    CHECK(!Quantize(1.0001e7f, q));
    int32_t qx = 5, qy = 6;
    CHECK(!QuantizePosition(1.f, NAN, qx, qy) && qx == 5 && qy == 6);
    CHECK(QuantizePosition(1.5f, -2.25f, qx, qy) && qx == 96 && qy == -144);
}

static void TestSnapshotDelta()
{
    SnapshotBuilder b;
    std::vector<AoiEntity> v = {{1, 1, 1.f, 1.f, 0, 0}, {2, 1, 2.f, 2.f, 0, 0}, {2, 2, 3.f, 3.f, 0, 0}};
    auto r = b.Build(7, 1, v, false); // first build forced keyframe; player 2 and monster 2 are distinct
    CHECK(r.ok() && r.keyframe && r.entityCount == 3 && r.parts.size() == 1);
    CHECK(Header(r.parts[0]).flags == 1);
    CHECK(r.parts[0].size() == sizeof(S2C_WorldSnapshot) + 3 * 15);
    r = b.Build(7, 2, v, false);       // unchanged
    CHECK(r.ok() && r.entityCount == 0 && r.parts.empty());
    v[1].x = 2.5f; v[2].state = 1;
    r = b.Build(7, 3, v, false);
    CHECK(r.ok() && r.entityCount == 2 && Header(r.parts[0]).flags == 0 && Header(r.parts[0]).serverTick == 3);
    v[0].x += 0.001f;                  // below quantum -> unchanged
    r = b.Build(7, 4, v, false); CHECK(r.ok() && r.entityCount == 0);
    r = b.Build(7, 5, v, true);  CHECK(r.ok() && r.entityCount == 3 && Header(r.parts[0]).flags == 1);
    // Leave: entity 1 removed from last-sent; re-entry with same position is resent.
    auto left = v; left.erase(left.begin());
    r = b.Build(7, 6, left, false); CHECK(r.ok() && r.entityCount == 0 && b.LastSentCount(7) == 2);
    r = b.Build(7, 7, v, false);    CHECK(r.ok() && r.entityCount == 1);
    // Errors do not touch state.
    auto dup = v; dup.push_back(v[0]);
    r = b.Build(7, 8, dup, false); CHECK(r.error == SnapshotError::DuplicateEntity && r.parts.empty());
    auto bad = v; bad[0].x = NAN;
    r = b.Build(7, 8, bad, false); CHECK(r.error == SnapshotError::InvalidEntity);
    bad = v; bad[0].kind = 3;      r = b.Build(7, 8, bad, false); CHECK(r.error == SnapshotError::InvalidEntity);
    bad = v; bad[0].id = 0;        r = b.Build(7, 8, bad, false); CHECK(r.error == SnapshotError::InvalidEntity);
    CHECK(b.LastSentCount(7) == 3);
    b.ForgetObserver(7); CHECK(!b.HasObserver(7));
    r = b.Build(7, 9, v, false); CHECK(r.keyframe && r.entityCount == 3);
}

static void TestStagger()
{
    for (uint32_t obs = 0; obs < 100; ++obs) {
        int kf = 0; uint32_t first = 0;
        for (ServerTick t = 1; t <= 90; ++t) if (IsKeyframeTick(t, obs)) { if (!kf) first = t; ++kf; }
        CHECK(kf == 3);
        CHECK((first + obs) % 30 == 0);
    }
    std::set<uint32_t> phases; for (uint32_t obs = 0; obs < 30; ++obs) for (ServerTick t = 0; t < 30; ++t) if (IsKeyframeTick(t, obs)) phases.insert(t);
    CHECK(phases.size() == 30);        // 30 observers spread over 30 distinct ticks
    SnapshotBuilder b; auto v = Many(5);
    b.BuildAuto(3, 1, v);              // initial keyframe
    int keyframes = 0;
    for (ServerTick t = 2; t <= 61; ++t) { auto r = b.BuildAuto(3, t, v); if (r.keyframe) { ++keyframes; CHECK(r.entityCount == 5 && (t + 3) % 30 == 0); } else CHECK(r.entityCount == 0); }
    CHECK(keyframes == 2);
}

static void CheckParts(const SnapshotResult& r, size_t entities, ServerTick tick)
{
    const size_t expect = (entities + 199) / 200;
    CHECK(r.ok() && r.parts.size() == expect && r.entityCount == entities);
    size_t total = 0; std::set<uint64_t> ids;
    for (size_t i = 0; i < r.parts.size(); ++i) {
        auto h = Header(r.parts[i]);
        CHECK(h.partIndex == i && h.partCount == expect && h.serverTick == tick && h.count <= 200);
        CHECK(r.parts[i].size() == 11 + size_t(h.count) * 15);
        CHECK(MotionRules::Snapshot(r.parts[i].data(), r.parts[i].size()));
        for (size_t j = 0; j < h.count; ++j) {
            MotionEntity e{}; std::memcpy(&e, r.parts[i].data() + 11 + j * 15, 15);
            ids.insert((uint64_t(e.kind) << 32) | e.id);
        }
        total += h.count;
    }
    CHECK(total == entities && ids.size() == entities);
}

static void TestSplit()
{
    const size_t sizes[] = {1, 199, 200, 201, 400, 12799, 12800};
    for (size_t n : sizes) { SnapshotBuilder b; CheckParts(b.Build(1, 42, Many(n), true), n, 42); }
    SnapshotBuilder b;
    auto r = b.Build(1, 42, Many(200), true); CHECK(r.parts.size() == 1 && Header(r.parts[0]).count == 200);
    r = b.Build(2, 42, Many(201), true); CHECK(r.parts.size() == 2 && Header(r.parts[1]).count == 1);
    r = b.Build(3, 42, Many(12800), true); CHECK(r.parts.size() == 64 && Header(r.parts[63]).partIndex == 63);
    b.Build(4, 1, Many(3), true);
    r = b.Build(4, 42, Many(12801), true);
    CHECK(r.error == SnapshotError::TooManyEntities && r.parts.empty() && b.LastSentCount(4) == 3);
    CHECK(std::strlen(ToString(r.error)) > 0);
    // Delta of 12801 is also refused even if few entities changed? AOI list itself exceeds the cap -> error.
    r = b.Build(4, 43, Many(12801), false); CHECK(r.error == SnapshotError::TooManyEntities);
}

static void TestReplies()
{
    S2C_MotionReady mr{}; CHECK(BuildMotionReady(10, 1234, 20, mr) && MotionRules::Valid(mr) && mr.version == 1);
    CHECK(!BuildMotionReady(10, 1234, 0, mr));
    S2C_SelfAck sa{}; CHECK(BuildSelfAck(9, 10, 1.f, 2.f, SelfAckClamped | SelfAckRejected, sa) && MotionRules::Valid(sa) && sa.ackSeq == 9);
    CHECK(!BuildSelfAck(9, 10, NAN, 2.f, 0, sa));
    CHECK(!BuildSelfAck(9, 10, 1.f, 2.f, 4, sa));
    for (uint8_t c = 0; c <= 6; ++c) {
        S2C_ActionResult ar{}; CHECK(BuildActionResult(5, ActionResultCode(c), 10, 100000, ar) && MotionRules::Valid(ar));
        CHECK(ar.result == c && ar.cooldownRemainMs == 65535);
    }
    S2C_ActionResult ar{}; CHECK(!BuildActionResult(0, ActionResultCode::Ok, 1, 0, ar));
    CHECK(!BuildActionResult(1, ActionResultCode(7), 1, 0, ar));
    S2C_CombatEvent ce{}; CHECK(BuildCombatEvent(10, 1, 2, 30, CombatCritical | CombatSkill, -5, ce) && MotionRules::Valid(ce) && ce.targetHp == 0);
    CHECK(!BuildCombatEvent(10, 0, 2, 30, 0, 5, ce));
    CHECK(!BuildCombatEvent(10, 1, 2, -1, 0, 5, ce));
    S2C_TimeSync ts = BuildTimeSync(7, 8, 9); CHECK(ts.clientTimeMs == 7 && ts.serverTick == 8 && ts.serverTimeMs == 9);
    CHECK(sizeof(MotionEntity) == 15 && sizeof(S2C_WorldSnapshot) == 11 && sizeof(S2C_ActionResult) == 11);
}

// ---- Reference: the original per-observer hash-diff SnapshotBuilder, kept verbatim as the oracle -----------------
namespace ref {
static uint64_t Key(uint8_t kind, uint32_t id) { return (uint64_t(kind) << 32) | id; }
static bool Same(const MotionEntity& a, const MotionEntity& b)
{ return a.qx == b.qx && a.qy == b.qy && a.direction == b.direction && a.state == b.state; }
class Builder {
public:
    std::unordered_map<uint32_t, std::unordered_map<uint64_t, MotionEntity>> lastSent_;
    SnapshotResult Build(uint32_t observerId, ServerTick tick, const std::vector<AoiEntity>& aoi, bool keyframe)
    {
        SnapshotResult r;
        auto prevIt = lastSent_.find(observerId);
        if (prevIt == lastSent_.end()) keyframe = true;
        r.keyframe = keyframe;
        if (aoi.size() > MaxSnapshotEntities) { r.error = SnapshotError::TooManyEntities; return r; }
        std::unordered_map<uint64_t, MotionEntity> current;
        std::vector<MotionEntity> out;
        for (const AoiEntity& a : aoi) {
            MotionEntity e{};
            e.id = a.id; e.kind = a.kind; e.direction = a.direction; e.state = a.state;
            int32_t qx = 0, qy = 0;
            const bool quantized = QuantizePosition(a.x, a.y, qx, qy);
            e.qx = qx; e.qy = qy;
            if (!quantized || !MotionRules::Valid(e)) { r.error = SnapshotError::InvalidEntity; return r; }
            const uint64_t k = Key(e.kind, e.id);
            if (!current.emplace(k, e).second) { r.error = SnapshotError::DuplicateEntity; return r; }
            bool changed = true;
            if (!keyframe) { auto p = prevIt->second.find(k); changed = p == prevIt->second.end() || !Same(p->second, e); }
            if (changed) out.push_back(e);
        }
        const size_t per = MotionRules::MaxEntitiesPerPart;
        const size_t partCount = out.empty() ? (keyframe ? 1 : 0) : (out.size() + per - 1) / per; // empty keyframe: 1 part
        std::vector<std::vector<char>> parts;
        for (size_t i = 0; i < partCount; ++i) {
            const size_t begin = i * per, n = out.empty() ? 0 : std::min(per, out.size() - begin);
            S2C_WorldSnapshot h{};
            h.serverTick = tick; h.count = uint16_t(n); h.flags = keyframe ? 1 : 0;
            h.partIndex = uint16_t(i); h.partCount = uint16_t(partCount);
            std::vector<char> bytes(sizeof h + n * sizeof(MotionEntity));
            std::memcpy(bytes.data(), &h, sizeof h);
            if (n) std::memcpy(bytes.data() + sizeof h, out.data() + begin, n * sizeof(MotionEntity));
            if (!MotionRules::Snapshot(bytes.data(), bytes.size())) { r.error = SnapshotError::ValidatorRejected; return r; }
            parts.push_back(std::move(bytes));
        }
        r.entityCount = out.size();
        r.parts = std::move(parts);
        lastSent_[observerId] = std::move(current);
        return r;
    }
    size_t LastSentCount(uint32_t o) const { auto it = lastSent_.find(o); return it == lastSent_.end() ? 0 : it->second.size(); }
};
} // namespace ref

static bool SameResult(const SnapshotResult& a, const SnapshotResult& b)
{ return a.error == b.error && a.keyframe == b.keyframe && a.entityCount == b.entityCount && a.parts == b.parts; }

// Randomized enter/leave/move/idle/keyframe/forget/invalid/duplicate sequences: the optimized builder (both Build and
// the buffer-reusing BuildInto) must produce byte-identical results and identical last-sent bookkeeping.
static void TestEquivalenceRandom()
{
    std::mt19937 rng(12345);
    auto U = [&](uint32_t n) { return uint32_t(rng() % n); };
    for (int round = 0; round < 40; ++round) {
        const uint32_t pool = 20 + U(round % 4 == 0 ? 600 : 60); // some rounds exceed 200 per part -> multipart
        std::vector<AoiEntity> world;
        for (uint32_t i = 0; i < pool; ++i)
            world.push_back({ 1 + U(pool), uint8_t(1 + U(2)), float(U(4000)) / 8.f, float(U(4000)) / 8.f, uint8_t(U(4)), uint8_t(U(4)) });
        // de-duplicate (kind,id) in the world table; duplicates are injected deliberately below
        std::sort(world.begin(), world.end(), [](const AoiEntity& x, const AoiEntity& y) { return x.kind != y.kind ? x.kind < y.kind : x.id < y.id; });
        world.erase(std::unique(world.begin(), world.end(), [](const AoiEntity& x, const AoiEntity& y) { return x.kind == y.kind && x.id == y.id; }), world.end());
        SnapshotBuilder opt, opt2, opt3; ref::Builder rb; SnapshotResult reused, reused3;
        const uint32_t observers = 1 + U(6);
        std::vector<std::vector<uint8_t>> inView(observers + 1, std::vector<uint8_t>(world.size(), 0));
        for (ServerTick tick = 1; tick <= 90; ++tick) {
            for (AoiEntity& e : world) { // move / idle / state flips; half-unit and 1/128 offsets probe rounding
                const uint32_t m = U(10);
                if (m < 4) { e.x = std::max(0.f, e.x + (float(int(U(9)) - 4)) / 128.f); e.y = std::max(0.f, e.y + float(int(U(3)) - 1) / 64.f); }
                else if (m == 4) e.direction = uint8_t(U(4));
                else if (m == 5) e.state = uint8_t(U(4));
            }
            for (uint32_t o = 1; o <= observers; ++o) {
                std::vector<uint8_t>& v = inView[o];
                for (auto& f : v) { const uint32_t c = U(100); if (c < 8) f = 1; else if (c < 14) f = 0; } // enter / leave
                std::vector<AoiEntity> aoi;
                for (size_t i = 0; i < world.size(); ++i) if (v[i]) aoi.push_back(world[i]);
                if (U(2)) std::shuffle(aoi.begin(), aoi.end(), rng); // else key-sorted, like the AOI views (fast path)
                const uint32_t fault = U(100);
                if (fault < 3 && !aoi.empty()) aoi.insert(aoi.begin() + U(uint32_t(aoi.size())), aoi[U(uint32_t(aoi.size()))]);      // duplicate
                else if (fault < 5 && !aoi.empty()) aoi[U(uint32_t(aoi.size()))].x = fault == 3 ? NAN : -1.f;                         // invalid
                else if (fault < 6 && !aoi.empty()) aoi[U(uint32_t(aoi.size()))].state = 9;                                          // invalid state
                else if (fault < 7 && aoi.size() > 2) { aoi.push_back(aoi[0]); aoi.back().state = 9; aoi.push_back(aoi[1]); }        // dup after invalid
                else if (fault < 8 && aoi.size() > 2) { aoi.push_back(aoi[0]); aoi.push_back(aoi[1]); aoi.back().x = NAN; }         // invalid after dup
                if (U(100) == 0) { opt.ForgetObserver(o); opt2.ForgetObserver(o); opt3.ForgetObserver(o); rb.lastSent_.erase(o); }
                const bool kf = U(4) == 0 ? true : U(3) == 0 ? false : IsKeyframeTick(tick, o);
                const SnapshotResult a = rb.Build(o, tick, aoi, kf);
                const SnapshotResult b = opt.Build(o, tick, aoi, kf);
                const bool okInto = opt2.BuildInto(o, tick, aoi.data(), aoi.size(), kf, reused);
                std::vector<SnapshotBuilder::Prepared> prep;
                for (const AoiEntity& e : aoi) prep.push_back(SnapshotBuilder::Prepare(e));
                const bool ok3 = opt3.BuildPreparedInto(o, tick, prep.data(), prep.size(), kf, reused3);
                CHECK(SameResult(a, b));
                CHECK(SameResult(a, reused3) && ok3 == a.ok() && opt3.LastSentCount(o) == rb.LastSentCount(o));
                for (const auto& part : a.parts) CHECK(MotionRules::Snapshot(part.data(), part.size()));
                CHECK(SameResult(a, reused) && okInto == a.ok());
                CHECK(rb.LastSentCount(o) == opt.LastSentCount(o) && opt.LastSentCount(o) == opt2.LastSentCount(o));
                CHECK(opt.HasObserver(o) == (rb.lastSent_.count(o) != 0));
            }
        }
    }
    { // TooManyEntities leaves state untouched in both
        SnapshotBuilder opt; ref::Builder rb; auto small = Many(3), big = Many(MaxSnapshotEntities + 1);
        CHECK(SameResult(rb.Build(9, 1, small, true), opt.Build(9, 1, small, true)));
        CHECK(SameResult(rb.Build(9, 2, big, false), opt.Build(9, 2, big, false)));
        CHECK(SameResult(rb.Build(9, 3, small, false), opt.Build(9, 3, small, false)));
        auto full = Many(MaxSnapshotEntities);
        CHECK(SameResult(rb.Build(9, 4, full, false), opt.Build(9, 4, full, false)));
    }
}

static void CheckEmptyKeyframe(const SnapshotResult& r, ServerTick tick)
{
    CHECK(r.ok() && r.keyframe && r.entityCount == 0 && r.parts.size() == 1);
    if (r.parts.size() != 1) return;
    const auto h = Header(r.parts[0]);
    CHECK(h.count == 0 && h.partIndex == 0 && h.partCount == 1 && h.flags == 1 && h.serverTick == tick);
    CHECK(r.parts[0].size() == sizeof(S2C_WorldSnapshot));
    CHECK(MotionRules::Snapshot(r.parts[0].data(), r.parts[0].size()));
}

// Regression (Codex Qt end-to-end): an empty AOI must still produce a keyframe part, or the client never gets its
// first snapshot and never clears its cache when the last entity leaves.
static void TestEmptyKeyframe()
{
    SnapshotBuilder b; const std::vector<AoiEntity> none;
    CheckEmptyKeyframe(b.Build(5, 1, none, false), 1);         // first build, empty AOI -> one empty keyframe
    CHECK(b.HasObserver(5) && b.LastSentCount(5) == 0);
    auto r = b.Build(5, 2, none, false); CHECK(r.ok() && !r.keyframe && r.parts.empty()); // empty delta omitted
    SnapshotResult into;
    CHECK(b.BuildInto(6, 1, nullptr, 0, false, into)); CheckEmptyKeyframe(into, 1);
    auto v = Many(3);
    r = b.Build(5, 3, v, false); CHECK(r.ok() && r.entityCount == 3);
    r = b.Build(5, 4, none, false); CHECK(r.ok() && r.parts.empty() && b.LastSentCount(5) == 0); // last entity left
    CheckEmptyKeyframe(b.Build(5, 5, none, true), 5);          // next keyframe is empty, count 0
    ServerTick kt = 6; while (!IsKeyframeTick(kt, 5)) ++kt;
    CheckEmptyKeyframe(b.BuildAuto(5, kt, none), kt);
    ref::Builder rb; CHECK(SameResult(rb.Build(5, 1, none, false), SnapshotBuilder().Build(5, 1, none, false)));
}

int main()
{
    TestSession(); TestClock(); TestQuantize(); TestSnapshotDelta(); TestStagger(); TestSplit(); TestReplies();
    TestEquivalenceRandom();
    TestEmptyKeyframe();
    std::printf("motion_core_tests: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
