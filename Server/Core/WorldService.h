#pragma once
// WorldService: owns the region's IWorldStore (SQLite or PostgreSQL) on a dedicated worker thread (owner: Claude).
// Same pattern as persist::PersistenceService: the game thread posts requests (never blocks on the DB) and drains
// replies once per loop.
//
// - Start() blocks (startup only): opens the store, Acquires the region lease (TTL cfg.ttlMs) and reads the region.
//   LeaseHeld -> no service (another process is the authoritative copy). A lease held by an EARLIER boot of this
//   same node (crash + restart) is waited for until it expires by the DB clock (bounded by TTL + 2 s).
// - World writes run strictly one at a time on the worker, so the expected committed sequence is exact: the worker
//   tracks it from Acquire, Renew, LoadRegion and every committed reply. After an Io (outcome unknown) the SAME
//   request (same RequestId, same expected sequence, same content) is retried up to cfg.ioRetries times, so a
//   commit whose reply was lost answers as a replay. If the outcome stays unknown the reply is Io and the next write
//   first resynchronizes the sequence (Renew returns it). A Conflict caused by a sequence mismatch is resynced and
//   retried once; any other Conflict is definitive.
// - The lease is renewed every cfg.renewMs on the worker. Renew NotOwner / StaleEpoch / ExpiredLease -> lost (final);
//   Renew Io -> retried every 500 ms. The lease is usable only while !lost and local now + cfg.marginMs < local
//   deadline, where the deadline is measured conservatively from the START of the successful Acquire/Renew call
//   plus the DB-granted remaining time. No write is sent without a usable lease (ExpiredLease without a DB call).
// - Bounded queue (cfg.maxQueue requests incl. undrained replies). Post* returns false when full.
// - Stop(release): completes every queued request, then (release && lease usable) releases the lease so a restart
//   or another node can take over immediately. The destructor calls Stop(false).
// - Ready proof (registered Map only, path A): PostReadyProof opens cfg.proofOpener on the worker (once) and publishes
//   the region ready proof for the current fence (Kind::Proof reply). After the first Ok the worker re-publishes after
//   every successful renew (a proof never outlives the lease and Renew does not extend it). A definitive refusal
//   (NotOwner / StaleEpoch) of such a re-publish sets ProofRefused(); other failures retry at the next renew.
// - Monster HP + position checkpoint (schema v8/v11): MarkMonsterHp only records the latest HP/position per monster (deduplicated, bounded
//   by cfg.hpMaxDirty); the worker writes the dirty set at most every cfg.hpFlushMs with
//   IWorldStore::CheckpointMonsterHp in batches of cfg.hpBatchMax, and once more on Stop (before the release) while
//   the lease is usable. Io is retried cfg.ioRetries times, then the entries go back to the dirty set (unless a newer
//   value arrived); other refusals are dropped (non-fatal); a lease loss latches LeaseLost() (existing fail-stop).
//   A checkpoint never affects the event sequence and never writes a dead / other-generation monster.
#include "IWorldStore.h"
#include "StoreFactory.h"  // IReadyProofPublisher
#include "WorldAuthority.h"  // WorldAuthoritySnapshot

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace mmo::core {

class WorldService {
public:
    struct Config {
        std::function<std::unique_ptr<store::IWorldStore>(std::string& error)> opener;  // called on the worker
        store::RegionKey region;
        store::NodeIdentity node;
        uint32_t ttlMs = 10000;
        uint32_t renewMs = 3000;
        uint32_t marginMs = 3000;
        size_t maxQueue = 4096;
        int ioRetries = 2;
        uint32_t ioRetryDelayMs = 50;
        std::function<std::unique_ptr<store::IReadyProofPublisher>(std::string& error)> proofOpener;  // registered only
        // Test hook (worker thread): runs after a successful proof publish stored the new proof deadline and
        // BEFORE proofActive is set (exercises snapshot ordering). Leave empty in production.
        std::function<void()> testHookProofDeadlineStored;
        // Test hook: local clock of the lease deadline / authority snapshot. Empty = mmo::platform::NowMs().
        std::function<uint64_t()> leaseClock;
        // Registered only (with proofOpener): registration heartbeat health in the leaseClock domain, any thread.
        // Empty while registered = unhealthy (never ready, validUntilMs 0).
        std::function<world::RegistrationHealth()> registrationHealth;
        uint32_t hpFlushMs = 1000;   // monster HP checkpoint interval (write cost bound)
        size_t hpBatchMax = 256;     // entries per CheckpointMonsterHp call (1..store::detail::kMaxHpBatch)
        size_t hpMaxDirty = 65536;   // distinct dirty monsters kept; further NEW monsters are dropped until a flush
        // Hot standby (RegionStandby.h): Start tails the region read-only (IWorldReader only) until the owner's lease
        // expires by the DB clock, acquires, catches up WITHOUT writes and returns the final authoritative snapshot.
        // Requires registrationHealth (registered mode). LeaseHeld is "keep tailing", never an error.
        bool standby = false;
        uint32_t standbyPollMs = 500;
        std::function<bool()> stopRequested;  // standby: abort tailing (Start returns error Io, standbyExitCode 0)
    };
    struct HpStats {
        uint64_t calls = 0;          // CheckpointMonsterHp calls (incl. retries)
        uint64_t rowsWritten = 0;    // rows the store reported updated
        uint64_t failures = 0;       // batches not written (refused, unusable lease, or Io after retries)
        uint64_t dropped = 0;        // marks dropped because hpMaxDirty was reached
    };

    struct Reply {
        enum class Kind { Append, Kill, Pickup, Load, Expire, Proof };
        Kind kind = Kind::Append;
        uint64_t tag = 0;               // caller's tag (e.g. monster wire id)
        store::RequestId request;
        store::WErr error = store::WErr::Ok;
        uint64_t seq = 0;               // Append / Expire: committed sequence
        store::KillOutcome kill;
        store::PickupOutcome pickup;
        store::RegionSnapshot snapshot; // Load
        // Schema17 party award (lane D2): Kind::Kill posted by PostKillParty. error Ok = Committed (party.lines) or
        // Replayed (kill.replayed = true, party.mustReload; party.historical is NEVER applied). A store Conflict /
        // FenceFailed / Unsupported status is final: error Conflict / the participant's refusal / InvalidInput.
        bool isParty = false;
        store::KillPartyOutcome party;
    };

    struct StartResult {
        std::unique_ptr<WorldService> service;  // null on failure
        store::WErr error = store::WErr::Ok;    // LeaseHeld: another live owner; Io: open/read failure
        std::string message;
        store::Lease lease;
        store::RegionSnapshot snapshot;         // region as read right after the lease was acquired
        // Standby only: process exit code on failure (4 fault / registration, 0 stopped), timing of the takeover.
        int standbyExitCode = 0;
        uint64_t standbyExpiryObservedMs = 0, standbyAcquiredMs = 0, standbyReadyMs = 0;  // platform::NowMs()
        uint64_t standbyTailedThrough = 0;
    };
    static StartResult Start(const Config& cfg);

    ~WorldService();
    WorldService(const WorldService&) = delete;
    WorldService& operator=(const WorldService&) = delete;

    bool PostAppend(uint64_t tag, const store::RequestId& r, std::vector<store::Event> events,
                    std::vector<store::EntityState> upserts);
    bool PostKill(uint64_t tag, store::KillRequest k);
    // Schema17 party award (lane D2): IWorldStore::CommitKillParty16 through the same queue, Io retries and sequence
    // resync as PostKill. Every transport retry reuses the SAME RequestId and content; a Conflict is final (never re-keyed).
    bool PostKillParty(uint64_t tag, store::KillPartyRequest k);
    bool PostPickup(uint64_t tag, store::PickupRequest p);
    bool PostLoad(uint64_t tag);
    // Ground item despawn (IWorldStore::ExpireGroundItems). The caller keeps the RequestId and the item list and
    // posts the SAME pair again after an Io reply (the store answers a committed one as a replay).
    bool PostExpire(uint64_t tag, const store::RequestId& r, std::vector<store::ItemKey> items);

    // replayedThrough: committed sequence the recovery replayed (the caller's restored state). Reply Kind::Proof.
    bool PostReadyProof(uint64_t registrationEpoch, uint64_t replayedThrough);

    // Any thread: the current HP (>= 1) of an alive monster life changed. Never blocks on the DB; written by the
    // worker at the next checkpoint (see header). hp < 1 / zero ids are ignored (death is CommitKill's).
    // Schema v11: (x, y) = its current position, checkpointed with the HP (non-finite / |v| > kMaxCoord: ignored).
    void MarkMonsterHp(uint64_t entityId, uint64_t generation, int32_t hp, float x, float y);
    // Test hook: run the HP checkpoint now on the worker (Flush() then waits for it).
    void CheckpointHpNow();
    HpStats GetHpStats() const;
    size_t HpDirty() const;
    bool ProofRefused() const { return proofRefused_.load(); }
    bool ProofPublished() const { return proofActive_.load(); }

    std::vector<Reply> DrainReplies();
    void Flush();  // blocks until every posted request is processed (startup, shutdown, tests)
    void Stop(bool release);

    // Lease state, readable from any thread.
    bool LeaseLost() const { return lost_.load(); }
    uint64_t RenewTicks() const { return renewTicks_.load(); }  // test hook: worker renew-branch entries
    bool LeaseUsableNow() const;
    store::Fence CurrentFence() const { return fence_; }
    uint64_t CommittedSeq() const { return seq_.load(); }  // worker-tracked; exact after Flush()
    size_t Inflight() const;

    // Authority metadata for the Gateway ingress snapshot; any thread (lock-free atomics + immutable fence).
    //   validUntilMs: exactly the bound LeaseUsableNow relies on (deadline - cfg.marginMs, deadline anchored at the
    //                 START of the last successful Acquire/Renew), capped when registered by the registration
    //                 heartbeat cutoff (cfg.registrationHealth().deadlineMs) and by the local ready-proof deadline
    //                 (start of the last SUCCESSFUL proof publish + ttlMs - marginMs); 0 once registration failed.
    //   ready:        MarkRegionReady && lease usable now && !lost && !stopped && (registered: first ready proof
    //                 Ok, not refused, registration healthy and before its cutoff, before the proof deadline). Lease loss / lease unusable /
    //                 proof refusal / registration failure / Stop latch ready = false for good.
    world::WorldAuthoritySnapshot GetAuthoritySnapshot() const;
    // Game thread: region recovery done (startup plan applied). Standalone servers have no ready proof.
    void MarkRegionReady() { regionReady_.store(true); }

    // Test hook: make the next renew happen now (worker thread).
    void RenewNow();

private:
    struct Request {
        Reply::Kind kind = Reply::Kind::Append;
        uint64_t tag = 0;
        store::RequestId request;
        std::vector<store::Event> events;
        std::vector<store::EntityState> upserts;
        store::KillRequest kill;
        bool isParty = false;              // Kind::Kill via PostKillParty (lane D2)
        store::KillPartyRequest killParty;
        store::PickupRequest pickup;
        std::vector<store::ItemKey> expire;
        uint64_t registrationEpoch = 0, replayedThrough = 0;  // Proof
    };
    explicit WorldService(const Config& cfg) : cfg_(cfg) {}
    bool StartStandby(StartResult& res, store::Lease& lease, uint64_t& t0);  // Start() helper (standby mode)
    static uint64_t NowMs();   // scheduling: mmo::platform::NowMs()
    uint64_t LeaseNowMs() const;  // lease deadline domain: cfg.leaseClock or mmo::platform::NowMs()
    void Run();
    void Process(Request& r, Reply& out);
    void DoRenew();
    store::WErr PublishProof(uint64_t registrationEpoch, uint64_t replayedThrough);
    bool Resync();
    void CheckpointHp(std::vector<store::MonsterHp> all);  // worker thread
    void SetDeadline(uint64_t callStartMs, const store::Lease& l);
    bool Enqueue(Request r);

    Config cfg_;
    std::unique_ptr<store::IWorldStore> store_;  // worker thread only (after Start)
    store::Fence fence_;
    std::thread worker_;
    mutable std::mutex mu_;
    std::condition_variable cv_, idleCv_;
    std::deque<Request> queue_;
    std::vector<Reply> replies_;
    size_t inflight_ = 0;
    bool busy_ = false;
    bool stop_ = false;
    bool releaseOnStop_ = false;
    bool renewNow_ = false;
    std::atomic<bool> lost_{false};
    std::atomic<uint64_t> deadlineMs_{0};
    std::atomic<bool> regionReady_{false}, stopped_{false};
    mutable std::atomic<bool> authorityDown_{false};  // sticky: set by GetAuthoritySnapshot / Stop
    std::atomic<uint64_t> seq_{0};
    bool seqUnknown_ = false;    // worker only
    uint64_t nextRenewMs_ = 0;   // worker only
    std::unique_ptr<store::IReadyProofPublisher> proof_;  // worker only
    uint64_t proofEpoch_ = 0;                              // worker only
    std::atomic<bool> proofActive_{false}, proofRefused_{false};
    // Conservative local ready-proof deadline (leaseClock domain): LeaseNowMs() at the START of the last SUCCESSFUL
    // PublishReadyProof + cfg.ttlMs - cfg.marginMs. Failed publications never extend it.
    std::atomic<uint64_t> proofDeadlineMs_{0};
    std::unordered_map<uint64_t, store::MonsterHp> hpDirty_;  // guarded by mu_
    bool hpNow_ = false;                                      // guarded by mu_
    std::atomic<uint64_t> renewTicks_{0};
    uint64_t nextHpFlushMs_ = 0;                              // worker only
    std::atomic<uint64_t> hpCalls_{0}, hpRows_{0}, hpFailures_{0}, hpDropped_{0};
    uint64_t workerRequests_ = 0; // worker-generated request ids (sequence-conflict retries of Append)
};

} // namespace mmo::core
