#pragma once
// Motion v1 server core (owner: Claude). Pure, network-free helpers: per-session input queue, server tick/clock,
// 1/64-unit quantization, per-observer multipart WorldSnapshot builder and reply builders. Wiring into GameServer
// happens elsewhere. Every built packet is checked against Shared/MotionRules (authoritative, owned by Codex).
#include "../../Shared/Protocol.h"
#include "../../Shared/MotionRules.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mmo::motion {

inline constexpr uint16_t ProtocolVersion = 1;
inline constexpr size_t MaxQueuedInputs = 8;
// Backlog drain: GameServer applies up to this many queued inputs in one tick while more than one is queued. Extra
// inputs earn no movement credit (same server time), so this cuts latency without allowing faster movement.
inline constexpr size_t MaxCatchUpPerTick = 3;
inline constexpr uint32_t KeyframeInterval = 30;
inline constexpr int32_t QuantScale = 64;
inline constexpr size_t MaxSnapshotEntities = size_t(MotionRules::MaxParts) * MotionRules::MaxEntitiesPerPart; // 12800

// ---- Session input queue -------------------------------------------------------------------------------------
enum class PushResult { Queued, QueuedDroppedOldest, Stale, Invalid, Disabled };

struct PoppedInput { C2S_MoveInput input; uint32_t ackSeq; };

// Queue-full policy: DROP THE OLDEST queued input. Each MoveInput carries an absolute position, so the newest one
// supersedes older ones; refusing the newest would make the server lag further behind the client.
class MotionSession {
public:
    bool Enable(uint16_t version);              // true only for a supported version (1)
    void Disable();
    bool Enabled() const { return enabled_; }
    uint16_t Version() const { return version_; }
    uint32_t LastSeq() const { return lastSeq_; } // last applied (acked) seq
    size_t Queued() const { return queue_.size(); }
    // Rejects seq <= lastSeq or <= last queued seq, and packets failing MotionRules::Valid.
    PushResult Push(const C2S_MoveInput& input);
    // At most one input per tick: returns it and its ack seq (which becomes lastSeq).
    std::optional<PoppedInput> PopForTick();
    // Respawn/teleport: drops every queued input without applying it. The seq stays monotonic: the dropped seqs count
    // as consumed (lastSeq = the highest dropped one), so a retransmit of them is Stale; the next seq is accepted.
    size_t DropQueued();
private:
    uint16_t version_ = 0;
    bool enabled_ = false;
    uint32_t lastSeq_ = 0;
    std::deque<C2S_MoveInput> queue_;
};

// ---- Tick and clock ------------------------------------------------------------------------------------------
using ServerTick = uint32_t; // wraps after 2^32 ticks; compare with TickDiff
struct TickCounter {
    ServerTick tick = 0;
    ServerTick Advance() { return ++tick; }
};
inline int32_t TickDiff(ServerTick later, ServerTick earlier) { return int32_t(uint32_t(later - earlier)); }

// serverTimeMs = ms since server clock start, truncated to u32 (wraps every ~49.7 days; use ElapsedMs to compare).
struct ServerClock {
    uint64_t startMs = 0;
    explicit ServerClock(uint64_t nowMs = 0) : startMs(nowMs) {}
    uint32_t TimeMs(uint64_t nowMs) const { return uint32_t(nowMs - startMs); }
};
inline uint32_t ElapsedMs(uint32_t laterMs, uint32_t earlierMs) { return laterMs - earlierMs; } // modulo 2^32

// ---- Quantization --------------------------------------------------------------------------------------------
// Round-half-away-from-zero of value*64 in double precision. Fails for non-finite or out-of-MotionRules bounds.
bool Quantize(float value, int32_t& out);
bool QuantizePosition(float x, float y, int32_t& qx, int32_t& qy);
inline float Dequantize(int32_t q) { return float(double(q) / QuantScale); }

// ---- Snapshot builder ----------------------------------------------------------------------------------------
struct AoiEntity { uint32_t id; uint8_t kind; float x, y; uint8_t direction, state; };

inline bool IsKeyframeTick(ServerTick tick, uint32_t observerId) // staggered by observer id
{ return (tick + observerId) % KeyframeInterval == 0; }

// Snapshot interval N (1..MaxSnapshotInterval; --motion-snapshot-interval): an observer gets a WorldSnapshot only on
// its send ticks, phased per observer ((tick + observerId) % N == 0) so each tick builds ~1/N of the observers' snapshots
// (CPU and bytes spread evenly instead of a burst every N ticks). The keyframe stagger counts in snapshot slots:
// one keyframe every max(1, KeyframeInterval / N) slots (~1 s), staggered by observer id. N == 1 is exactly the
// per-tick behaviour (IsKeyframeTick). Deltas accumulate across skipped ticks because the builder diffs against the
// observer's last-SENT state, not the previous tick.
inline constexpr uint32_t MaxSnapshotInterval = 4;
inline bool IsSnapshotTick(ServerTick tick, uint32_t observerId, uint32_t interval)
{ return interval <= 1 || (tick + observerId) % interval == 0; }
inline bool IsKeyframeSlot(ServerTick tick, uint32_t observerId, uint32_t interval)
{
    if (interval <= 1) return IsKeyframeTick(tick, observerId);
    const uint32_t slots = KeyframeInterval / interval > 0 ? KeyframeInterval / interval : 1;
    const uint32_t slot = uint32_t(tick + observerId) / interval;  // valid on send ticks only
    return (slot + observerId) % slots == 0;
}

enum class SnapshotError { None, TooManyEntities, InvalidEntity, DuplicateEntity, ValidatorRejected };
const char* ToString(SnapshotError e);

struct SnapshotResult {
    SnapshotError error = SnapshotError::None;
    bool keyframe = false;
    size_t entityCount = 0;
    std::vector<std::vector<char>> parts; // body bytes (S2C_WorldSnapshot + entities), no PacketHeader
    bool ok() const { return error == SnapshotError::None; }
};

// ---- Shared encoding (R-04 H3) ---------------------------------------------------------------------------------
// One part of a snapshot served from a SharedFrame: the header is per observer, the entity bytes are the frame's
// shared bytes (at most two runs: the run before and the run after the observer's own entity). Pointers stay valid
// until the next SnapshotBuilder::PrepareShared on the same frame. Bytes on the wire = header, then a[0..an), b[0..bn).
struct SharedPart { S2C_WorldSnapshot header; const char* a; size_t an; const char* b; size_t bn; };

class SnapshotBuilder;
// Per-tick, per-view-group encoding cache. A view group is a set of observers whose snapshot entity list is the same
// list `ents` minus each observer's own entity (selfKey). The frame encodes every entity once (keyframes) and, per
// distinct last-sent base state, the delta once; observers then only get a header and pointers into those bytes.
class SharedFrame {
public:
    bool ok() const { return ok_; }
    size_t Count() const { return cur_ ? cur_->size() : 0; }
private:
    friend class SnapshotBuilder;
    struct SlotV { uint64_t key; MotionEntity e; };
    using State = std::vector<SlotV>;
    struct Run { std::vector<char> bytes; std::vector<uint64_t> keys; };
    struct Delta { std::shared_ptr<const State> base; Run run; };
    ServerTick tick_ = 0;
    bool ok_ = false;
    std::shared_ptr<const State> cur_;  // the group's full state this tick (shared, refcounted, by every served observer)
    Run all_;                            // every entity, encoded once (keyframes)
    std::vector<Delta> deltas_;          // lazily computed, one per distinct base
};

class SnapshotBuilder {
public:
    // Builds this tick's parts for one observer. keyframe=true sends all; otherwise only changed/new entities.
    // The first build for an observer is forced to a keyframe. An empty delta yields zero parts; an empty keyframe
    // yields exactly one part with count 0 (partIndex 0, partCount 1, keyframe flag).
    // On any error nothing is emitted and the observer's last-sent state is left untouched.
    // Entities absent from `aoi` are removed from last-sent (the AOI leave packet covers them).
    SnapshotResult Build(uint32_t observerId, ServerTick tick, const std::vector<AoiEntity>& aoi, bool keyframe)
    { SnapshotResult r; BuildInto(observerId, tick, aoi.data(), aoi.size(), keyframe, r); return r; }
    // Same output as Build, written into `r`, reusing r.parts' buffers (no steady-state allocation). Returns r.ok().
    bool BuildInto(uint32_t observerId, ServerTick tick, const AoiEntity* aoi, size_t count, bool keyframe,
                   SnapshotResult& r);
    // Quantize + validate once (e.g. once per entity per tick, shared by every observer). Deterministic, so building
    // from prepared entities is byte-identical to building from the AoiEntity values they were prepared from.
    struct Prepared { MotionEntity q; uint64_t key; bool valid; };
    static Prepared Prepare(const AoiEntity& a);
    bool BuildPreparedInto(uint32_t observerId, ServerTick tick, const Prepared* aoi, size_t count, bool keyframe,
                           SnapshotResult& r);
    // Convenience: keyframe decided by IsKeyframeTick (or first build).
    SnapshotResult BuildAuto(uint32_t observerId, ServerTick tick, const std::vector<AoiEntity>& aoi)
    { return Build(observerId, tick, aoi, IsKeyframeTick(tick, observerId)); }
    // Shared encoding (R-04 H3). PrepareShared validates and encodes `ents` (the group's full list, key-sorted,
    // observers' own entities included) once for this tick; returns frame.ok(). An invalid, unsorted, duplicated or
    // oversized list yields !ok() and every observer must use BuildPreparedInto (which reports the exact error).
    static bool PrepareShared(SharedFrame& frame, ServerTick tick, const Prepared* ents, size_t count);
    // Serves one observer from the frame: `out` gets exactly the parts BuildPreparedInto(observerId, tick,
    // ents-minus-selfKey, keyframe) would produce (same bytes, same last-sent commit), as SharedParts. Returns false
    // (nothing emitted, state untouched) when the frame cannot serve it; the caller then falls back to
    // BuildPreparedInto with the observer's own list. Precondition (caller-verified): the observer's list equals the
    // frame's list minus selfKey.
    bool BuildFromShared(uint32_t observerId, uint64_t selfKey, SharedFrame& frame, bool keyframe,
                         std::vector<SharedPart>& out);
    static uint64_t KeyOf(uint8_t kind, uint32_t id) { return (uint64_t(kind) << 32) | id; }
    void ForgetObserver(uint32_t observerId) { lastSent_.erase(observerId); }
    size_t LastSentCount(uint32_t observerId) const;
    bool HasObserver(uint32_t observerId) const { return lastSent_.count(observerId) != 0; }
private:
    // Last-sent state per observer: flat vector sorted by (kind,id) key (unique). Diffed by a linear merge.
    using Slot = SharedFrame::SlotV;
    struct Item { uint64_t key; uint32_t idx; };
    // Last-sent state: either owned slots, or (after a shared build) a refcounted frame state minus `excluded`
    // (the observer's own key). Materialize() turns the shared form into owned slots before a per-observer diff.
    struct Last {
        std::vector<Slot> own;
        std::shared_ptr<const SharedFrame::State> shared;
        uint64_t excluded = 0;
        std::vector<Slot>& Materialize();
    };
    std::unordered_map<uint32_t, Last> lastSent_;
    // Scratch reused across builds (single-threaded owner).
    std::vector<Prepared> prep_;
    std::vector<Item> items_;
    std::vector<uint8_t> changed_;
    std::vector<Slot> next_;
    std::vector<char> spare_; // part buffer recycled between results
};

// ---- Reply builders (zero-initialized; return false if the result would fail MotionRules) ---------------------
enum class ActionResultCode : uint8_t { Ok = 0, Cooldown = 1, Range = 2, Mp = 3, Target = 4, Dead = 5, Unknown = 6 };
enum : uint8_t { SelfAckClamped = 1, SelfAckRejected = 2 };
enum : uint8_t { CombatCritical = 1, CombatSkill = 2 };

bool BuildMotionReady(ServerTick tick, uint32_t serverTimeMs, uint16_t tickHz, S2C_MotionReady& out);
bool BuildSelfAck(uint32_t ackSeq, ServerTick tick, float x, float y, uint8_t flags, S2C_SelfAck& out);
bool BuildActionResult(uint32_t castSeq, ActionResultCode result, ServerTick tick, uint32_t cooldownRemainMs,
                       S2C_ActionResult& out); // cooldown clamped to 65535
bool BuildCombatEvent(ServerTick tick, uint32_t attackerId, uint32_t targetId, int32_t damage, uint8_t flags,
                      int32_t targetHp, S2C_CombatEvent& out); // negative hp clamped to 0
S2C_TimeSync BuildTimeSync(uint32_t clientTimeMs, ServerTick tick, uint32_t serverTimeMs);

} // namespace mmo::motion
