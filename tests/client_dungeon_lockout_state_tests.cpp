#include "DungeonLockoutState.h"

#include <array>
#include <cstdio>
#include <utility>

namespace {
using State = mmo::client::DungeonLockoutState;
namespace w = DungeonLockoutWire;
using Result = State::Result;
using BindResult = State::BindResult;
int checks = 0, failures = 0;
void Check(bool value, const char* label)
{
    ++checks;
    if (!value) { ++failures; std::printf("FAIL %s\n", label); }
}
constexpr State::Context Ctx{1, 1, UINT64_MAX, 7};
State::Catalog Catalog(unsigned count = 3)
{
    State::Catalog catalog{};
    catalog.count = static_cast<std::uint8_t>(count);
    for (unsigned i = 0; i < count && i < State::MaxKeys; ++i)
        catalog.keys[i] = {100 + i, static_cast<std::uint8_t>(i % 4)};
    return catalog;
}
bool Same(const State& a, const State& b)
{
    if (a.Bound() != b.Bound() || a.Binding() != b.Binding() || a.CatalogSize() != b.CatalogSize() ||
        a.CompleteVersion() != b.CompleteVersion()) return false;
    for (std::size_t i = 0; i < a.CatalogSize(); ++i) {
        const auto* x = a.At(i); const auto* y = b.At(i);
        if (!x || !y || !(x->key == y->key) || x->known != y->known || x->version != y->version ||
            x->entriesLeft != y->entriesLeft || x->boundSeq != y->boundSeq) return false;
    }
    return true;
}
w::Message Delta(std::uint32_t version, unsigned mask)
{
    w::Message value{};
    value.snapshotVersion = version;
    value.periodEndsInMs = 500;
    for (unsigned i = 0; i < 3; ++i)
        if (mask & (1u << i)) {
            value.rows[value.count++] = {100 + i, static_cast<std::uint8_t>(i % 4),
                static_cast<std::uint8_t>(version + i), version * 10 + i};
        }
    return value;
}
w::Message Complete(std::uint32_t version)
{
    auto value = Delta(version, 7);
    value.kind = w::Kind::QueryReply;
    value.requestId = 1;
    value.complete = true;
    return value;
}
void Unchanged(State& state, const w::Message& message, const State::Context& context, Result expected)
{
    const auto before = state;
    Check(state.Apply(message, context) == expected, "expected rejecting/stale/unchanged result");
    Check(Same(state, before), "all exposed state remains unchanged");
}
void CheckKey(const State& state, unsigned i, std::uint32_t version)
{
    const auto* row = state.Find({100 + i, static_cast<std::uint8_t>(i % 4)});
    Check(row != nullptr, "catalog row exists");
    if (!row) return;
    Check(row->known == (version != 0) && row->version == version, "per-key known/version");
    if (version)
        Check(row->entriesLeft == version + i && row->boundSeq == version * 10 + i,
              "per-key content follows latest received version");
}
void TestMerging()
{
    State state;
    Check(state.Bind(Ctx, Catalog()) == BindResult::Bound, "bind catalog");
    for (unsigned i = 0; i < 3; ++i) CheckKey(state, i, 0);
    Check(state.Find({999, 0}) == nullptr && state.At(3) == nullptr, "unknown catalog key/index distinguished");
    Check(state.Apply(Delta(5, 1), Ctx) == Result::Applied, "A-only delta");
    Check(state.Apply(Delta(5, 2), Ctx) == Result::Applied, "same version disjoint B delta is retained");
    CheckKey(state, 0, 5); CheckKey(state, 1, 5); CheckKey(state, 2, 0);
    Unchanged(state, Delta(5, 1), Ctx, Result::Unchanged);
    Check(state.Apply(Delta(3, 4), Ctx) == Result::Applied, "older disjoint C still supplies received state");
    CheckKey(state, 2, 3);
    Check(state.Apply(Complete(4), Ctx) == Result::Applied, "Complete retains newer pushed rows");
    Check(state.CompleteVersion() == 4, "complete floor recorded");
    CheckKey(state, 0, 5); CheckKey(state, 1, 5); CheckKey(state, 2, 4);
    Unchanged(state, Complete(3), Ctx, Result::Stale);
    Unchanged(state, Delta(3, 7), Ctx, Result::Stale);
    Unchanged(state, Complete(4), Ctx, Result::Stale); // A/B stale, C equal.
    Check(state.Apply(Complete(5), Ctx) == Result::Applied, "new complete updates C and floor");
    Check(state.CompleteVersion() == 5, "higher complete floor");
    for (unsigned i = 0; i < 3; ++i) CheckKey(state, i, 5);
    Unchanged(state, Complete(5), Ctx, Result::Unchanged);
    auto countdown = Complete(5); countdown.periodEndsInMs = 1;
    Unchanged(state, countdown, Ctx, Result::Unchanged); // Same row/version may have a fresher countdown.
    auto rearranged = Complete(5); std::swap(rearranged.rows[0], rearranged.rows[2]);
    Unchanged(state, rearranged, Ctx, Result::Unchanged);
    Check(state.Apply(Delta(6, 1), Ctx) == Result::Applied, "new A push");
    Unchanged(state, Complete(5), Ctx, Result::Stale);
    CheckKey(state, 0, 6); CheckKey(state, 1, 5);
    Check(state.Apply(Complete(7), Ctx) == Result::Applied, "newer complete catches up all keys");
    for (unsigned i = 0; i < 3; ++i) CheckKey(state, i, 7);
}
void TestTransactionalFailures()
{
    State state;
    Check(state.Bind(Ctx, Catalog()) == BindResult::Bound, "failure fixture bound");
    Check(state.Apply(Delta(5, 2), Ctx) == Result::Applied, "B version5 seeded");
    // First A row would be newly applied, but later B conflicts at the same V.
    auto conflict = Delta(5, 3); conflict.rows[1].entriesLeft = 255;
    Unchanged(state, conflict, Ctx, Result::InvariantConflict);
    CheckKey(state, 0, 0); CheckKey(state, 1, 5);
    conflict = Complete(5); conflict.rows[1].boundSeq += 1;
    Unchanged(state, conflict, Ctx, Result::InvariantConflict);
    Check(state.CompleteVersion() == 0, "conflicting complete does not raise floor");
    auto bad = Delta(6, 3); bad.rows[1] = bad.rows[0];
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Delta(6, 3); bad.rows[1].templateMap = 999;
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Complete(6); bad.count = 2;
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Complete(6); bad.rows[2].templateMap = 999;
    Unchanged(state, bad, Ctx, Result::Malformed);
    // Incomplete old Complete must still be invalid, not silently accepted stale.
    bad = Complete(1); bad.count = 1;
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Delta(6, 3); bad.count = 17;
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Delta(6, 3); bad.rows[1].difficulty = 4;
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Delta(6, 3); bad.snapshotVersion = 0;
    Unchanged(state, bad, Ctx, Result::Malformed);
    bad = Delta(6, 3); bad.rows[1].boundSeq = 0x80000000;
    Unchanged(state, bad, Ctx, Result::Malformed);

    w::Message error{};
    error.kind = w::Kind::QueryReply; error.requestId = 9; error.status = 0x101;
    Unchanged(state, error, Ctx, Result::ErrorReply);
    error.complete = true;
    Unchanged(state, error, Ctx, Result::Malformed);
    error.snapshotVersion = 6;
    Unchanged(state, error, Ctx, Result::Malformed);
    auto wrong = Ctx; ++wrong.worldRef;
    Unchanged(state, Delta(6, 7), wrong, Result::WrongLifecycle);
    wrong = Ctx; ++wrong.viewerRef;
    Unchanged(state, Complete(6), wrong, Result::WrongLifecycle);
    wrong = Ctx; ++wrong.worldEpisode;
    Unchanged(state, Complete(6), wrong, Result::WrongLifecycle);
    wrong = Ctx; ++wrong.socketGeneration;
    Unchanged(state, Complete(6), wrong, Result::WrongLifecycle);
    CheckKey(state, 0, 0); CheckKey(state, 1, 5); CheckKey(state, 2, 0);
}
void TestLifecycle()
{
    State state;
    Unchanged(state, Complete(1), Ctx, Result::WrongLifecycle);
    const auto catalog = Catalog();
    Check(state.Bind(Ctx, catalog) == BindResult::Bound, "first lifecycle");
    Check(state.Apply(Complete(10), Ctx) == Result::Applied, "cache/floor initialized");
    const auto before = state;
    Check(state.Bind(Ctx, catalog) == BindResult::Unchanged && Same(state, before), "same active lifecycle idempotent");
    auto reordered = catalog; std::swap(reordered.keys[0], reordered.keys[2]);
    Check(state.Bind(Ctx, reordered) == BindResult::Unchanged && Same(state, before), "catalog order is not identity");
    auto different = catalog; different.keys[0].templateMap = 999;
    Check(state.Bind(Ctx, different) == BindResult::ContextMismatch && Same(state, before),
          "same lifecycle catalog change rejected unchanged");
    auto wrong = Ctx; wrong.worldRef = 9;
    Check(state.Bind(wrong, catalog) == BindResult::ContextMismatch && Same(state, before), "same token new world rejected");
    wrong = Ctx; wrong.viewerRef = 9;
    Check(state.Bind(wrong, catalog) == BindResult::ContextMismatch && Same(state, before), "same token new viewer rejected");
    for (unsigned field = 0; field < 4; ++field) {
        wrong = Ctx;
        if (field == 0) wrong.socketGeneration = 0;
        if (field == 1) wrong.worldEpisode = 0;
        if (field == 2) wrong.worldRef = 0;
        if (field == 3) wrong.viewerRef = 0;
        Check(state.Bind(wrong, catalog) == BindResult::InvalidContext && Same(state, before), "invalid zero context unchanged");
    }
    wrong = Ctx; wrong.viewerRef = 0x8000000000000000ULL;
    Check(state.Bind(wrong, catalog) == BindResult::InvalidContext && Same(state, before), "63-bit viewer bound");
    auto invalid = catalog; invalid.count = 17;
    Check(state.Bind(Ctx, invalid) == BindResult::InvalidCatalog && Same(state, before), "catalog maximum");
    invalid = catalog; invalid.keys[1] = invalid.keys[0];
    Check(state.Bind(Ctx, invalid) == BindResult::InvalidCatalog && Same(state, before), "duplicate catalog");
    invalid = catalog; invalid.keys[1].templateMap = 0;
    Check(state.Bind(Ctx, invalid) == BindResult::InvalidCatalog && Same(state, before), "zero map catalog");
    invalid = catalog; invalid.keys[1].difficulty = 4;
    Check(state.Bind(Ctx, invalid) == BindResult::InvalidCatalog && Same(state, before), "invalid catalog difficulty");
    auto next = Ctx; next.worldEpisode = 2; next.viewerRef = 0x7fffffffffffffffULL;
    Check(state.Bind(next, catalog) == BindResult::Bound && state.CompleteVersion() == 0,
          "new episode clears merge floor");
    for (unsigned i = 0; i < 3; ++i) CheckKey(state, i, 0);
    Check(state.Apply(Complete(1), next) == Result::Applied, "new episode accepts lower version");
    Unchanged(state, Complete(11), Ctx, Result::WrongLifecycle);
    auto active = state;
    Check(state.Bind(Ctx, catalog) == BindResult::RetiredContext && Same(state, active), "older episode cannot rebind");
    state.Retire();
    Check(!state.Bound() && !state.CatalogSize() && !state.CompleteVersion() && !state.At(0) && !state.Find({100, 0}),
          "retirement clears exposed rows");
    auto retired = state;
    state.Retire();
    Check(Same(state, retired), "repeated retirement retains lifecycle floor");
    Check(state.Bind(next, catalog) == BindResult::RetiredContext && Same(state, retired), "retired exact lifecycle rejected");
    next.worldRef = 99;
    Check(state.Bind(next, catalog) == BindResult::RetiredContext && Same(state, retired), "retired token cannot be renamed");
    Unchanged(state, Complete(2), retired.Binding(), Result::WrongLifecycle);
    next.socketGeneration = 2; next.worldEpisode = 1;
    Check(state.Bind(next, Catalog(1)) == BindResult::Bound, "higher socket resets episode/catalog");
    active = state;
    wrong = Ctx; wrong.worldEpisode = UINT64_MAX;
    Check(state.Bind(wrong, catalog) == BindResult::RetiredContext && Same(state, active), "older socket cannot win with larger episode");
    next.socketGeneration = UINT64_MAX; next.worldEpisode = UINT64_MAX;
    Check(state.Bind(next, catalog) == BindResult::Bound, "lifecycle maximum accepted");
    state.Retire();
    retired = state;
    Check(state.Bind(Ctx, catalog) == BindResult::RetiredContext && Same(state, retired), "lifecycle never wraps");
}
void TestBounds()
{
    State state;
    Check(state.Bind(Ctx, Catalog(16)) == BindResult::Bound, "16-key bound");
    w::Message complete{};
    complete.kind = w::Kind::QueryReply; complete.requestId = UINT32_MAX; complete.complete = true;
    complete.snapshotVersion = UINT32_MAX; complete.count = 16;
    for (unsigned i = 0; i < 16; ++i)
        complete.rows[i] = {100+i, static_cast<std::uint8_t>(i%4), 255, 0x7fffffff};
    Check(state.Apply(complete, Ctx) == Result::Applied && state.CompleteVersion() == UINT32_MAX, "max version/full catalog");
    for (unsigned i = 0; i < 16; ++i) {
        const auto* entry = state.At(i);
        Check(entry && entry->known && entry->version == UINT32_MAX && entry->entriesLeft == 255 &&
              entry->boundSeq == 0x7fffffff, "maximum fields retained");
    }
    Unchanged(state, complete, Ctx, Result::Unchanged);
    complete.snapshotVersion = 1;
    Unchanged(state, complete, Ctx, Result::Stale);
    State empty;
    Check(empty.Bind(Ctx, Catalog(0)) == BindResult::Bound, "empty catalog valid");
    complete.count = 0; complete.snapshotVersion = 1;
    Check(empty.Apply(complete, Ctx) == Result::Applied && empty.CompleteVersion() == 1, "empty Complete establishes floor");
    Unchanged(empty, complete, Ctx, Result::Unchanged);
    complete.complete = false; complete.kind = w::Kind::Push; complete.requestId = 0;
    Unchanged(empty, complete, Ctx, Result::Unchanged);
    complete.count = 1; complete.rows[0] = {100,0,255,0};
    Unchanged(empty, complete, Ctx, Result::Malformed);
}
void TestIndependentSequences()
{
    // Every ordered triple (including repeats) of coherent version1..3 packets
    // over each nonempty subset of three fixed keys. Full subsets alternate
    // Complete and filtered to test both floors and retained newer push rows.
    std::array<w::Message, 21> packets{};
    unsigned index = 0;
    for (unsigned version = 1; version <= 3; ++version)
        for (unsigned mask = 1; mask <= 7; ++mask) {
            packets[index] = mask == 7 && version != 2 ? Complete(version) : Delta(version, mask);
            ++index;
        }
    for (const auto& a : packets) for (const auto& b : packets) for (const auto& c : packets) {
        State state;
        Check(state.Bind(Ctx, Catalog()) == BindResult::Bound, "sequence context");
        std::array<std::uint32_t, 3> received{};
        std::uint32_t completeFloor = 0;
        for (const auto* packet : {&a, &b, &c}) {
            const auto result = state.Apply(*packet, Ctx);
            Check(result == Result::Applied || result == Result::Unchanged || result == Result::Stale,
                  "coherent sequence never rejected");
            // Independent oracle: greatest version among all received packets
            // containing each key; Complete is valid only for all fixed keys.
            for (unsigned i = 0; i < packet->count; ++i) {
                auto& version = received[packet->rows[i].templateMap - 100];
                if (packet->snapshotVersion > version) version = packet->snapshotVersion;
            }
            if (packet->complete && packet->snapshotVersion > completeFloor) completeFloor = packet->snapshotVersion;
            Check(state.CompleteVersion() == completeFloor, "independent complete floor");
            for (unsigned i = 0; i < 3; ++i) CheckKey(state, i, received[i]);
        }
    }
}
} // namespace

int main()
{
    TestMerging();
    TestTransactionalFailures();
    TestLifecycle();
    TestBounds();
    TestIndependentSequences();
    std::printf("client_dungeon_lockout_state_tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
