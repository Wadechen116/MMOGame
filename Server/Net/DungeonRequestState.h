#pragma once
// Per (authenticated connection x world) dungeon request/delivery context.
// Pure state for docs/design/dungeon-wire.md rev4 (§6 requests, §4.6 1064, §4.7 1065).
// No IO, no GameServer, no clock: callers pass time in. Wire stays OFF; nothing here
// registers opcodes. Gating goes through an injected caps predicate matching
// GameServer::FeatureCapsAllows(sid, ClientFeatureCapabilities::DungeonV1).
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace DungeonReq {

inline constexpr std::uint32_t kDungeonV1Feature = 1u << 0; // == ClientFeatureCapabilities::DungeonV1
inline constexpr std::size_t kMaxInFlight = 8;              // §6.1
inline constexpr std::size_t kCacheSize = 8;                // §6.2
inline constexpr std::uint32_t kObserverGraceMs = 1000;     // §4.6.3
inline constexpr std::size_t kMaxObserversPerContext = 1;
inline constexpr std::size_t kMaxObserversPerInstance = 7;
// (A) Ended-subscription tombstones per context. A (connection, world, instanceSeq) delivery
// serial never resets (rev4 §4.6.1), so an ended/exhausted seq is remembered for the life of the
// Context. Bounded: when the store is full, ending one more subscription retires the whole
// Context (EndResult::ContextRetired) and the caller must close the connection / world context;
// a fresh Context (new connection or world) legitimately starts every serial at 1 again.
inline constexpr std::size_t kMaxEndedSubscriptions = 64;
// (B) Clock domain: every *Ms value handed to ObserverRegistry is the authoritative server
// monotonic clock in milliseconds, an int64 domain (0 .. INT64_MAX) carried in uint64.
// An observer expiry (allocDeadlineMs + kObserverGraceMs) must itself stay <= INT64_MAX, so
// the largest accepted deadline is kMaxAllocDeadlineMs; anything larger is refused
// (Register::InvalidDeadline) instead of wrapping and expiring early.
inline constexpr std::uint64_t kMaxClockMs = 0x7FFFFFFFFFFFFFFFull; // INT64_MAX
inline constexpr std::uint64_t kMaxAllocDeadlineMs = kMaxClockMs - kObserverGraceMs;

using CapsPredicate = std::function<bool(std::uint32_t sid, std::uint32_t feature)>;
using Bytes = std::vector<std::uint8_t>;

enum class Op : std::uint8_t { Enter = 1, Reset = 2, Leave = 3, Query = 4 };

// Outcome of an incoming C2S 56/57/58/64 request (after wire validation).
enum class Admit : std::uint8_t {
    NotAllowed, // gate failed: existing unknown-packet path, never send 1063-1065
    Retired,    // context retired: drop
    Malformed,  // requestId == 0: drop
    Exhausted,  // H == 0xFFFFFFFF: drop; client must reconnect
    Accepted,   // new id: H advanced, in-flight entry created; caller runs the model once
    ServerBusy, // 9th in-flight: reply ServerBusy (retryAfter 1000), H unchanged, not cached
    Replay,     // same id+body, terminal: resend `replay` byte-identically, no model call
    Coalesced,  // same id+body still in flight: no reply
    Reused,     // same id, different body: reply RequestIdReused, not cached
    StaleDrop,  // id <= H, not in cache: drop + count, no effect
};

struct AdmitResult {
    Admit admit = Admit::Malformed;
    Bytes replay; // only for Admit::Replay
};

enum class Completion : std::uint8_t { Stored, DroppedRetired, UnknownId, AlreadyTerminal };

// 1064 events (§4.6) and states.
enum class Event : std::uint8_t { Snapshot = 0, Entered, Cleared, MemberChanged, EvictScheduled, Returned, Expiring, Opened, ObserverExpired };
enum class InstState : std::uint8_t { Allocating = 0, Open, Closing, Destroyed, Failed };

// Ended: instanceSeq's subscription was ended (EndSubscription) or exhausted on this Context;
// it can never deliver again on this Context (no serial reset). SerialExhausted also tombstones.
enum class DeliveryStatus : std::uint8_t { Ok, Retired, StaleRevision, FirstNotFullState, SerialExhausted, Ended };
// EndSubscription result. Ended = tombstoned (idempotent: AlreadyEnded on repeat).
// ContextRetired = tombstone store full (kMaxEndedSubscriptions): Context retired, caller closes.
enum class EndResult : std::uint8_t { Ended, AlreadyEnded, ContextRetired, Retired };
struct Delivery {
    DeliveryStatus status = DeliveryStatus::Retired;
    std::uint32_t deliverySerial = 0; // valid when Ok
};

class Context {
public:
    Context(std::uint32_t sid, std::uint32_t worldId, CapsPredicate caps, bool wireEnabled);

    std::uint32_t Sid() const { return m_sid; }
    std::uint32_t WorldId() const { return m_world; }
    bool Allowed() const; // wire flag && caps(sid, DungeonV1); not cached (latch may soft-disable later)
    bool IsRetired() const { return m_retired; }
    std::uint32_t HighWater() const { return m_high; }
    std::size_t InFlight() const;
    std::size_t CacheEntries() const { return m_cache.size(); }

    // §6.1/§6.2. `body` is the full validated request body (used as the body identity).
    AdmitResult OnRequest(Op op, std::uint32_t requestId, const Bytes& body);
    // Terminal result bytes for an accepted id (1063 or 1065 QueryReply, Pending included).
    Completion Complete(std::uint32_t requestId, const Bytes& terminalBytes);

    // §4.6.1: next 1064 delivery for instanceSeq. Strictly increasing from 1; the first packet
    // of a subscription must be full state (Snapshot, or observer Opened/Failed/ObserverExpired).
    // Once a seq is Ended on this Context every later Deliver for it returns DeliveryStatus::Ended.
    Delivery Deliver(std::uint32_t instanceSeq, std::uint32_t sourceRevision, Event ev, InstState st);
    // Permanently ends delivery for instanceSeq on this Context (tombstone; never resumable).
    EndResult EndSubscription(std::uint32_t instanceSeq);
    bool IsEnded(std::uint32_t instanceSeq) const { return m_ended.count(instanceSeq) != 0; }
    std::size_t EndedCount() const { return m_ended.size(); }

    // Connection close / world change. Drops cache, in-flight, subscriptions. Irreversible.
    void Retire();
#ifdef DREQ_TEST_HOOKS
    // Test-only seam: force an existing subscription's last serial (e.g. 0xFFFFFFFF to reach
    // SerialExhausted). Returns false if instanceSeq has no live subscription.
    bool TestSetLastSerial(std::uint32_t instanceSeq, std::uint32_t serial)
    {
        auto it = m_subs.find(instanceSeq);
        if (it == m_subs.end()) return false;
        it->second.lastSerial = serial;
        return true;
    }
#endif

private:
    struct Entry {
        std::uint32_t id = 0;
        Op op = Op::Enter;
        Bytes body;
        bool terminal = false;
        Bytes result;
    };
    struct Sub {
        std::uint32_t lastSerial = 0;
        std::uint32_t lastRevision = 0;
    };
    Entry* Find_(std::uint32_t id);

    std::uint32_t m_sid;
    std::uint32_t m_world;
    CapsPredicate m_caps;
    bool m_wire;
    bool m_retired = false;
    std::uint32_t m_high = 0;
    std::deque<Entry> m_cache; // oldest first; in-flight entries are never evicted
    std::map<std::uint32_t, Sub> m_subs;
    std::set<std::uint32_t> m_ended; // tombstones, size <= kMaxEndedSubscriptions
    EndResult Tombstone_(std::uint32_t instanceSeq);
};

// §4.6.3 Pending observers. One registry per world, game-thread only. Context ids are opaque.
enum class ObserverOutcome : std::uint8_t { Opened, Failed, ObserverExpired };
enum class Register : std::uint8_t { Registered, BusyContext, BusyInstance, InvalidDeadline };
enum class RetireResult : std::uint8_t { NotRegistered, Enqueued, CloseConnection };

class ObserverRegistry {
public:
    // Enqueue the outcome 1064 to ctx's send queue; false = queue full / socket closed.
    using Enqueue = std::function<bool(std::uint64_t ctx, std::uint32_t seq, ObserverOutcome)>;

    // allocDeadlineMs: the instance allocation deadline (server monotonic ms, see kMaxClockMs);
    // observer expires at deadline + 1 s grace. deadline > kMaxAllocDeadlineMs -> InvalidDeadline.
    Register Add(std::uint64_t ctx, std::uint32_t seq, std::uint64_t allocDeadlineMs);
    // Single decision point: if still registered -> remove, then enqueue. Second call is a no-op.
    // Exactly-one guarantee: an observer yields exactly one outcome. Both OnInstanceTransition and
    // ExpireDue go through this function, which erases the registration BEFORE enqueueing, so
    // whichever runs first wins and the other finds NotRegistered. If the instance is already Open
    // when the timer fires, ExpireDue sends Opened (not ObserverExpired) via this same path, so the
    // later Open transition produces nothing. Game-thread only (no concurrent callers).
    // Host contract (rev4 §4.6.3): the Open/Failed transition MUST call OnInstanceTransition in
    // the same game-thread step that changes the instance state. The ExpireDue "already Open ->
    // Opened" branch only guards an abnormal residual entry; it does not license delaying Opened
    // until the timer fires.
    RetireResult RetireObserver(std::uint32_t seq, std::uint64_t ctx, ObserverOutcome outcome, const Enqueue& enq);
    // Instance transition Open/Failed: retire every observer of seq. Returns contexts to close.
    std::vector<std::uint64_t> OnInstanceTransition(std::uint32_t seq, ObserverOutcome outcome, const Enqueue& enq);
    // Timer: expire due observers. stateOf(seq) gives the current authoritative state:
    // Failed -> Failed, Open -> Opened, otherwise ObserverExpired. Returns contexts to close.
    std::vector<std::uint64_t> ExpireDue(std::uint64_t nowMs, const std::function<InstState(std::uint32_t)>& stateOf,
                                         const Enqueue& enq);
    // Context retirement: silently drop its observer (no outcome).
    void DropContext(std::uint64_t ctx);

    bool IsRegistered(std::uint64_t ctx, std::uint32_t seq) const;
    std::size_t CountForInstance(std::uint32_t seq) const;
    std::size_t Size() const { return m_byCtx.size(); }

private:
    struct Obs {
        std::uint32_t seq;
        std::uint64_t expireAt;
    };
    std::map<std::uint64_t, Obs> m_byCtx; // at most 1 per context
};

// §4.7 per-character lockout snapshotVersion, shared by push and query.
class LockoutVersion {
public:
    // Version stamped on every push and successful query reply. Starts at 1: the initial
    // table (no lockout changes yet) is version 1, so a non-error 1065 is always >= 1.
    std::uint32_t Current() const { return m_v; }
    // Each lockout change. nullopt on exhaustion (logged by caller; unreachable in practice).
    std::optional<std::uint32_t> Bump();

private:
    std::uint32_t m_v = 1;
};

// §4.7 client-side reference merge (oracle). Key = (templateMap, difficulty).
struct LockoutKey {
    std::uint32_t templateMap = 0;
    std::uint8_t difficulty = 0;
    bool operator<(const LockoutKey& o) const
    {
        return templateMap != o.templateMap ? templateMap < o.templateMap : difficulty < o.difficulty;
    }
    bool operator==(const LockoutKey& o) const { return templateMap == o.templateMap && difficulty == o.difficulty; }
};
struct LockoutRow {
    LockoutKey key;
    std::uint8_t entriesLeft = 0;
    std::uint32_t boundSeq = 0;
};
struct LockoutPacket {
    std::uint32_t version = 0;
    bool complete = false;
    std::vector<LockoutRow> rows;
};

class ClientLockoutMerge {
public:
    struct Cell {
        std::uint32_t keyVersion = 0;
        LockoutRow row;
    };
    // Returns false if the whole packet was discarded (duplicate key, or Complete V < completeVersion).
    bool Apply(const LockoutPacket& p);
    const std::map<LockoutKey, Cell>& Table() const { return m_table; }
    std::uint32_t CompleteVersion() const { return m_complete; }

private:
    std::map<LockoutKey, Cell> m_table;
    std::uint32_t m_complete = 0;
};

} // namespace DungeonReq
