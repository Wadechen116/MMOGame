#pragma once
// RegionStandby: hot standby of one region's authority (owner: Claude). Runs inside WorldService::Start (standby
// mode) BEFORE the WorldService worker exists, on the thread that will own the store.
//
// States: Registering -> Tailing -> Acquiring -> CatchUp -> Ready (returned to the caller; the caller then publishes
// the ready proof and becomes Serving, identical to a normal owner). Fault ends the process (exit code in Result).
//
// - Registering: the registration heartbeat must be healthy (registrationOk); never healthy -> Fault (exit 4).
// - Tailing: every pollMs reads the region head (IWorldReader::ReadRegionHead). When committedSeq advanced, the new
//   events are read (batches of 256) and must be contiguous (seq == cursor + 1) with a non-decreasing epoch; then a
//   LoadRegion snapshot is taken (also every snapshotEveryMs). The cursor only moves forward: a committed sequence
//   or epoch going back, or a gap, is corruption -> Fault (never skipped; the event sequence is lock-serialized so a
//   rolled-back transaction leaves no gap). Registration unhealthy -> Fault (exit 4).
// - Acquiring: when the head lease is expired by the DB clock (leaseExpiresDbMs <= dbNowMs) or has no owner, the
//   ONLY authority-taking call (hooks.acquire) runs. LeaseHeld / Io -> back to Tailing; NotOwner or any other refusal
//   -> Fault (exit 4).
// - CatchUp (under the new fence, NO writes): events to the end, contiguous, every epoch < the new epoch. The final
//   LoadRegion must show lease.epoch == fence epoch, owner == self (node + boot), committedSeq == last tailed seq ==
//   the acquired lease's committed sequence. Mismatch -> hooks.release (best effort) and Fault. The final LoadRegion
//   is the ONLY authoritative state (includes HP checkpoints, which do not advance the sequence).
// - Health / stop: registration health and stop are rechecked before and after every blocking read and acquire, in
//   every ReadForward batch and immediately before returning Ready. Health lost -> Fault (exit 4); stop -> Stopped.
//   If the lease is already held it is released (best effort) first: never Ready after either.
// - Tailing reads at most kMaxBatchesPerPoll batches per poll (the rest next poll; no acquire while behind the head).
//
// By type the standby holds only an IWorldReader: it cannot write, fence or publish anything.
#include "IWorldStore.h"

#include <cstdint>
#include <functional>
#include <string>

namespace mmo::core {

// Standby listener-bind gate, evaluated right after the ready proof returned Ok and before the player listener is
// bound (GameServer::PublishStandbyProof). All inputs are sampled at or before nowMs. Bind only when not stopping,
// the registration heartbeat is present, not failed and before its cutoff, and the authority snapshot is ready and
// still usable (nowMs < validUntilMs).
struct StandbyBindCheck {
    bool stop = false;
    bool registrationPresent = false;
    bool registrationFailed = false;
    uint64_t registrationDeadlineMs = 0;  // platform::NowMs() domain; 0 = already past
    bool authorityReady = false;
    uint64_t validUntilMs = 0;            // platform::NowMs() domain; 0 = never granted
    uint64_t nowMs = 0;
};
// nullptr = bind allowed; else the refusal reason (static text).
const char* StandbyBindRefusal(const StandbyBindCheck& c);

class RegionStandby {
public:
    enum class State { Registering, Tailing, Acquiring, CatchUp, Ready, Fault, Stopped };
    static const char* ToString(State s);

    struct Hooks {
        store::IWorldReader* reader = nullptr;
        store::RegionKey region;
        store::NodeIdentity self;
        // The only authority-taking call (WorldService: IWorldStore::Acquire with its TTL).
        std::function<store::WResult<store::Lease>()> acquire;
        // Best effort release of the lease acquired by `acquire` (after a failed catch-up).
        std::function<void(const store::Lease&)> release;
        std::function<bool()> registrationOk;   // empty = always healthy (standalone fixtures only)
        std::function<bool()> stopRequested;    // empty = never
        std::function<uint64_t()> nowMs;        // empty = mmo::platform::NowMs()
        std::function<void(uint32_t)> sleepMs;  // empty = std::this_thread::sleep_for
        uint32_t pollMs = 500;
        uint32_t snapshotEveryMs = 5000;
        uint32_t registeringWaitMs = 10000;     // Registering: give the heartbeat this long to report healthy
        bool verbose = true;                    // print state transitions (numeric info only)
    };

    struct Result {
        State state = State::Fault;             // Ready, Fault or Stopped
        int exitCode = 4;                       // 0 when Ready / Stopped
        std::string reason;                     // Fault reason (no secrets; numeric info)
        store::Lease lease;                     // Ready: the acquired lease (fence epoch)
        store::RegionSnapshot snapshot;         // Ready: the final authoritative LoadRegion
        uint64_t tailedThrough = 0;             // last contiguous event seq read
        // Timing (hooks.nowMs domain).
        uint64_t tailStartMs = 0;               // entered Tailing
        uint64_t expiryObservedMs = 0;          // first head read showing an expired / missing lease
        uint64_t acquiredMs = 0;                // acquire returned Ok
        uint64_t readyMs = 0;                   // catch-up + final load done
        uint64_t headReads = 0, eventsRead = 0, snapshots = 0, acquireAttempts = 0;
    };

    explicit RegionStandby(Hooks h);
    Result Run();

private:
    uint64_t Now() const;
    void Sleep(uint32_t ms) const;
    void Enter(State s);
    bool Fault(const char* why, int exitCode = 4);
    // events (cursor_, targetSeq]; epochBelow 0 = none; maxBatches 0 = unbounded (health/stop still checked per batch)
    bool ReadForward(uint64_t targetSeq, uint64_t epochBelow, uint32_t maxBatches);
    bool RegOk() const;
    bool StopNow() const;
    // Health / stop gate: false = state is Fault (health) or Stopped (stop), held lease released (best effort).
    bool Gate(const char* where);
    void ReleaseHeld();
    bool Snapshot();

    Hooks h_;
    State state_ = State::Registering;
    Result res_;
    uint64_t cursor_ = 0;          // last contiguous event seq
    uint64_t lastEpoch_ = 0;       // epoch of the last event read
    uint64_t lastHeadSeq_ = 0;     // last head committedSeq seen
    uint64_t lastHeadEpoch_ = 0;
    uint64_t lastSnapshotMs_ = 0;
    bool snapshotDue_ = true;
    bool leaseHeld_ = false;       // acquire returned Ok and the lease was not released yet
    store::Lease heldLease_;
};

} // namespace mmo::core
