// Dungeon instance core model (owner: Claude). Lane dungeon-model 2026-12-29. PURE + UNWIRED: no GameServer,
// no persistence, no wire. Spec: docs/design/dungeon-instances.md r2 (user-approved; Q1..Q8 recommended answers
// approved per next-features-decisions-20261228.md D-Q1..Q8).
//
// What this models (one Registry-side view of all instances of one world):
//   §2.1  instance_seq: monotonic, 1..2^31-1, never reused, exhaustion -> InstanceExhausted. Static maps = 0.
//   §3.2  create: leader only (party) / creator (solo); one active instance per (partyId, generation), partyId>0;
//         Allocating -> Open only via MarkReady before the 10 s deadline; deadline -> Failed (single winner).
//   §4.1  events: clear (boss kill), reset (leader + empty), idle (empty 5 min), hard cap (2 h) -> Closing.
//   §4.2  atomic admission: ticket destination == instance, state Open, party membership (bound party) or creator
//         (solo), capacity <= 7, lockout/daily quota; ledger UNIQUE(ticket_id, attempt) -> replay returns the
//         original result without charging again or adding occupancy.
//   §4.3  "empty" = online 0 AND no pending admission AND no offline member inside the 5 min grace AND no in-flight
//         return. Closing -> Destroyed only once nobody is inside and no return is in flight.
//   §5    disconnect keeps the member inside (5 min grace, R-39); left/kicked from party while inside -> return
//         after 60 s (Q3).
//   §6    lockout, two layers (Q1): bound to instance_seq after boss kill until Destroyed + daily entries (Q2:
//         Normal unlimited, Hard 3, Hell 1, BossRush 1). Final check + charge inside admission.
//   §7.2  monsters do not respawn: spawn table hook only (ISpawnTable), interface only.
//   §9    capacity: concurrent instances <= pool cap (fixed array), per-account creation 5 per 10 min.
//   §14 Q7 only Normal enabled by default (Config::enabledDifficultyMask).
//
// Every container is fixed-size (std::array + count); every full container is an explicit refusal, never growth.
// Clock is injected; nothing reads wall time. Same call sequence -> same ids and results (deterministic).
#pragma once

#include <array>
#include <cstdint>
#include <functional>

namespace mmo::world::dungeon {

using Ms = std::int64_t;  // DB-clock milliseconds (now_db_ms in the spec)

enum class Difficulty : std::uint8_t { Normal = 0, Hard = 1, Hell = 2, BossRush = 3 };
constexpr int kDifficultyCount = 4;

enum class State : std::uint8_t { Allocating, Open, Closing, Destroyed, Failed };
enum class CloseReason : std::uint8_t { None, Reset, Idle, Lifetime, Failed };

enum class Status : std::uint16_t {
    Ok = 0,
    InstanceExhausted,    // §2.1 instance_seq would pass 2^31-1
    InstanceBusy,         // §9 pool / table full
    NotLeader,            // §3.2 / §5 only the leader creates (party)
    PartyHasInstance,     // §3.2 3d one active instance per (partyId, generation)
    RateLimited,          // §9 per-account creation 5 / 10 min
    DifficultyDisabled,   // §14 Q7
    NoSuchInstance,
    WrongState,           // §4.2 step 2 / §4.3 fence
    StaleAssignment,      // §3.2 step 6 assignment_gen mismatch
    DeadlinePassed,       // §3.2 step 6 late Ready
    WrongDestination,     // §4.2 step 1
    NotMember,            // §4.2 step 5
    Full,                 // §4.2 step 6 capacity
    LockedToOtherInstance,// §6 bound instance_seq
    DailyLimit,           // §6 / Q2
    NotEmpty,             // §4.1 reset requires empty
    AlreadyInside,
    NotInside,
    TableFull,            // a fixed container is full (explicit refusal)
};

struct Limits {
    static constexpr int kMaxInstances = 32;         // §9 pool cap (min(worker pool, Σ slot K)) - fixed array size
    static constexpr int kMaxMembers = 7;            // §4.2 step 6
    static constexpr int kMaxTickets = 16;           // pending admissions per instance
    static constexpr int kMaxLedger = 64;            // admission ledger rows per instance
    static constexpr int kMaxLockouts = 256;         // (character, template, difficulty) rows
    static constexpr int kMaxCreateLog = 128;        // per-account create log rows
    static constexpr int kCreatePerWindow = 5;       // §9 5 per 10 min
    static constexpr std::uint32_t kMaxSeq = 0x7FFFFFFFu;  // §2.1 2^31-1
};

struct Config {
    Ms allocDeadlineMs = 10'000;        // §4.1 create deadline 10 s
    Ms idleCloseMs = 5 * 60'000;        // §4.1 idle 5 min
    Ms lifetimeMs = 2 * 60 * 60'000;    // §4.1 hard cap 2 h (measured from Open)
    Ms offlineGraceMs = 5 * 60'000;     // §5 / R-39 5 min
    Ms partyLeaveReturnMs = 60'000;     // §5 / Q3 60 s
    Ms ticketTtlMs = 30'000;            // transfer ticket 30 s (GameStore.h:139)
    Ms createWindowMs = 10 * 60'000;    // §9 10 min
    Ms lockoutPeriodMs = 24 * 60 * 60'000;  // §6 daily; period_start = now - now % period
    std::uint8_t enabledDifficultyMask = 1u << 0;  // §14 Q7: Normal only
    // §14 Q2: 0 = unlimited.
    std::array<std::uint8_t, kDifficultyCount> dailyEntries{0, 3, 1, 1};
    int poolCap = Limits::kMaxInstances;  // ≤ kMaxInstances
};

// §7.2 per-instance monster/spawn table hook. Interface only; no implementation in this lane.
struct SpawnEntry { std::uint32_t monsterTemplate; std::int32_t x, y; std::uint32_t count; bool isBoss; };
class ISpawnTable {
public:
    virtual ~ISpawnTable() = default;
    // Fills at most `cap` entries; returns the number written. Spawns never respawn (respawn=off).
    virtual int SpawnsFor(std::uint32_t templateMap, Difficulty d, SpawnEntry* out, int cap) const = 0;
};

// §4.2 step 5: membership comes from the party authority (same DB), never from a caller list.
class IPartyView {
public:
    virtual ~IPartyView() = default;
    virtual bool IsMember(std::uint64_t partyId, std::uint64_t generation, std::uint64_t characterId) const = 0;
    virtual bool IsLeader(std::uint64_t partyId, std::uint64_t generation, std::uint64_t characterId) const = 0;
};

struct CreateRequest {
    std::uint64_t accountId = 0;
    std::uint64_t leaderCharacterId = 0;
    std::uint64_t partyId = 0;          // 0 = solo
    std::uint64_t partyGeneration = 0;
    std::uint32_t templateMap = 0;
    Difficulty difficulty = Difficulty::Normal;
    std::uint32_t assignmentGen = 0;    // §3.2 3b CAS value given to the worker
};

struct CreateResult { Status status; std::uint32_t instanceSeq; };

class DungeonInstance {
public:
    struct Member {
        std::uint64_t characterId = 0;
        bool online = false;
        Ms offlineSince = 0;
        bool returning = false;        // §4.3 step 3 in-flight return
        Ms evictAt = 0;                // §5 left party -> return at evictAt (0 = none)
    };
    struct Ticket { std::uint64_t ticketId = 0; std::uint64_t characterId = 0; Ms expiresAt = 0; };
    struct LedgerRow { std::uint64_t ticketId = 0; std::uint32_t attempt = 0; std::uint64_t characterId = 0; Status result = Status::Ok; };

    std::uint32_t seq = 0;
    std::uint32_t templateMap = 0;
    Difficulty difficulty = Difficulty::Normal;
    std::uint64_t creatorId = 0;
    std::uint64_t partyId = 0;
    std::uint64_t partyGeneration = 0;
    std::uint32_t assignmentGen = 0;
    State state = State::Allocating;
    CloseReason closeReason = CloseReason::None;
    Ms createdAt = 0, allocDeadline = 0, openedAt = 0, clearedAt = 0;
    Ms lastOccupiedAt = 0;             // last ReturnCompleted (occupancy end)
    Ms emptySince = -1;                // -1 = not empty (or not Open)
    std::array<Member, Limits::kMaxMembers> members{};
    int memberCount = 0;
    std::array<Ticket, Limits::kMaxTickets> tickets{};
    int ticketCount = 0;
    std::array<LedgerRow, Limits::kMaxLedger> ledger{};
    int ledgerCount = 0;

    bool IsEmpty(Ms now, Ms graceMs) const;  // §4.3 definition
    int FindMember(std::uint64_t c) const;
};

class InstanceManager {
public:
    using Clock = std::function<Ms()>;
    // `nextSeq` is the persisted instance_counters value (first seq handed out). 1 on a fresh DB.
    InstanceManager(Clock clock, const IPartyView& party, Config cfg = {}, std::uint32_t nextSeq = 1);

    CreateResult Create(const CreateRequest& r);
    Status MarkReady(std::uint32_t seq, std::uint32_t assignmentGen);     // §3.2 step 6
    Status IssueTicket(std::uint32_t seq, std::uint64_t characterId, std::uint64_t ticketId);  // §3.2 step 7
    Status Enter(std::uint32_t seq, std::uint64_t ticketId, std::uint32_t attempt, std::uint64_t characterId);  // §4.2
    Status Leave(std::uint32_t seq, std::uint64_t characterId);           // C2S DungeonLeaveV1 -> return in flight
    Status ReturnCompleted(std::uint32_t seq, std::uint64_t characterId); // return ticket finalized at destination
    Status Disconnect(std::uint32_t seq, std::uint64_t characterId);
    Status Reconnect(std::uint32_t seq, std::uint64_t characterId);
    Status PartyMemberLeft(std::uint32_t seq, std::uint64_t characterId); // §5 left/kicked while inside
    Status BossKilled(std::uint32_t seq);                                  // §4.1 clear + §6 binding
    Status Reset(std::uint32_t seq, std::uint64_t requesterId);            // §4.1 leader + empty
    Status MarkClosed(std::uint32_t seq, std::uint32_t assignmentGen);     // §4.3 step 5 Closing -> Destroyed
    void Tick();                                                           // deadlines / timeouts

    const DungeonInstance* Find(std::uint32_t seq) const;
    int ActiveCount() const;
    std::uint32_t NextSeq() const { return nextSeq_; }
    // Lane dwire: the persisted instance_counters allocator handed out `seq` (DungeonCounterStore::AllocateSeq); the
    // next Create uses it. Monotonic only (never reuse): false + unchanged if seq < NextSeq() or seq is 0 / > kMaxSeq.
    bool AdoptNextSeq(std::uint32_t seq) {
        if (seq == 0 || seq > Limits::kMaxSeq || seq < nextSeq_) return false;
        nextSeq_ = seq;
        return true;
    }
    // §6 query: remaining entries (255 = unlimited) and bound instance (0 = none).
    std::uint8_t EntriesLeft(std::uint64_t c, std::uint32_t templateMap, Difficulty d) const;
    std::uint32_t BoundInstance(std::uint64_t c, std::uint32_t templateMap, Difficulty d) const;
    bool CheckInvariants() const;

private:
    friend struct InstanceManagerTestPeer;  // tests: byte snapshot of all model state
    struct Lockout {
        std::uint64_t characterId = 0; std::uint32_t templateMap = 0; Difficulty difficulty = Difficulty::Normal;
        Ms periodStart = 0; std::uint8_t entries = 0; std::uint32_t boundSeq = 0; bool used = false;
    };
    struct CreateLog { std::uint64_t accountId = 0; Ms at = 0; };

    DungeonInstance* Get(std::uint32_t seq);
    Lockout* FindLockout(std::uint64_t c, std::uint32_t t, Difficulty d);
    const Lockout* FindLockout(std::uint64_t c, std::uint32_t t, Difficulty d) const;
    Lockout* GetOrAddLockout(std::uint64_t c, std::uint32_t t, Difficulty d);
    Lockout* FindFreeLockoutSlot(Ms now);
    Ms PeriodStart(Ms now) const { return now - (now % cfg_.lockoutPeriodMs); }
    void BeginClosing(DungeonInstance& in, CloseReason why, Ms now);
    void RefreshEmpty(DungeonInstance& in, Ms now);
    void ClearBindings(std::uint32_t seq);
    void RemoveMember(DungeonInstance& in, int idx);

    Clock clock_;
    const IPartyView& party_;
    Config cfg_;
    std::uint32_t nextSeq_;
    std::array<DungeonInstance, Limits::kMaxInstances> slots_{};
    std::array<bool, Limits::kMaxInstances> used_{};
    std::array<Lockout, Limits::kMaxLockouts> lockouts_{};
    std::array<CreateLog, Limits::kMaxCreateLog> createLog_{};
    int createLogCount_ = 0;
};

}  // namespace mmo::world::dungeon
