#pragma once
// PersistenceService: owns the game store (IGameStore: SQLite or PostgreSQL) on a dedicated worker thread.
// The game thread posts requests (never blocks on SQLite or the KDF) and drains replies once per tick.
// - One in-flight budget covers queued + processing + completed-but-undrained replies (maxInflight).
//   Client-originated requests (register/login/select) may only use maxInflight - saveReserve of it;
//   Post* returns false when over budget (caller answers "server busy").
// - Saves coalesce per character: a newer save replaces a still-queued save of the same character in place,
//   so the queue holds at most one save per character. PostSave returns false only when the whole budget is
//   used; the caller must keep that record and retry (saves are never silently dropped).
// - FIFO order: a save queued before a later select of the same character is applied first.
// - Worker exceptions are caught and reported as Error::Io; they never terminate the process.
// - Replies carry the caller's ticket; the caller drops replies whose session is gone.
// - Character leases (Config::characterLeaseTtlMs > 0): SelectOrCreate acquires the character lease for
//   Config::node BEFORE loading (LeaseHeld -> the character is online on another server). The worker keeps the
//   fences of the leases it holds (worker-thread state) and renews them every leaseRenewMs on its own thread, never
//   on the game tick. Save / GuildCreate use the fenced store calls; a character without a held lease is refused
//   with NotOwner without touching the DB. A lease lost on renew (NotOwner / LeaseExpired) is dropped and reported
//   as an unsolicited Reply::Kind::LeaseLost (ticket 0). PostRelease releases the lease; leases still held when the
//   service stops are NOT released (their characters may have unsaved data) and simply expire by TTL.
// - Local lease deadline: for each held lease the worker publishes usableUntil = (steady time at the START of the
//   successful Acquire/Renew call) + (DB-reported remaining = expiresAtMs - dbNowMs) - leaseSafetyMarginMs, under
//   its own mutex (never held during DB calls). The game thread reads it with LeaseDeadlineOf every loop, so a
//   stalled worker or failing renewals cannot keep a character usable past it. The worker itself refuses fenced
//   writes past the deadline (LeaseExpired) and never extends a deadline that already passed or that the game
//   thread abandoned (AbandonLease): a late renew Ok then reports LeaseLost instead of reviving the lease.
//   Durable op ids (schema v9): with leases on, every fenced write (Save, GuildCreate/Join/Leave/SetRank/Transfer)
//   carries a fresh CharacterOp (opId = per-process random high 32 bits | sequence, fingerprint = hash of the
//   canonical request). On Io the worker retries the IDENTICAL request (same op) up to Config::opRetries times with
//   bounded backoff, but only while the lease is still locally usable (FenceOf Ok, same epoch). Ok (fresh or
//   AlreadyApplied replay) is reported as Ok: no hold. If the retries are exhausted, or a retry is refused by the
//   fence (NotOwner / LeaseExpired) after an Io, the outcome stays unknown and the reply is Io (the caller holds and
//   reloads as before). A retry never uses a new op id.
//   Scope: an op id is unique only within ONE process lifetime (random high 32 bits per process, sequence
//   1..2^32-1 that never wraps). Retries are immediate and in-process only; there is no guarantee for an external
//   or delayed replay across processes (another process may draw the same high bits). When the sequence is used
//   up, the write is refused with Error::OpIdsExhausted (nothing written, never a write without an op) and the
//   game server fail-stops, as WorldLedger::NextRequest does for its exhausted RequestId counter.
#include "GameStore.h"
#include "HashPool.h"

#include <array>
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

namespace mmo::persist {

using Ticket = uint64_t;

struct Reply {
    enum class Kind { Register, Login, SelectOrCreate, Save, GuildCreate, GuildJoin, GuildLeave, AddGold, Reload,
                      Release, LeaseLost, GuildSetRank, GuildTransferLeader,
                      // Read-only character directory (appended: existing values keep their numbering).
                      LookupCharacterByName, LookupCharacterNames,
                      // Fenced portal map transfer (appended).
                      TransferCharacterMap,
                      // Map-transfer handoff tickets, schema v12 (appended).
                      IssueTransferTicket, ClaimTransferTicket, FinalizeTransferClaim,
                      // Guild kick by an officer/leader (appended).
                      GuildKick };
    Kind kind = Kind::Save;
    Ticket ticket = 0;
    Error error = Error::Ok;
    AccountId account = 0;
    bool created = false;         // SelectOrCreate: true if a new character was created
    CharacterRecord character;    // SelectOrCreate result; Save/GuildCreate/AddGold: id/name of the character
    // SelectOrCreate (character's guild, if any) and Guild* replies (state after the operation):
    GuildId guildId = 0;          // guild the operation targeted / the character belongs to
    bool guildExists = false;     // false: no guild, or it was disbanded by the operation (valid only if guildError==Ok)
    // Ok: guildId/guildExists/guild are definitive. Any other value (e.g. Io): the guild state could not be read;
    // guildExists=false then means UNKNOWN, never "no guild".
    Error guildError = Error::Ok;
    GuildRecord guild;
    int64_t goldDelta = 0;        // GuildCreate: gold already deducted in the posted record (refund on failure)
    uint64_t leaseEpoch = 0;      // SelectOrCreate with leases: epoch of the acquired character lease
    CharacterId target = 0;       // GuildSetRank / GuildTransferLeader / GuildKick: durable target character (actor = character.id);
                                  // GuildJoin: the inviter of an invite accept (0 = public join)
    // LookupCharacterByName: the queried name (as posted) and the result (valid only if error == Ok).
    std::string lookupName;
    CharacterIdLookup lookup;
    // LookupCharacterNames: the posted ids (as posted) and the found entries (missing ids omitted; error == Ok).
    std::vector<CharacterId> lookupIds;
    std::vector<CharacterNameEntry> names;
    // TransferCharacterMap: the posted target (character = posted record's id/name). error Ok = committed (now or
    // earlier); transferAlreadyApplied: the commit was found by an op replay or by the exact op receipt after an Io.
    uint32_t transferMap = 0;
    float transferX = 0, transferY = 0;
    bool transferAlreadyApplied = false;
    // Handoff tickets (schema v12). IssueTransferTicket: transferDest/transferX/transferY as posted; on Ok transferId,
    // transferResultVersion and transferSecret (the 32-byte bearer secret, carried ONLY by the Ok reply of the
    // issuing request; never logged or stored; zero in every other reply). Claim: transferId, account, character
    // (loaded after the claim), leaseEpoch, transferAlreadyClaimed. Finalize: transferId, character.id.
    TransferDestination transferDest;
    TransferId transferId{};
    std::array<uint8_t, kTransferSecretBytes> transferSecret{};
    int64_t transferResultVersion = 0;
    bool transferAlreadyClaimed = false;
    // Login / ClaimTransferTicket (Ok): GM level of rep.account (the authenticated permanent account id) from the
    // gm_accounts extension (IGameStore::LoadGmLevel), read right after authentication. Fail-closed: absent
    // extension / read error -> 0.
    int gmLevel = 0;
};

class PersistenceService {
public:
    struct Config {
        std::string dbPath;
        uint32_t kdfIterations = 600000;
        size_t maxInflight = 4096;
        size_t saveReserve = 2048;  // part of maxInflight only saves may use
        // Optional backend opener, called on the worker thread (the store is used only there).
        // REQUIRED (R-07 L2: no raw SqliteGameStore fallback): empty fails Start with Error::InvalidInput.
        // Returning nullptr fails Start with Error::Io (or the C3f schema-gate error named in its message).
        std::function<std::unique_ptr<IGameStore>(std::string& error)> opener;
        // Schema16 E3: experience profile of this process (chosen once). The opened store must report the SAME
        // profile (IGameStore::ExpProfile), else Start fails (Io) and the store is closed before any request. Exp16
        // needs an opener (StoreFactory with StoreOptions::experienceProfile = Exp16); without an opener every profile
        // fails Start with InvalidInput (R-07 L2).
        store::ExperienceProfile expProfile = store::ExperienceProfile::Legacy;
        // Character leases: 0 = disabled (single-process / legacy: unfenced saves). Otherwise node.node and
        // node.boot must be nonzero, ttl <= kMaxCharacterLeaseTtlMs, else Start fails with InvalidInput.
        store::NodeIdentity node;
        uint32_t characterLeaseTtlMs = 0;
        uint32_t leaseRenewMs = 0;  // 0 = characterLeaseTtlMs / 3
        // Local deadline safety margin: 0 = characterLeaseTtlMs / 6 (5 s for 30 s). Renew interval + margin must
        // be < TTL, else Start fails with InvalidInput.
        uint32_t leaseSafetyMarginMs = 0;
        // Io retries of a fenced write with a durable op id (leases on only): extra attempts and first backoff
        // (doubles per attempt). 0 retries = old behaviour (Io reported at once).
        uint32_t opRetries = 2;
        uint32_t opRetryDelayMs = 20;
        // Periodic transfer-ticket purge (IGameStore::PurgeTransferTickets, rows past expiry + retention): at most
        // one bounded pass per interval on the worker, low priority (only when the request queue is empty; if the
        // queue never drains, a pass is forced once it is overdue by a second full interval). A failed pass is
        // retried at the next interval; it never blocks or fails a request. 0 = disabled. Limit must be
        // 1..kMaxTransferPurgeBatch, else Start fails with InvalidInput.
        uint32_t ticketPurgeIntervalMs = 60000;
        size_t ticketPurgeLimit = kMaxTransferPurgeBatch;
        // Lane loginpool (R-66): password KDF pool. Login / Register on a store with SupportsSplitAuth() run their
        // PBKDF2 (verify, dummy verify, rehash, new hash) on these threads; the store worker does only the DB halves.
        // 0 threads = HashPool::DefaultThreads() (min(4, hw-1)). A full queue falls back to the worker (no refusal).
        size_t hashThreads = 0;
        size_t hashQueueMax = 1024;
    };
    using SteadyTime = std::chrono::steady_clock::time_point;
    struct LeaseDeadline {
        uint64_t epoch = 0;
        SteadyTime usableUntil{};
    };

    // Opens and migrates the store on the worker thread; returns the open error if any.
    static Result<std::unique_ptr<PersistenceService>> Start(const Config& cfg);
    // Completes every queued request (including saves), then stops the worker.
    ~PersistenceService();

    PersistenceService(const PersistenceService&) = delete;
    PersistenceService& operator=(const PersistenceService&) = delete;

    bool PostRegister(Ticket t, std::string username, std::string password);
    bool PostLogin(Ticket t, std::string username, std::string password);
    // Legacy protocol helper: the account's character with this name (case-insensitive) is loaded and never reset;
    // otherwise a new character is created (NameTaken if another account owns the name).
    bool PostSelectOrCreate(Ticket t, AccountId account, std::string name, int32_t classId);
    bool PostSave(Ticket t, CharacterRecord rec);
    // Guild operations (client-originated budget). GuildCreate saves `withCostPaid` (gold already deducted by
    // `cost`) and creates the guild in ONE transaction: both happen or neither.
    bool PostGuildCreate(Ticket t, CharacterRecord withCostPaid, int64_t cost, std::string guildName);
    // inviter != 0 (R-31 invite accept): JoinGuildViaInvite, which also checks the inviter's durable rank in the join
    // transaction; the reply carries the inviter in Reply::target.
    bool PostGuildJoin(Ticket t, GuildId guild, CharacterId member, size_t maxMembers, CharacterId inviter = 0);
    bool PostGuildLeave(Ticket t, GuildId guild, CharacterId member);
    // Guild administration by `actor` (client-originated budget). With leases the fenced DAL authorizes the actor
    // in the same transaction (NotAuthorized / NotInGuild / NotFound / InvalidInput / NotOwner / LeaseExpired).
    // Without leases (single-process legacy) the worker checks leadership from the DB before the unfenced write;
    // the single worker serializes every guild write of this process.
    bool PostGuildSetRank(Ticket t, GuildId guild, CharacterId actor, CharacterId member, GuildRank rank);
    bool PostGuildTransferLeader(Ticket t, GuildId guild, CharacterId actor, CharacterId newLeader);
    // Kick `member` out of `guild` by `actor` (officer or leader; GuildKickRules.h). With leases the fenced DAL
    // authorizes the actor in the same transaction; without leases the rule is checked against a fresh LoadGuild.
    bool PostGuildKick(Ticket t, GuildId guild, CharacterId actor, CharacterId member);
    // Server-originated (save budget, never coalesced): gold += delta for an offline character (e.g. refund).
    bool PostAddGold(Ticket t, CharacterId id, int64_t delta);
    // Server-originated (save budget): loads the authoritative CharacterRecord by id (Reply::character) and its
    // guild (guildId/guildExists/guild), used to reconcile an online character whose state is stale or unknown
    // (StaleSnapshot, or an Io reply to an economic mutation). Any read failure, including the guild, fails it.
    bool PostReload(Ticket t, CharacterId id);
    // Server-originated (save budget, never coalesced): releases the character lease (logout after the final save
    // was ACKed). No-op reply when leases are disabled or the lease is not held.
    bool PostRelease(Ticket t, CharacterId id);
    // Exact release of ONE lease epoch (map-transfer claim cleanup): released only if this worker still holds `id`
    // under exactly `epoch`; otherwise nothing is touched (Reply error NotOwner) and the current lease stays.
    bool PostReleaseFenced(Ticket t, CharacterId id, uint64_t epoch);
    // Read-only character directory (client-originated budget; no lease/fence). The reply carries the ticket
    // unchanged: the game thread must revalidate the requester (character + session token) when it arrives.
    // A lookup still queued when the service stops is not run (reply error Io). See IGameStore for the rules
    // (InvalidInput for a bad name, > kMaxCharacterNameLookup ids or an id <= 0).
    bool PostLookupCharacterByName(Ticket t, std::string name);
    bool PostLookupCharacterNames(Ticket t, std::vector<CharacterId> ids);
    // Server-originated (save budget, never coalesced): saves `rec` with map_id = targetMap at (x, y) and releases
    // the character lease in ONE fenced transaction (IGameStore::TransferCharacterMap) with a durable op and the Io
    // retry policy. If a retry after an Io is refused by the fence (NotOwner / LeaseExpired: the lease was released
    // by the earlier commit), the durable op ring is read for THIS op id (IGameStore::LookupAppliedOp): same
    // fingerprint -> Ok with transferAlreadyApplied; other fingerprint -> OpConflict; absent and the ring never
    // evicted (ringSize < kAppliedOpsPerCharacter) -> the fence error; absent but the ring is full (the receipt may
    // have been evicted by later ops of a new owner) or the read failed -> Io (unknown). The row contents (map,
    // position) are never used as a receipt: another op can end at the same place. The lookup runs on the same
    // worker right after the refused retry, so eviction needs 64 later commits by another owner inside that window;
    // it is detected, not assumed away. Nothing is ever compensated. After the attempt (Ok, Io,
    // NotOwner, LeaseExpired) the worker drops the lease: later Save / GuildCreate / ... for this character are
    // refused with NotOwner without touching the DB and a later Release is a no-op (Ok). A Save posted after the
    // transfer is never coalesced into a Save queued before it. Without leases: an unfenced save of the moved record.
    bool PostTransferCharacterMap(Ticket t, CharacterRecord rec, uint32_t targetMap, float x, float y);
    // Map-transfer handoff ticket, source side (server-originated, save budget, never coalesced; leases required,
    // else InvalidInput). The worker draws a random transfer id and 32-byte secret ONCE, stores only SHA-256(secret)
    // through IGameStore::IssueTransferTicket (= TransferCharacterMap + ticket row in one transaction, ttl
    // kTransferTicketTtlMs) with a durable op and the Io retry policy; every retry reuses the same op, id and secret.
    // A retry after an Io refused by the fence resolves the outcome with the exact receipt
    // (LookupTransferReceipt(transferId)): same character + op fingerprint -> Ok (transferAlreadyApplied), another
    // -> OpConflict, absent -> the fence error (ids are unique and receipts outlive the retry window), read failure
    // -> Io. The secret lives only in worker memory for that one request and leaves it only in its Ok reply; after
    // an unknown outcome (Io) or a process crash it is gone (the player re-authenticates; nothing is regenerated).
    // The lease is dropped afterwards exactly as for PostTransferCharacterMap.
    bool PostIssueTransferTicket(Ticket t, CharacterRecord rec, TransferDestination dest, float x, float y);
    // Target side (client-originated budget; leases required): hashes the presented secret and claims it for this
    // node (IGameStore::ClaimTransferTicket, exclusive lease). Ok: the lease is held like a SelectOrCreate lease and
    // the character is loaded (a load failure releases it, as SelectOrCreate does).
    bool PostClaimTransferTicket(Ticket t, std::array<uint8_t, kTransferSecretBytes> secret, TransferAttempt attempt,
                                 TransferDestination dest);
    // Target side before AOI / gameplay entry (client-originated budget): IGameStore::FinalizeTransferClaim under the
    // held lease of `character` (no held lease -> NotOwner without touching the DB).
    bool PostFinalizeTransferClaim(Ticket t, CharacterId character, TransferId transferId, TransferAttempt attempt);
    size_t Inflight() const;
    // Thread-safe, never waits for the worker: the published local deadline of a held lease (false: not held).
    bool LeaseDeadlineOf(CharacterId id, LeaseDeadline& out) const;
    // Game thread: the character's lease is locally lost (deadline passed). The worker stops renewing it and
    // refuses fenced writes for it; the DB lease is not released (it expires by TTL). Only `epoch` is abandoned.
    void AbandonLease(CharacterId id, uint64_t epoch);
    uint32_t LeaseSafetyMarginMs() const { return marginMs_; }
    // Character-lease owner identity of this process (immutable after Start; any thread). With LeaseDeadlineOf it
    // forms the ActorFence of world grants (CommitKill / CommitPickup).
    store::NodeIdentity CharacterNode() const { return cfg_.node; }
    bool LeasesEnabled() const { return LeasesOn(); }
    // usableUntil computation (exposed for tests): start + remaining - margin, clamped to start when negative.
    static SteadyTime LocalDeadline(SteadyTime rpcStart, int64_t remainingMs, uint32_t marginMs);

    // Blocks until all requests posted so far are processed (used at shutdown and in tests).
    void Flush();
    // Non-blocking: replies completed since the last call, in completion order.
    std::vector<Reply> DrainReplies();
    int SchemaVersion() const { return schemaVersion_; }
    // Counters (any thread): Io retries issued, and retries answered as AlreadyApplied (the lost commit was found).
    uint64_t OpRetries() const { return opRetriesDone_.load(); }
    uint64_t OpReplays() const { return opReplays_.load(); }
    // True once a fenced write was refused with Error::OpIdsExhausted (the owner must fail-stop).
    bool OpIdsExhausted() const { return opIdsExhausted_.load(); }
    // Ticket purge counters (any thread): passes run (ok or failed), failed passes, rows deleted, error of the last
    // pass (Ok after a successful one).
    uint64_t TicketPurgePasses() const { return purgePasses_.load(); }
    uint64_t TicketPurgeFailures() const { return purgeFailures_.load(); }
    uint64_t TicketPurgedRows() const { return purgedRows_.load(); }
    Error TicketPurgeLastError() const { return purgeLastError_.load(); }
    // Test hook: sets the per-process op counter (the next op uses seq+1). Call only while no request is in flight.
    void SetOpSeqForTest(uint32_t seq) { opSeq_ = seq; }
    // Lane loginpool counters (any thread): KDF jobs completed on the hash pool, and Login/Register that ran their KDF
    // on the worker because the pool queue was full or the store has no split auth.
    uint64_t HashJobsRun() const { return hashJobs_.load(); }
    uint64_t HashFallbacks() const { return hashFallbacks_.load(); }
    size_t HashThreads() const { return hashPool_ ? hashPool_->Threads() : 0; }

private:
    struct Request {
        Reply::Kind kind = Reply::Kind::Save;
        Ticket ticket = 0;
        std::string a, b;
        AccountId account = 0;
        int32_t classId = 0;
        CharacterRecord rec;
        GuildId guild = 0;
        int64_t amount = 0;
        size_t maxMembers = 0;
        CharacterId target = 0;              // guild admin target
        GuildRank rank = GuildRank::Member;  // GuildSetRank
        std::vector<CharacterId> ids;        // LookupCharacterNames
        // Lane loginpool: authStage 1 = DB half after the pool KDF (Login: account = id, b = fresh hash or empty,
        // c = hash it replaces; Register: b = new hash). authError != Ok: the KDF refused (reply with it, no DB work).
        uint8_t authStage = 0;
        Error authError = Error::Ok;
        std::string c;
        uint32_t targetMap = 0;              // TransferCharacterMap
        float x = 0, y = 0;                  // TransferCharacterMap
        TransferDestination dest;            // handoff tickets
        TransferId transferId{};             // FinalizeTransferClaim
        TransferAttempt attempt{};           // Claim / Finalize
        std::array<uint8_t, kTransferSecretBytes> secret{};  // Claim (presented by the client); wiped after use
        uint64_t expectEpoch = 0;            // Release: nonzero = PostReleaseFenced
    };

    explicit PersistenceService(const Config& cfg) : cfg_(cfg) {}
    void Run(std::mutex& openMu, std::condition_variable& openCv, bool& opened, Error& openErr);
    Reply Process(IGameStore& store, Request& r);
    void RenewLeases(IGameStore& store);
    void PurgeTickets(IGameStore& store);  // one bounded pass; never throws
    bool LeasesOn() const { return cfg_.characterLeaseTtlMs != 0; }
    Error FenceOf(CharacterId id, CharacterFence& out) const;  // Ok / NotOwner / LeaseExpired (local deadline)
    void Grant(CharacterId id, uint64_t epoch, SteadyTime rpcStart, const CharacterLease& l);
    void DropLease(CharacterId id);
    static void LoadGuild(IGameStore& store, Reply& rep, GuildId g);
    static Error UnfencedGuildKickCheck(IGameStore& store, GuildId g, CharacterId actor, CharacterId target);
    static Error UnfencedGuildAdminCheck(IGameStore& store, GuildId g, CharacterId actor, CharacterId target,
                                         bool transfer, GuildRank rank);
    static void LoadGuildOf(IGameStore& store, Reply& rep, CharacterId c);
    bool Enqueue(Request r, bool bounded);
    static Request MakeRequest(Reply::Kind kind, Ticket t, std::string a, std::string b);
    // false once the 2^32-1 op ids of this process are used up (no wrap); out untouched.
    bool TryNextOp(const std::string& canonical, CharacterOp& out);
    // Runs a fenced write with a durable op and the Io retry policy (see the header comment).
    // fenceAfterIo (optional): set when a retry after an Io was refused by the fence; the fence error is then returned
    // as is (the caller resolves the unknown outcome) instead of Io. usedOp (optional): the op every attempt carried.
    template <typename T, typename Call>
    Result<T> FencedWithRetry(IGameStore& db, CharacterFence& f, const std::string& canonical, Call&& call,
                              bool* fenceAfterIo = nullptr, CharacterOp* usedOp = nullptr);

    // Lane loginpool: split auth on the hash pool.
    bool SubmitAuthJob(Request fin, std::string password, IGameStore::LoginLookup look, uint32_t iters, bool reg);
    void FinishAuthJob(Request fin);                    // pool thread: queue the DB half, hashPending_--
    const std::string& DummyHash(uint32_t iters);       // pool thread; throws crypto::CryptoError
    static void LoginKdf(Request& fin, const std::string& password, const IGameStore::LoginLookup& look,
                         uint32_t iters, const std::string& dummy);
    void FinishLogin(IGameStore& db, Reply& rep, const Request& fin);
    // Per-username order (worker thread only): a Login/Register whose username (ASCII case-insensitive) has a KDF job
    // outstanding is parked until that job's DB half ran, so Register-then-Login of one name keeps the old FIFO
    // causality (the Login lookup sees the committed account). Different names run in parallel.
    static std::string AuthKey(const std::string& username);
    bool ParkIfAuthBusy(Request& r);
    void ReleaseAuthKey(const std::string& username);
    std::unordered_map<std::string, int> authBusy_;  // worker thread only
    std::deque<Request> parked_;                      // worker thread only

    Config cfg_;
    int schemaVersion_ = 0;
    std::unique_ptr<HashPool> hashPool_;
    size_t hashPending_ = 0;    // guarded by mu_: KDF jobs submitted whose DB half is not queued yet
    bool deferReply_ = false;   // worker thread only: Process handed the request to the pool
    std::once_flag dummyOnce_;
    std::string dummyHash_;
    std::atomic<uint64_t> hashJobs_{0}, hashFallbacks_{0};
    std::thread worker_;
    mutable std::mutex mu_;
    std::condition_variable cv_;      // work available or stop
    std::condition_variable idleCv_;  // queue drained
    std::deque<Request> queue_;
    size_t inflight_ = 0;
    bool busy_ = false;
    bool stop_ = false;
    std::vector<Reply> replies_;
    std::unordered_map<CharacterId, uint64_t> leases_;  // worker thread only: character -> held lease epoch
    uint32_t marginMs_ = 0;
    mutable std::mutex deadlineMu_;  // guards deadlines_ only; never held across a DB call
    std::unordered_map<CharacterId, LeaseDeadline> deadlines_;
    uint64_t opHigh_ = 0;  // worker thread only
    uint32_t opSeq_ = 0;   // worker thread only (SetOpSeqForTest aside); 1..2^32-1, never wraps
    std::atomic<bool> opIdsExhausted_{false};
    std::atomic<uint64_t> opRetriesDone_{0}, opReplays_{0};
    std::atomic<uint64_t> purgePasses_{0}, purgeFailures_{0}, purgedRows_{0};
    std::atomic<Error> purgeLastError_{Error::Ok};
};

} // namespace mmo::persist
