#include "PersistenceService.h"

#include "Crypto.h"
#include "SqliteGameStore.h"
#include "GuildKickRules.h"
#include "RepoRules.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>

namespace mmo::persist {

namespace {
bool EqualsNoCase(const std::string& a, const std::string& b)
{
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
}

CharacterRecord IdOnly(CharacterId id) { CharacterRecord r; r.id = id; return r; }
// FNV-1a 64 of canonical request bytes (stable across processes and platforms).
uint64_t Fnv1a64(const std::string& b)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : b) { h ^= c; h *= 1099511628211ULL; }
    return h;
}
void PutU64(std::string& out, uint64_t v) { for (int i = 0; i < 8; i++) out.push_back(char((v >> (8 * i)) & 0xff)); }
void PutI(std::string& out, int64_t v) { uint64_t u; std::memcpy(&u, &v, sizeof u); PutU64(out, u); }
void PutF(std::string& out, float v) { uint32_t u; std::memcpy(&u, &v, sizeof u); PutU64(out, u); }
void PutS(std::string& out, const std::string& s) { PutU64(out, s.size()); out += s; }
// Canonical bytes of one fenced request: kind, every field the write depends on, in a fixed order.
std::string Canonical(Reply::Kind kind, const CharacterRecord& r, GuildId g, const std::string& text, int64_t a, int64_t b)
{
    std::string o;
    PutI(o, int64_t(kind));
    PutI(o, r.id); PutI(o, r.level); PutI(o, r.exp); PutI(o, r.hp); PutI(o, r.mp); PutI(o, r.gold); PutI(o, r.mapId);
    PutF(o, r.x); PutF(o, r.y); PutI(o, r.str); PutI(o, r.dex); PutI(o, r.intel); PutI(o, r.vit); PutI(o, r.dataVersion);
    PutU64(o, r.inventory.size());
    for (const auto& it : r.inventory) { PutI(o, it.slot); PutI(o, it.itemId); PutI(o, it.count); }
    PutU64(o, r.equipment.size());
    for (const auto& it : r.equipment) { PutI(o, it.equipSlot); PutI(o, it.itemId); }
    PutI(o, g); PutS(o, text); PutI(o, a); PutI(o, b);
    // Lane outbox (R-64): the town marks are part of the write. Appended only when present, so every snapshot without
    // marks keeps its previous canonical bytes (and fingerprint) unchanged.
    if (!r.townDeliveredOps.empty()) {
        PutS(o, "outbox");
        PutU64(o, r.townDeliveredOps.size());
        for (const auto& id : r.townDeliveredOps) PutS(o, id);
    }
    return o;
}
} // namespace

bool PersistenceService::TryNextOp(const std::string& canonical, CharacterOp& out)
{
    // Low 32 bits run 1..2^32-1 and never wrap: a wrapped counter would reuse op ids of this process, and a reused
    // id with an equal fingerprint would be answered as AlreadyApplied without writing.
    if (opSeq_ == UINT32_MAX) return false;
    if (opHigh_ == 0) {
        std::random_device rd;
        uint32_t hi = 0;
        while (hi == 0) hi = uint32_t(rd()) ^ uint32_t(cfg_.node.boot);
        opHigh_ = uint64_t(hi) << 32;
    }
    CharacterOp op;
    op.opId = opHigh_ | uint64_t(++opSeq_);
    op.fingerprint = Fnv1a64(canonical);
    out = op;
    return true;
}

template <typename T, typename Call>
Result<T> PersistenceService::FencedWithRetry(IGameStore& db, CharacterFence& f, const std::string& canonical, Call&& call,
                                              bool* fenceAfterIo, CharacterOp* usedOp)
{
    CharacterOp op;  // ONE op per logical write; every retry reuses it unchanged
    if (!TryNextOp(canonical, op)) {
        // Never write without an op: refuse this request (nothing written) and let the owner fail-stop on the error.
        if (!opIdsExhausted_.exchange(true)) {
            std::fprintf(stderr, "[PERSIST] FATAL: CharacterOp id counter exhausted (boot=%llu): fail-stop\n",
                         (unsigned long long)cfg_.node.boot);
            std::fflush(stderr);
        }
        return Error::OpIdsExhausted;
    }
    if (usedOp) *usedOp = op;
    const bool armed = db.ArmNextOp(op);       // false: store without op support -> no retry (old behaviour)
    Result<T> r = call(f);
    bool sawIo = false;
    uint32_t delay = cfg_.opRetryDelayMs;
    for (uint32_t attempt = 0; armed && r.error() == Error::Io && attempt < cfg_.opRetries; ++attempt) {
        sawIo = true;
        if (delay) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        delay = std::min<uint32_t>(delay * 2, 1000);
        CharacterFence now;
        if (FenceOf(f.characterId, now) != Error::Ok || now.epoch != f.epoch) break;  // lease loss stops retries
        ++opRetriesDone_;
        db.ArmNextOp(op);
        r = call(f);
        if (r && db.LastOpApplied().alreadyApplied) ++opReplays_;
    }
    if (r.error() == Error::Io) sawIo = true;
    // A fence refusal after an Io does not prove the earlier attempt did not commit: the outcome stays unknown.
    if (sawIo && (r.error() == Error::NotOwner || r.error() == Error::LeaseExpired)) {
        DropLease(f.characterId);
        if (fenceAfterIo) { *fenceAfterIo = true; return r; }
        return Error::Io;
    }
    return r;
}

Result<std::unique_ptr<PersistenceService>> PersistenceService::Start(const Config& cfg)
{
    uint32_t margin = 0;
    if (cfg.ticketPurgeIntervalMs != 0 && (cfg.ticketPurgeLimit < 1 || cfg.ticketPurgeLimit > kMaxTransferPurgeBatch))
        return Error::InvalidInput;
    if (cfg.characterLeaseTtlMs != 0) {
        if (cfg.node.node == 0 || cfg.node.boot == 0 || cfg.characterLeaseTtlMs > kMaxCharacterLeaseTtlMs ||
            cfg.leaseRenewMs >= cfg.characterLeaseTtlMs)
            return Error::InvalidInput;
        const uint64_t renew = cfg.leaseRenewMs ? cfg.leaseRenewMs : cfg.characterLeaseTtlMs / 3 + 1;
        margin = cfg.leaseSafetyMarginMs ? cfg.leaseSafetyMarginMs : cfg.characterLeaseTtlMs / 6;
        // The deadline must survive one renew interval with margin to spare.
        if (margin == 0 || renew + margin >= cfg.characterLeaseTtlMs) return Error::InvalidInput;
    }
    std::unique_ptr<PersistenceService> svc(new PersistenceService(cfg));
    svc->marginMs_ = margin;
    svc->hashPool_ = std::make_unique<HashPool>(cfg.hashThreads, cfg.hashQueueMax);
    std::mutex openMu;
    std::condition_variable openCv;
    bool opened = false;
    Error openErr = Error::Ok;
    PersistenceService* raw = svc.get();
    svc->worker_ = std::thread([raw, &openMu, &openCv, &opened, &openErr] { raw->Run(openMu, openCv, opened, openErr); });
    std::unique_lock<std::mutex> lk(openMu);
    openCv.wait(lk, [&] { return opened; });
    if (openErr != Error::Ok) {
        lk.unlock();
        svc->worker_.join();  // worker exits after a failed open
        svc->worker_ = std::thread();
        return openErr;
    }
    return svc;
}

PersistenceService::~PersistenceService()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    // The worker exits only when its queue is empty AND no KDF job is outstanding (hashPending_ == 0): every pool
    // job queues its DB half first, so each accepted Login/Register still gets its reply. The pool is then idle and
    // Shutdown only joins its threads (it would also run any job still queued).
    if (worker_.joinable()) worker_.join();
    if (hashPool_) hashPool_->Shutdown();
}

PersistenceService::Request PersistenceService::MakeRequest(Reply::Kind kind, Ticket t, std::string a, std::string b)
{
    Request r;
    r.kind = kind;
    r.ticket = t;
    r.a = std::move(a);
    r.b = std::move(b);
    return r;
}

bool PersistenceService::Enqueue(Request r, bool client)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_) return false;
        bool transferQueued = false;  // never move a later save ahead of a queued map transfer of the character
        if (r.kind == Reply::Kind::Save)
            for (const auto& q : queue_)
                if ((q.kind == Reply::Kind::TransferCharacterMap || q.kind == Reply::Kind::IssueTransferTicket) &&
                    q.rec.id == r.rec.id)
                    transferQueued = true;
        if (!client && !transferQueued) {
            // Coalesce: replace a still-queued save of the same character (keeps its FIFO position).
            for (auto& q : queue_) {
                if (r.kind == Reply::Kind::Save && q.kind == Reply::Kind::Save && q.rec.id == r.rec.id) {
                    q.rec = std::move(r.rec);
                    q.ticket = r.ticket;
                    return true;
                }
            }
        }
        const size_t limit = client ? cfg_.maxInflight - std::min(cfg_.saveReserve, cfg_.maxInflight) : cfg_.maxInflight;
        if (inflight_ >= limit) return false;
        ++inflight_;
        queue_.push_back(std::move(r));
    }
    cv_.notify_one();
    return true;
}

bool PersistenceService::PostLookupCharacterByName(Ticket t, std::string name)
{
    return Enqueue(MakeRequest(Reply::Kind::LookupCharacterByName, t, std::move(name), {}), true);
}

bool PersistenceService::PostLookupCharacterNames(Ticket t, std::vector<CharacterId> ids)
{
    Request r = MakeRequest(Reply::Kind::LookupCharacterNames, t, {}, {});
    r.ids = std::move(ids);
    return Enqueue(std::move(r), true);
}

size_t PersistenceService::Inflight() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return inflight_;
}

bool PersistenceService::PostRegister(Ticket t, std::string username, std::string password)
{
    return Enqueue(MakeRequest(Reply::Kind::Register, t, std::move(username), std::move(password)), true);
}

bool PersistenceService::PostLogin(Ticket t, std::string username, std::string password)
{
    return Enqueue(MakeRequest(Reply::Kind::Login, t, std::move(username), std::move(password)), true);
}

bool PersistenceService::PostSelectOrCreate(Ticket t, AccountId account, std::string name, int32_t classId)
{
    Request r = MakeRequest(Reply::Kind::SelectOrCreate, t, std::move(name), {});
    r.account = account;
    r.classId = classId;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostSave(Ticket t, CharacterRecord rec)
{
    Request r = MakeRequest(Reply::Kind::Save, t, {}, {});
    r.rec = std::move(rec);
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostGuildCreate(Ticket t, CharacterRecord withCostPaid, int64_t cost, std::string guildName)
{
    Request r = MakeRequest(Reply::Kind::GuildCreate, t, std::move(guildName), {});
    r.rec = std::move(withCostPaid);
    r.amount = cost;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildJoin(Ticket t, GuildId guild, CharacterId member, size_t maxMembers, CharacterId inviter)
{
    Request r = MakeRequest(Reply::Kind::GuildJoin, t, {}, {});
    r.guild = guild;
    r.rec.id = member;
    r.maxMembers = maxMembers;
    r.target = inviter;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildLeave(Ticket t, GuildId guild, CharacterId member)
{
    Request r = MakeRequest(Reply::Kind::GuildLeave, t, {}, {});
    r.guild = guild;
    r.rec.id = member;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildSetRank(Ticket t, GuildId guild, CharacterId actor, CharacterId member, GuildRank rank)
{
    Request r = MakeRequest(Reply::Kind::GuildSetRank, t, {}, {});
    r.guild = guild;
    r.rec.id = actor;
    r.target = member;
    r.rank = rank;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildTransferLeader(Ticket t, GuildId guild, CharacterId actor, CharacterId newLeader)
{
    Request r = MakeRequest(Reply::Kind::GuildTransferLeader, t, {}, {});
    r.guild = guild;
    r.rec.id = actor;
    r.target = newLeader;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostGuildKick(Ticket t, GuildId guild, CharacterId actor, CharacterId member)
{
    Request r = MakeRequest(Reply::Kind::GuildKick, t, {}, {});
    r.guild = guild;
    r.rec.id = actor;
    r.target = member;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostAddGold(Ticket t, CharacterId id, int64_t delta)
{
    Request r = MakeRequest(Reply::Kind::AddGold, t, {}, {});
    r.rec.id = id;
    r.amount = delta;
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostReload(Ticket t, CharacterId id)
{
    Request r = MakeRequest(Reply::Kind::Reload, t, {}, {});
    r.rec.id = id;
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostTransferCharacterMap(Ticket t, CharacterRecord rec, uint32_t targetMap, float x, float y)
{
    Request r = MakeRequest(Reply::Kind::TransferCharacterMap, t, {}, {});
    r.rec = std::move(rec);
    r.targetMap = targetMap;
    r.x = x;
    r.y = y;
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostIssueTransferTicket(Ticket t, CharacterRecord rec, TransferDestination dest, float x, float y)
{
    Request r = MakeRequest(Reply::Kind::IssueTransferTicket, t, {}, {});
    r.rec = std::move(rec);
    r.dest = dest;
    r.x = x;
    r.y = y;
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostClaimTransferTicket(Ticket t, std::array<uint8_t, kTransferSecretBytes> secret,
                                                 TransferAttempt attempt, TransferDestination dest)
{
    Request r = MakeRequest(Reply::Kind::ClaimTransferTicket, t, {}, {});
    r.secret = secret;
    r.attempt = attempt;
    r.dest = dest;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostFinalizeTransferClaim(Ticket t, CharacterId character, TransferId transferId, TransferAttempt attempt)
{
    Request r = MakeRequest(Reply::Kind::FinalizeTransferClaim, t, {}, {});
    r.rec.id = character;
    r.transferId = transferId;
    r.attempt = attempt;
    return Enqueue(std::move(r), true);
}

bool PersistenceService::PostRelease(Ticket t, CharacterId id)
{
    Request r = MakeRequest(Reply::Kind::Release, t, {}, {});
    r.rec.id = id;
    return Enqueue(std::move(r), false);
}

bool PersistenceService::PostReleaseFenced(Ticket t, CharacterId id, uint64_t epoch)
{
    if (epoch == 0) return false;
    Request r = MakeRequest(Reply::Kind::Release, t, {}, {});
    r.rec.id = id;
    r.expectEpoch = epoch;
    return Enqueue(std::move(r), false);
}

PersistenceService::SteadyTime PersistenceService::LocalDeadline(SteadyTime rpcStart, int64_t remainingMs, uint32_t marginMs)
{
    const int64_t usable = remainingMs - int64_t(marginMs);
    return usable <= 0 ? rpcStart : rpcStart + std::chrono::milliseconds(usable);
}

bool PersistenceService::LeaseDeadlineOf(CharacterId id, LeaseDeadline& out) const
{
    std::lock_guard<std::mutex> lk(deadlineMu_);
    auto it = deadlines_.find(id);
    if (it == deadlines_.end()) return false;
    out = it->second;
    return true;
}

void PersistenceService::AbandonLease(CharacterId id, uint64_t epoch)
{
    std::lock_guard<std::mutex> lk(deadlineMu_);
    auto it = deadlines_.find(id);
    if (it != deadlines_.end() && it->second.epoch == epoch) deadlines_.erase(it);
}

void PersistenceService::Grant(CharacterId id, uint64_t epoch, SteadyTime rpcStart, const CharacterLease& l)
{
    leases_[id] = epoch;
    std::lock_guard<std::mutex> lk(deadlineMu_);
    deadlines_[id] = LeaseDeadline{epoch, LocalDeadline(rpcStart, l.expiresAtMs - l.dbNowMs, marginMs_)};
}

void PersistenceService::DropLease(CharacterId id)
{
    leases_.erase(id);
    std::lock_guard<std::mutex> lk(deadlineMu_);
    deadlines_.erase(id);
}

Error PersistenceService::FenceOf(CharacterId id, CharacterFence& out) const
{
    auto it = leases_.find(id);
    if (it == leases_.end()) return Error::NotOwner;
    {
        std::lock_guard<std::mutex> lk(deadlineMu_);
        auto d = deadlines_.find(id);
        if (d == deadlines_.end() || d->second.epoch != it->second) return Error::NotOwner;  // abandoned
        if (std::chrono::steady_clock::now() >= d->second.usableUntil) return Error::LeaseExpired;
    }
    out.characterId = id;
    out.owner = cfg_.node;
    out.epoch = it->second;
    return Error::Ok;
}

void PersistenceService::RenewLeases(IGameStore& db)
{
    std::vector<Reply> lost;
    std::vector<CharacterId> ids;
    for (const auto& kv : leases_) ids.push_back(kv.first);
    for (CharacterId id : ids) {
        auto it = leases_.find(id);
        CharacterFence f;
        Error e = FenceOf(id, f);  // abandoned or locally expired: lost without a DB call
        if (e == Error::Ok) {
            const SteadyTime start = std::chrono::steady_clock::now();
            Result<CharacterLease> r = Error::Io;
            try { r = db.RenewCharacterLease(f, cfg_.characterLeaseTtlMs); } catch (...) { r = Error::Io; }
            e = r.error();
            if (r) {
                // A late Ok never revives: extend only if the deadline is still ours and has not passed.
                std::lock_guard<std::mutex> lk(deadlineMu_);
                auto d = deadlines_.find(id);
                if (d == deadlines_.end() || d->second.epoch != f.epoch) e = Error::NotOwner;
                else if (std::chrono::steady_clock::now() >= d->second.usableUntil) e = Error::LeaseExpired;
                else d->second.usableUntil = LocalDeadline(start, r.value().expiresAtMs - r.value().dbNowMs, marginMs_);
            }
        }
        if (e == Error::NotOwner || e == Error::LeaseExpired || e == Error::NotFound || e == Error::Unregistered) {
            // Lost for good (taken over, revoked, expired, or this boot is no longer the registered one):
            // never written as owned again.
            Reply rep;
            rep.kind = Reply::Kind::LeaseLost;
            rep.error = (e == Error::NotFound || e == Error::Unregistered) ? Error::NotOwner : e;
            rep.character.id = it->first;
            lost.push_back(std::move(rep));
            DropLease(it->first);
            continue;
        }
        // Ok, or Io (outcome unknown: try again next round; an expired lease then reports LeaseExpired)
    }
    if (lost.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    inflight_ += lost.size();  // unsolicited replies: DrainReplies subtracts them
    for (auto& r : lost) replies_.push_back(std::move(r));
}

void PersistenceService::Flush()
{
    std::unique_lock<std::mutex> lk(mu_);
    idleCv_.wait(lk, [&] { return queue_.empty() && !busy_ && hashPending_ == 0; });
}

std::vector<Reply> PersistenceService::DrainReplies()
{
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Reply> out;
    out.swap(replies_);
    inflight_ -= out.size();
    return out;
}

void PersistenceService::Run(std::mutex& openMu, std::condition_variable& openCv, bool& opened, Error& openErr)
{
    std::unique_ptr<IGameStore> store;
    Error err = Error::Io;
    try {
        if (cfg_.opener) {
            std::string message;  // backend detail; not propagated (Start reports an Error code only)
            store = cfg_.opener(message);
            // C3f: keep the schema-gate refusals distinct (startup prints them; exit = the generic failure code 1).
            err = store                                                           ? Error::Ok
                  : message.find("SchemaUpgradeRequired") != std::string::npos ? Error::SchemaUpgradeRequired
                  : message.find("SchemaTooNew") != std::string::npos          ? Error::SchemaTooNew
                  // R-34: a busy lock (capped-open refusal LockBusy, PG 55P03 on S) stays LockBusy, not Io.
                  : message.find("LockBusy") != std::string::npos              ? Error::LockBusy
                                                                                 : Error::Io;
        } else {
            // R-07 L2: no raw fallback. Every store comes from an opener (production: StoreFactory capped opens).
            err = Error::InvalidInput;
        }
        // Schema16 E3: the store must run the configured profile (never a silent Legacy store under Exp16 or the
        // reverse); a mismatch closes the store before any request.
        if (store && store->ExpProfile() != cfg_.expProfile) {
            store.reset();
            err = Error::Io;
        }
    } catch (...) {
        store.reset();
        err = Error::Io;
    }
    {
        std::lock_guard<std::mutex> lk(openMu);
        openErr = err;
        if (store) schemaVersion_ = store->SchemaVersion();
        opened = true;
        // Notify under the lock: Start() owns openCv on its stack and may destroy it as soon as it can lock.
        openCv.notify_all();
    }
    if (!store) return;
    IGameStore& db = *store;
    using Clock = std::chrono::steady_clock;
    const auto renewEvery = std::chrono::milliseconds(cfg_.leaseRenewMs ? cfg_.leaseRenewMs : cfg_.characterLeaseTtlMs / 3 + 1);
    auto nextRenew = Clock::now() + renewEvery;
    const bool purgeOn = cfg_.ticketPurgeIntervalMs != 0;
    const auto purgeEvery = std::chrono::milliseconds(purgeOn ? cfg_.ticketPurgeIntervalMs : 1);
    auto nextPurge = Clock::now() + purgeEvery;

    for (;;) {
        if (LeasesOn() && Clock::now() >= nextRenew) {
            RenewLeases(db);  // worker thread: never blocks the game tick
            nextRenew = Clock::now() + renewEvery;
        }
        // Starvation bound: a pass overdue by a full extra interval runs even with requests queued.
        if (purgeOn && Clock::now() >= nextPurge + purgeEvery) {
            PurgeTickets(db);
            nextPurge = Clock::now() + purgeEvery;
        }
        Request req;
        bool purgeDue = false;
        {
            std::unique_lock<std::mutex> lk(mu_);
            const bool timed = LeasesOn() || purgeOn;
            auto until = LeasesOn() ? nextRenew : nextPurge;
            if (LeasesOn() && purgeOn && nextPurge < until) until = nextPurge;
            // Lane loginpool: a stop waits for outstanding KDF jobs (their DB half is still to come).
            if (timed)
                cv_.wait_until(lk, until, [&] { return (stop_ && hashPending_ == 0) || !queue_.empty(); });
            else
                cv_.wait(lk, [&] { return (stop_ && hashPending_ == 0) || !queue_.empty(); });
            if (queue_.empty()) {
                if (stop_ && hashPending_ == 0) return;  // stop requested and fully drained
                if (stop_) continue;                      // stop: KDF jobs still outstanding
                // Idle: low-priority purge if due (queued requests always go first), else renewal due.
                if (!purgeOn || Clock::now() < nextPurge) continue;
                purgeDue = true;
            } else {
                req = std::move(queue_.front());
                queue_.pop_front();
                busy_ = true;
            }
        }
        if (purgeDue) {
            PurgeTickets(db);  // not a request: Flush does not wait for it, posts are never refused by it
            nextPurge = Clock::now() + purgeEvery;
            continue;
        }
        Reply rep;
        try {
            deferReply_ = false;
            rep = Process(db, req);
        } catch (...) {
            deferReply_ = false;
            rep = Reply();
            rep.kind = req.kind;
            rep.ticket = req.ticket;
            rep.error = Error::Io;
            rep.character.id = req.rec.id;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!deferReply_) replies_.push_back(std::move(rep));  // deferred: the pool job queues the DB half
            busy_ = false;
            if (queue_.empty()) idleCv_.notify_all();
        }
        deferReply_ = false;
    }
}

// ---------------- Lane loginpool: split password auth on the hash pool ----------------

const std::string& PersistenceService::DummyHash(uint32_t iters)
{
    // Same purpose as AccountRepo's dummy hash: unknown users / invalid names cost one full verify (no username
    // enumeration by timing). Built once per service at the store's work factor; call_once retries after a throw.
    std::call_once(dummyOnce_, [&] { dummyHash_ = crypto::HashPassword("dummy-password-for-timing", iters); });
    return dummyHash_;
}

void PersistenceService::LoginKdf(Request& fin, const std::string& password, const IGameStore::LoginLookup& look,
                                  uint32_t iters, const std::string& dummy)
{
    // Exactly AccountRepo::VerifyLogin's KDF decisions (constant-time compare inside crypto::VerifyPassword).
    if (!look.found) {
        crypto::VerifyPassword(password, dummy);
        fin.authError = Error::InvalidCredentials;
        return;
    }
    if (!crypto::VerifyPassword(password, look.hash)) {
        fin.authError = Error::InvalidCredentials;
        return;
    }
    fin.account = look.id;
    fin.c = look.hash;
    fin.b.clear();
    if (crypto::NeedsRehash(look.hash, iters)) fin.b = crypto::HashPassword(password, iters);
}

std::string PersistenceService::AuthKey(const std::string& username)
{
    std::string k = username;
    for (auto& ch : k)
        if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
    return k;
}

bool PersistenceService::ParkIfAuthBusy(Request& r)
{
    auto it = authBusy_.find(AuthKey(r.a));
    if (it == authBusy_.end()) return false;
    parked_.push_back(std::move(r));
    return true;
}

void PersistenceService::ReleaseAuthKey(const std::string& username)
{
    const std::string key = AuthKey(username);
    auto it = authBusy_.find(key);
    if (it == authBusy_.end()) return;
    if (--it->second > 0) return;
    authBusy_.erase(it);
    // Re-queue this name's parked requests at the FRONT, in their original order (they arrived before anything queued
    // now). Called while busy_ is set, so Flush cannot observe the gap.
    std::vector<Request> again;
    for (auto p = parked_.begin(); p != parked_.end();) {
        if (AuthKey(p->a) == key) { again.push_back(std::move(*p)); p = parked_.erase(p); }
        else ++p;
    }
    if (again.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    queue_.insert(queue_.begin(), std::make_move_iterator(again.begin()), std::make_move_iterator(again.end()));
}

void PersistenceService::FinishLogin(IGameStore& db, Reply& rep, const Request& fin)
{
    if (fin.authError != Error::Ok) { rep.error = fin.authError; return; }
    if (!fin.b.empty()) {
        // Rehash CAS (S3 / C3a.1): best effort; only OwnershipLost fails the login, as in VerifyLogin.
        auto u = db.ReplacePasswordHash(fin.account, fin.c, fin.b);
        if (!u && u.error() == Error::OwnershipLost) { rep.error = Error::OwnershipLost; return; }
    }
    rep.error = Error::Ok;
    rep.account = fin.account;
    auto gm = db.LoadGmLevel(rep.account);  // fail-closed: any error -> not a GM
    rep.gmLevel = gm ? gm.value() : 0;
}

bool PersistenceService::SubmitAuthJob(Request fin, std::string password, IGameStore::LoginLookup look, uint32_t iters,
                                       bool reg)
{
    fin.authStage = 1;
    fin.b.clear();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ++hashPending_;
    }
    auto job = [this, fin = std::move(fin), password = std::move(password), look = std::move(look), iters, reg]() mutable {
        try {
            if (reg)
                fin.b = crypto::HashPassword(password, iters);
            else
                LoginKdf(fin, password, look, iters, look.found ? std::string() : DummyHash(iters));
        } catch (...) {  // crypto backend failure: fail closed
            fin.authError = Error::Io;
            fin.b.clear();
        }
        ++hashJobs_;
        FinishAuthJob(std::move(fin));
    };
    if (hashPool_ && hashPool_->Submit(std::move(job))) return true;
    std::lock_guard<std::mutex> lk(mu_);
    --hashPending_;
    return false;
}

void PersistenceService::FinishAuthJob(Request fin)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        // Not a new request: inflight_ already counts it and a stop never refuses it (the reply is owed).
        queue_.push_back(std::move(fin));
        --hashPending_;
    }
    cv_.notify_one();
    idleCv_.notify_all();
}

void PersistenceService::PurgeTickets(IGameStore& db)
{
    Error e = Error::Io;
    size_t n = 0;
    try {
        auto r = db.PurgeTransferTickets(cfg_.ticketPurgeLimit);
        e = r.error();
        if (r) n = r.value();
    } catch (...) {
        e = Error::Io;
    }
    purgedRows_ += n;
    if (e != Error::Ok) purgeFailures_++;
    purgeLastError_ = e;
    purgePasses_++;  // last: a reader seeing the new pass count also sees its rows / error
}

void PersistenceService::LoadGuild(IGameStore& store, Reply& rep, GuildId g)
{
    auto loaded = store.LoadGuild(g);
    rep.guildExists = loaded.ok();
    // Only NotFound means absence; any other failure leaves the guild state unknown.
    if (!loaded && loaded.error() != Error::NotFound) rep.guildError = loaded.error();
    if (loaded) rep.guild = std::move(loaded.value());
}

// Legacy unfenced mode only: same rules as the fenced DAL (GameStore.h), checked from a fresh DB read. Without
// leases there is one process and one worker, so no other guild write can interleave between check and write.
Error PersistenceService::UnfencedGuildAdminCheck(IGameStore& store, GuildId g, CharacterId actor, CharacterId target,
                                                  bool transfer, GuildRank rank)
{
    if (!transfer && rank != GuildRank::Member && rank != GuildRank::Officer) return Error::InvalidInput;
    auto loaded = store.LoadGuild(g);
    if (!loaded) return loaded.error();
    const GuildRecord& rec = loaded.value();
    bool actorLeader = false, targetMember = false;
    for (const auto& m : rec.members) {
        if (m.characterId == actor && m.rank == GuildRank::Leader && rec.leaderId == actor) actorLeader = true;
        if (m.characterId == target) targetMember = true;
    }
    if (!actorLeader || actor == target) return Error::NotAuthorized;
    if (!targetMember) return Error::NotInGuild;
    return Error::Ok;
}

Error PersistenceService::UnfencedGuildKickCheck(IGameStore& store, GuildId g, CharacterId actor, CharacterId target)
{
    auto loaded = store.LoadGuild(g);
    if (!loaded) return loaded.error();
    int actorRank = -1, targetRank = -1;
    for (const auto& m : loaded.value().members) {
        if (m.characterId == actor) actorRank = int(m.rank);
        if (m.characterId == target) targetRank = int(m.rank);
    }
    return GuildKickDecision(actorRank, targetRank, actor == target);
}

void PersistenceService::LoadGuildOf(IGameStore& store, Reply& rep, CharacterId c)
{
    auto g = store.FindGuildByCharacter(c);
    if (!g) {
        if (g.error() != Error::NotInGuild) rep.guildError = g.error();  // unknown, not "no guild"
        return;
    }
    rep.guildId = g.value();
    LoadGuild(store, rep, rep.guildId);
}

Reply PersistenceService::Process(IGameStore& db, Request& r)
{
    Reply rep;
    rep.kind = r.kind;
    rep.ticket = r.ticket;
    switch (r.kind) {
    case Reply::Kind::Register: {
        if (r.authStage == 1) {  // lane loginpool: DB half after the pool hashed the password
            // Release first (also if the DB half throws): unparked requests run only after this one returns.
            ReleaseAuthKey(r.a);
            if (r.authError != Error::Ok) rep.error = r.authError;
            else {
                auto res = db.CreateAccountWithHash(r.a, r.b);
                rep.error = res.error();
                if (res) rep.account = res.value();
            }
            break;
        }
        if (db.SupportsSplitAuth()) {
            if (ParkIfAuthBusy(r)) { deferReply_ = true; break; }
            // Same validation as AccountRepo::Create, before any KDF work.
            if (!rules::ValidIdent(r.a, 3, 31) || r.b.size() < 6 || r.b.size() > 63) { rep.error = Error::InvalidInput; break; }
            std::string pw = r.b;
            if (SubmitAuthJob(r, std::move(pw), {}, db.KdfIterations(), true)) { ++authBusy_[AuthKey(r.a)]; deferReply_ = true; break; }
            ++hashFallbacks_;
        }
        auto res = db.CreateAccount(r.a, r.b);
        rep.error = res.error();
        if (res) rep.account = res.value();
        break;
    }
    case Reply::Kind::Login: {
        if (r.authStage == 1) {  // lane loginpool: DB half after the pool KDF
            ReleaseAuthKey(r.a);  // first: see Register
            FinishLogin(db, rep, r);
            break;
        }
        if (db.SupportsSplitAuth()) {
            if (ParkIfAuthBusy(r)) { deferReply_ = true; break; }
            IGameStore::LoginLookup look;  // over-long password: treated as unknown user (dummy verify), as VerifyLogin
            if (r.b.size() <= 63) {
                auto l = db.LookupLogin(r.a);  // invalid username -> found = false
                if (!l) { rep.error = l.error(); break; }
                look = std::move(l.value());
            }
            const uint32_t iters = db.KdfIterations();
            std::string pw = r.b;
            if (SubmitAuthJob(r, std::move(pw), look, iters, false)) { ++authBusy_[AuthKey(r.a)]; deferReply_ = true; break; }
            ++hashFallbacks_;  // pool full: same KDF on this worker (slower, never refused)
            Request fin = r;
            try {
                LoginKdf(fin, r.b, look, iters, look.found ? std::string() : DummyHash(iters));
            } catch (...) {
                rep.error = Error::Io;
                break;
            }
            FinishLogin(db, rep, fin);
            break;
        }
        auto res = db.VerifyLogin(r.a, r.b);
        rep.error = res.error();
        if (res) {
            rep.account = res.value();
            auto gm = db.LoadGmLevel(rep.account);  // fail-closed: any error -> not a GM
            rep.gmLevel = gm ? gm.value() : 0;
        }
        break;
    }
    case Reply::Kind::SelectOrCreate: {
        rep.account = r.account;
        auto list = db.ListCharacters(r.account);
        if (!list) { rep.error = list.error(); break; }
        CharacterId id = 0;
        for (const auto& c : list.value())
            if (EqualsNoCase(c.name, r.a)) { id = c.id; break; }
        if (id == 0) {
            // Leases on: create on behalf of this node, so an enforcing store refuses (Unregistered) before writing.
            auto created = LeasesOn() ? db.CreateCharacterAs(r.account, r.a, r.classId, cfg_.node)
                                      : db.CreateCharacter(r.account, r.a, r.classId);
            if (!created) { rep.error = created.error(); break; }
            id = created.value();
            rep.created = true;
        }
        if (LeasesOn()) {
            // The lease is acquired BEFORE loading: the loaded row is then the one only this process may write.
            const SteadyTime start = std::chrono::steady_clock::now();
            auto lease = db.AcquireCharacterLease(id, cfg_.node, cfg_.characterLeaseTtlMs);
            if (!lease) { rep.error = lease.error(); rep.character.id = id; break; }
            Grant(id, lease.value().epoch, start, lease.value());
            rep.leaseEpoch = lease.value().epoch;
        }
        auto loaded = db.LoadCharacter(id);
        rep.error = loaded.error();
        if (!loaded) {
            CharacterFence f;
            if (FenceOf(id, f) == Error::Ok) db.ReleaseCharacterLease(f);  // best effort; otherwise it expires by TTL
            DropLease(id);
            break;
        }
        rep.character = std::move(loaded.value());
        LoadGuildOf(db, rep, id);
        break;
    }
    case Reply::Kind::GuildCreate: {
        rep.character.id = r.rec.id;
        rep.character.name = r.rec.name;
        rep.goldDelta = r.amount;
        Result<GuildId> created = Error::NotOwner;
        CharacterFence f;
        if (!LeasesOn())
            created = db.SaveCharacterAndCreateGuild(r.rec, r.a);  // atomic: both or neither
        else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok)
            created = fe;
        else
            created = FencedWithRetry<GuildId>(db, f, Canonical(r.kind, r.rec, 0, r.a, r.amount, 0),
                [&](const CharacterFence& ff) { return db.SaveCharacterAndCreateGuild(r.rec, r.a, ff); });  // fenced, atomic
        if (created.error() == Error::NotOwner || created.error() == Error::LeaseExpired) DropLease(r.rec.id);
        rep.error = created.error();
        if (created) {
            rep.guildId = created.value();
            LoadGuild(db, rep, rep.guildId);
        }
        break;
    }
    case Reply::Kind::GuildJoin: {
        rep.character.id = r.rec.id;
        rep.guildId = r.guild;
        CharacterFence f;
        rep.target = r.target;  // inviter (0 = public join)
        const CharacterId inviter = r.target;
        if (!LeasesOn())
            rep.error = (inviter ? db.JoinGuildViaInvite(r.guild, r.rec.id, inviter, r.maxMembers)
                                 : db.AddGuildMember(r.guild, r.rec.id, r.maxMembers)).error();
        else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) rep.error = fe;
        else rep.error = FencedWithRetry<Unit>(db, f, Canonical(r.kind, IdOnly(r.rec.id), r.guild, {}, int64_t(r.maxMembers), inviter),
                 [&](const CharacterFence& ff) {
                     return inviter ? db.JoinGuildViaInvite(r.guild, r.rec.id, inviter, r.maxMembers, ff)
                                    : db.AddGuildMember(r.guild, r.rec.id, r.maxMembers, ff);
                 }).error();  // the joiner is the actor
        if (LeasesOn() && (rep.error == Error::NotOwner || rep.error == Error::LeaseExpired)) DropLease(r.rec.id);
        LoadGuild(db, rep, r.guild);
        break;
    }
    case Reply::Kind::GuildLeave: {
        rep.character.id = r.rec.id;
        rep.guildId = r.guild;
        CharacterFence f;
        if (!LeasesOn()) rep.error = db.RemoveGuildMember(r.guild, r.rec.id).error();
        else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) rep.error = fe;
        else rep.error = FencedWithRetry<Unit>(db, f, Canonical(r.kind, IdOnly(r.rec.id), r.guild, {}, 0, 0),
                 [&](const CharacterFence& ff) { return db.RemoveGuildMember(r.guild, r.rec.id, ff); }).error();  // the leaver is the actor
        if (LeasesOn() && (rep.error == Error::NotOwner || rep.error == Error::LeaseExpired)) DropLease(r.rec.id);
        LoadGuild(db, rep, r.guild);
        break;
    }
    case Reply::Kind::GuildSetRank:
    case Reply::Kind::GuildTransferLeader: {
        const bool transfer = r.kind == Reply::Kind::GuildTransferLeader;
        rep.character.id = r.rec.id;  // the actor
        rep.guildId = r.guild;
        rep.target = r.target;
        CharacterFence f;
        if (!LeasesOn()) {
            rep.error = UnfencedGuildAdminCheck(db, r.guild, r.rec.id, r.target, transfer, r.rank);
            if (rep.error == Error::Ok)
                rep.error = transfer ? db.TransferGuildLeader(r.guild, r.target).error()
                                     : db.SetGuildRank(r.guild, r.target, r.rank).error();
        } else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) {
            rep.error = fe;
        } else {
            rep.error = FencedWithRetry<Unit>(db, f, Canonical(r.kind, IdOnly(r.rec.id), r.guild, {}, r.target, int64_t(r.rank)),
                [&](const CharacterFence& ff) {
                    return transfer ? db.TransferGuildLeader(r.guild, r.target, ff)
                                    : db.SetGuildRank(r.guild, r.target, r.rank, ff);  // authorizes in-tx
                }).error();
        }
        if (LeasesOn() && (rep.error == Error::NotOwner || rep.error == Error::LeaseExpired)) DropLease(r.rec.id);
        LoadGuild(db, rep, r.guild);
        break;
    }
    case Reply::Kind::GuildKick: {
        rep.character.id = r.rec.id;  // the actor
        rep.guildId = r.guild;
        rep.target = r.target;
        CharacterFence f;
        if (!LeasesOn()) {
            rep.error = UnfencedGuildKickCheck(db, r.guild, r.rec.id, r.target);
            if (rep.error == Error::Ok) rep.error = db.RemoveGuildMember(r.guild, r.target).error();
        } else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) {
            rep.error = fe;
        } else {
            rep.error = FencedWithRetry<Unit>(db, f, Canonical(r.kind, IdOnly(r.rec.id), r.guild, {}, r.target, 0),
                [&](const CharacterFence& ff) { return db.KickGuildMember(r.guild, r.target, ff); }).error();  // in-tx auth
        }
        if (LeasesOn() && (rep.error == Error::NotOwner || rep.error == Error::LeaseExpired)) DropLease(r.rec.id);
        LoadGuild(db, rep, r.guild);
        break;
    }
    case Reply::Kind::AddGold: {
        rep.character.id = r.rec.id;
        rep.goldDelta = r.amount;
        rep.error = db.AddGold(r.rec.id, r.amount).error();
        break;
    }
    case Reply::Kind::Reload: {
        auto loaded = db.LoadCharacter(r.rec.id);
        rep.error = loaded.error();
        if (loaded) rep.character = std::move(loaded.value());
        rep.character.id = r.rec.id;
        if (!loaded) break;
        // Guild membership is part of the authoritative state. A guild read failure fails the whole reload (the
        // caller retries) instead of reporting "not in a guild".
        auto g = db.FindGuildByCharacter(r.rec.id);
        if (!g) {
            if (g.error() != Error::NotInGuild) rep.error = g.error();
            break;
        }
        auto guild = db.LoadGuild(g.value());
        if (!guild) {
            if (guild.error() != Error::NotFound) rep.error = guild.error();  // NotFound: disbanded meanwhile
            break;
        }
        rep.guildId = g.value();
        rep.guildExists = true;
        rep.guild = std::move(guild.value());
        break;
    }
    case Reply::Kind::Release: {
        rep.character.id = r.rec.id;
        if (r.expectEpoch != 0) {
            auto held = leases_.find(r.rec.id);
            if (held == leases_.end() || held->second != r.expectEpoch) { rep.error = Error::NotOwner; break; }  // not ours
        }
        CharacterFence f;
        const Error fe = FenceOf(r.rec.id, f);
        DropLease(r.rec.id);  // stop renewing even if the release outcome is unknown (then it expires)
        if (fe == Error::Ok) rep.error = db.ReleaseCharacterLease(f).error();
        break;
    }
    case Reply::Kind::LeaseLost:
        break;  // never posted; produced by RenewLeases
    case Reply::Kind::LookupCharacterByName:
    case Reply::Kind::LookupCharacterNames: {
        // Read-only: the requester is revalidated by the game thread on reply (ticket echoed unchanged).
        bool stopping;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopping = stop_;
        }
        if (r.kind == Reply::Kind::LookupCharacterByName) rep.lookupName = r.a;
        else rep.lookupIds = r.ids;
        if (stopping) {  // shutting down: drained without touching the DB
            rep.error = Error::Io;
            break;
        }
        if (r.kind == Reply::Kind::LookupCharacterByName) {
            auto res = db.LookupCharacterIdByName(r.a);
            rep.error = res.error();
            if (res) rep.lookup = res.value();
        } else {
            auto res = db.LookupCharacterNames(r.ids);
            rep.error = res.error();
            if (res) rep.names = std::move(res.value());
        }
        break;
    }
    case Reply::Kind::TransferCharacterMap: {
        rep.character.id = r.rec.id;
        rep.character.name = r.rec.name;
        rep.transferMap = r.targetMap;
        rep.transferX = r.x;
        rep.transferY = r.y;
        CharacterFence f;
        if (!LeasesOn()) {
            // Legacy single process: no lease to release; an unfenced save of the moved record.
            if (!ValidTransferTarget(r.targetMap, r.x, r.y)) { rep.error = Error::InvalidInput; break; }
            CharacterRecord moved = r.rec;
            moved.mapId = int32_t(r.targetMap);
            moved.x = r.x;
            moved.y = r.y;
            rep.error = db.SaveCharacter(moved).error();
            break;
        }
        if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) {
            rep.error = fe;  // nothing written
            if (fe == Error::NotOwner || fe == Error::LeaseExpired) DropLease(r.rec.id);
            break;
        }
        uint32_t xb = 0, yb = 0;
        std::memcpy(&xb, &r.x, sizeof xb);
        std::memcpy(&yb, &r.y, sizeof yb);
        // Fingerprint: the whole record (incl. inventory, gold, data_version) + target map + exact position bits.
        bool fenceAfterIo = false;
        CharacterOp op;
        auto res = FencedWithRetry<Unit>(db, f, Canonical(r.kind, r.rec, 0, {}, int64_t(r.targetMap),
                                                          int64_t((uint64_t(xb) << 32) | yb)),
            [&](const CharacterFence& ff) { return db.TransferCharacterMap(r.rec, ff, r.targetMap, r.x, r.y); },
            &fenceAfterIo, &op);
        rep.error = res.error();
        if (res && db.LastOpApplied().alreadyApplied) rep.transferAlreadyApplied = true;
        if (fenceAfterIo) {
            // An earlier attempt may have committed (its release made the retry's fence stale). The only receipt is
            // the durable op ring entry of THIS op id; the row contents are never evidence (another op can end at
            // the same map and position).
            auto receipt = op.Empty() ? Result<AppliedOpLookup>(Error::Io) : db.LookupAppliedOp(r.rec.id, op.opId);
            if (!receipt) {
                rep.error = Error::Io;  // still unknown
            } else if (receipt.value().found) {
                if (receipt.value().fingerprint == op.fingerprint) {
                    rep.error = Error::Ok;
                    rep.transferAlreadyApplied = true;
                    ++opReplays_;
                } else {
                    rep.error = Error::OpConflict;
                }
            } else if (receipt.value().ringSize >= kAppliedOpsPerCharacter) {
                rep.error = Error::Io;  // the receipt may have been evicted: unknown, never guessed
            }
            // else: never applied (no eviction happened) -> the fence error stays
        }
        // Released (Ok), maybe released (Io) or lost: this fence is never used again by this worker.
        if (rep.error == Error::Ok || rep.error == Error::Io || rep.error == Error::NotOwner ||
            rep.error == Error::LeaseExpired)
            DropLease(r.rec.id);
        break;
    }
    case Reply::Kind::IssueTransferTicket: {
        rep.character.id = r.rec.id;
        rep.character.name = r.rec.name;
        rep.transferDest = r.dest;
        rep.transferMap = r.dest.map;
        rep.transferX = r.x;
        rep.transferY = r.y;
        CharacterFence f;
        if (!LeasesOn()) { rep.error = Error::InvalidInput; break; }  // a ticket needs the fenced lease handoff
        if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) {
            rep.error = fe;  // nothing written
            if (fe == Error::NotOwner || fe == Error::LeaseExpired) DropLease(r.rec.id);
            break;
        }
        // Drawn ONCE for this logical transfer; every retry below reuses them unchanged.
        TransferTicketIssue issue;
        std::array<uint8_t, kTransferSecretBytes> secret{};
        try {
            const crypto::Bytes id = crypto::RandomBytes(kTransferIdBytes);
            const crypto::Bytes sec = crypto::RandomBytes(kTransferSecretBytes);
            std::memcpy(issue.transferId.data(), id.data(), kTransferIdBytes);
            std::memcpy(secret.data(), sec.data(), kTransferSecretBytes);
            const crypto::Bytes hash = crypto::Sha256(secret.data(), secret.size());
            std::memcpy(issue.ticketHash.data(), hash.data(), kTransferHashBytes);
        } catch (const crypto::CryptoError&) {
            rep.error = Error::Io;  // nothing attempted; the lease is still held
            break;
        }
        issue.destination = r.dest;
        issue.x = r.x;
        issue.y = r.y;
        issue.ttlMs = kTransferTicketTtlMs;
        uint32_t xb = 0, yb = 0;
        std::memcpy(&xb, &r.x, sizeof xb);
        std::memcpy(&yb, &r.y, sizeof yb);
        // Fingerprint: whole record + transfer id + ticket hash + logical destination + ttl + exact position bits.
        std::string extra(reinterpret_cast<const char*>(issue.transferId.data()), kTransferIdBytes);
        extra.append(reinterpret_cast<const char*>(issue.ticketHash.data()), kTransferHashBytes);
        PutU64(extra, r.dest.world);
        PutU64(extra, r.dest.region);
        PutU64(extra, issue.ttlMs);
        bool fenceAfterIo = false;
        CharacterOp op;
        auto res = FencedWithRetry<Unit>(db, f, Canonical(r.kind, r.rec, 0, extra, int64_t(r.dest.map),
                                                          int64_t((uint64_t(xb) << 32) | yb)),
            [&](const CharacterFence& ff) { return db.IssueTransferTicket(r.rec, ff, issue); }, &fenceAfterIo, &op);
        rep.error = res.error();
        if (res) {
            if (db.LastOpApplied().alreadyApplied) rep.transferAlreadyApplied = true;
            rep.transferResultVersion = db.LastOpApplied().dataVersion;
        }
        if (fenceAfterIo) {
            // Exact receipt: the transfer row of THIS random id (never the character's map or position).
            auto receipt = db.LookupTransferReceipt(issue.transferId);
            if (!receipt) {
                rep.error = Error::Io;  // still unknown
            } else if (receipt.value().found) {
                if (!op.Empty() && receipt.value().characterId == r.rec.id && receipt.value().opId == op.opId &&
                    receipt.value().fingerprint == op.fingerprint) {
                    rep.error = Error::Ok;
                    rep.transferAlreadyApplied = true;
                    rep.transferResultVersion = receipt.value().resultDataVersion;
                    ++opReplays_;
                } else {
                    rep.error = Error::OpConflict;
                }
            }
            // else: no row with this unique id (receipts outlive the retry window) -> never committed, fence error stays
        }
        if (rep.error == Error::Ok) {
            rep.transferId = issue.transferId;
            rep.transferSecret = secret;  // the one and only copy that leaves the worker
        }
        std::fill(secret.begin(), secret.end(), uint8_t(0));
        if (rep.error == Error::Ok || rep.error == Error::Io || rep.error == Error::NotOwner ||
            rep.error == Error::LeaseExpired)
            DropLease(r.rec.id);
        break;
    }
    case Reply::Kind::ClaimTransferTicket: {
        rep.transferDest = r.dest;
        if (!LeasesOn()) { rep.error = Error::InvalidInput; std::fill(r.secret.begin(), r.secret.end(), uint8_t(0)); break; }
        TransferClaim claim;
        claim.clientAttempt = r.attempt;
        claim.destination = r.dest;
        try {
            const crypto::Bytes hash = crypto::Sha256(r.secret.data(), r.secret.size());
            std::memcpy(claim.ticketHash.data(), hash.data(), kTransferHashBytes);
        } catch (const crypto::CryptoError&) {
            rep.error = Error::Io;
        }
        std::fill(r.secret.begin(), r.secret.end(), uint8_t(0));
        if (rep.error != Error::Ok) break;
        const SteadyTime start = std::chrono::steady_clock::now();
        auto res = db.ClaimTransferTicket(claim, cfg_.node, cfg_.characterLeaseTtlMs);
        if (!res) { rep.error = res.error(); break; }
        const TransferClaimResult& c = res.value();
        Grant(c.characterId, c.lease.epoch, start, c.lease);
        rep.transferId = c.transferId;
        rep.account = c.account;
        rep.leaseEpoch = c.lease.epoch;
        rep.transferAlreadyClaimed = c.alreadyClaimed;
        {
            auto gm = db.LoadGmLevel(c.account);  // fail-closed: any error -> not a GM
            rep.gmLevel = gm ? gm.value() : 0;
        }
        auto loaded = db.LoadCharacter(c.characterId);
        rep.error = loaded.error();
        if (!loaded) {
            CharacterFence f;
            if (FenceOf(c.characterId, f) == Error::Ok) db.ReleaseCharacterLease(f);  // best effort, else TTL
            DropLease(c.characterId);
            rep.character.id = c.characterId;
            break;
        }
        rep.character = std::move(loaded.value());
        break;
    }
    case Reply::Kind::FinalizeTransferClaim: {
        rep.character.id = r.rec.id;
        rep.transferId = r.transferId;
        CharacterFence f;
        if (!LeasesOn()) rep.error = Error::InvalidInput;
        else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok) rep.error = fe;
        else rep.error = db.FinalizeTransferClaim(r.transferId, r.attempt, f).error();
        if (LeasesOn() && (rep.error == Error::NotOwner || rep.error == Error::LeaseExpired)) DropLease(r.rec.id);
        break;
    }
    case Reply::Kind::Save: {
        CharacterFence f;
        if (!LeasesOn())
            rep.error = db.SaveCharacter(r.rec).error();
        else if (Error fe = FenceOf(r.rec.id, f); fe != Error::Ok)
            rep.error = fe;  // lease lost, abandoned, past the local deadline or never held: nothing is written
        else
            rep.error = FencedWithRetry<Unit>(db, f, Canonical(r.kind, r.rec, 0, {}, 0, 0),
                [&](const CharacterFence& ff) { return db.SaveCharacter(r.rec, ff); }).error();
        if (LeasesOn() && (rep.error == Error::NotOwner || rep.error == Error::LeaseExpired)) DropLease(r.rec.id);
        rep.character.id = r.rec.id;
        rep.character.name = r.rec.name;
        if (rep.error == Error::Ok) rep.character.townDeliveredOps = r.rec.townDeliveredOps;  // lane outbox: now durable
        break;
    }
    }
    return rep;
}

} // namespace mmo::persist
