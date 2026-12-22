#include "WorldService.h"

#include <cmath>

#include "WorldAuthority.h"
#include "RegionStandby.h"
#include "Platform.h"
#include "WorldStoreCommon.h"  // kMaxHpBatch

#include <algorithm>
#include <cstdio>
#include <exception>

namespace mmo::core {

using store::WErr;

namespace {
template <typename T> bool IsOk(const store::WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> WErr ErrOf(const store::WResult<T>& r) { return IsOk(r) ? WErr::Ok : std::get<WErr>(r); }
} // namespace

uint64_t WorldService::NowMs() { return mmo::platform::NowMs(); }

uint64_t WorldService::LeaseNowMs() const { return cfg_.leaseClock ? cfg_.leaseClock() : mmo::platform::NowMs(); }

bool WorldService::LeaseUsableNow() const
{
    return world::LeaseUsable(lost_.load(), LeaseNowMs(), deadlineMs_.load(), cfg_.marginMs);
}

void WorldService::SetDeadline(uint64_t callStartMs, const store::Lease& l)
{
    const int64_t remaining = l.expiresAtMs > l.dbNowMs ? l.expiresAtMs - l.dbNowMs : 0;
    deadlineMs_.store(callStartMs + uint64_t(remaining));
}

world::WorldAuthoritySnapshot WorldService::GetAuthoritySnapshot() const
{
    world::WorldAuthoritySnapshot s;
    s.region = fence_.region;  // fence_ is immutable after Start
    s.ownerNode = fence_.owner.node;
    s.ownerBoot = fence_.owner.boot;
    s.ownerEpoch = fence_.epoch;
    const bool registered = static_cast<bool>(cfg_.proofOpener);
    world::RegistrationHealth reg;
    if (registered) {
        if (cfg_.registrationHealth) reg = cfg_.registrationHealth();
        else reg.failed = true;
    }
    const uint64_t worldUntil = world::UsableDeadline(deadlineMs_.load(), cfg_.marginMs);
    s.validUntilMs = world::AuthorityValidUntil(worldUntil, registered, reg);
    // Registered: the ready proof is only as good as its last SUCCESSFUL publication (a failed re-publish never
    // extends it), so the authority bound is also capped by the conservative local proof deadline.
    // Order matters: the publisher stores proofDeadlineMs_ BEFORE proofActive_ (seq_cst), so load active FIRST and
    // use only this captured value; active => the deadline loaded next is at least that publication's.
    const bool proofActive = proofActive_.load();
    const uint64_t proofUntil = proofDeadlineMs_.load();
    if (registered && proofActive) s.validUntilMs = std::min(s.validUntilMs, proofUntil);
    const uint64_t now = LeaseNowMs();
    const bool regionReady = regionReady_.load();
    // Losses latch (never revived by a later renew / heartbeat Ok / MarkRegionReady).
    if (lost_.load() || stopped_.load() || proofRefused_.load() || (registered && reg.failed) ||
        (worldUntil != 0 && now >= worldUntil) || (registered && now >= reg.deadlineMs) ||
        (registered && proofActive && now >= proofUntil))
        authorityDown_.store(true);
    s.ready = !authorityDown_.load() && regionReady && worldUntil != 0 && now < s.validUntilMs &&
              (!registered || proofActive) && !proofRefused_.load();
    return s;
}

WorldService::StartResult WorldService::Start(const Config& cfg)
{
    StartResult res;
    if (!cfg.opener || cfg.node.node == 0 || cfg.node.boot == 0 || cfg.ttlMs == 0 || cfg.renewMs == 0 ||
        cfg.renewMs >= cfg.ttlMs || cfg.marginMs >= cfg.ttlMs || cfg.maxQueue == 0 || cfg.ioRetries < 0 ||
        cfg.hpFlushMs == 0 || cfg.hpBatchMax == 0 || cfg.hpBatchMax > store::detail::kMaxHpBatch || cfg.hpMaxDirty == 0 ||
        (cfg.standby && (!cfg.registrationHealth || !cfg.proofOpener || cfg.standbyPollMs == 0))) {
        res.error = WErr::InvalidInput;
        res.message = "invalid world service configuration";
        return res;
    }
    std::unique_ptr<WorldService> svc(new WorldService(cfg));
    try {
        std::string err;
        svc->store_ = cfg.opener(err);
        if (!svc->store_) {
            res.error = WErr::Io;
            res.message = "cannot open world store: " + err;
            return res;
        }
        store::Lease lease;
        uint64_t t0 = 0;
        if (cfg.standby) {
            if (!svc->StartStandby(res, lease, t0)) return res;
            svc->fence_ = {cfg.region, cfg.node, lease.epoch};
            svc->SetDeadline(t0, lease);
            svc->seq_.store(res.snapshot.lease.committedSeq);
            res.lease = lease;
            // Renew cadence anchored at the acquire, not at the end of catch-up.
            const uint64_t elapsed = svc->LeaseNowMs() - t0;
            svc->nextRenewMs_ = NowMs() + (cfg.renewMs > elapsed ? cfg.renewMs - elapsed : 0);
            svc->nextHpFlushMs_ = NowMs() + cfg.hpFlushMs;
            svc->worker_ = std::thread([p = svc.get()] { p->Run(); });
            res.service = std::move(svc);
            return res;
        }
        // Acquire. A lease still held by an earlier boot of this same node (crash/kill + restart) is waited for
        // until it expires by the DB clock; any other live owner refuses the start.
        const uint64_t waitUntil = NowMs() + cfg.ttlMs + 2000;
        for (;;) {
            t0 = svc->LeaseNowMs();
            auto acq = svc->store_->Acquire(cfg.region, cfg.node, cfg.ttlMs);
            if (IsOk(acq)) {
                lease = std::get<store::Lease>(acq);
                break;
            }
            const WErr e = ErrOf(acq);
            if (e != WErr::LeaseHeld) {
                res.error = e;
                res.message = std::string("region lease acquire failed: ") + store::ToString(e);
                return res;
            }
            auto cur = svc->store_->LoadRegion(cfg.region);
            const bool ownEarlierBoot = IsOk(cur) && std::get<store::RegionSnapshot>(cur).lease.owner.node == cfg.node.node &&
                                        std::get<store::RegionSnapshot>(cur).lease.owner.boot != cfg.node.boot;
            if (!ownEarlierBoot || NowMs() >= waitUntil) {
                res.error = WErr::LeaseHeld;
                if (IsOk(cur)) {
                    const auto& o = std::get<store::RegionSnapshot>(cur).lease.owner;
                    char buf[160];
                    std::snprintf(buf, sizeof buf, "region lease held by node %llu boot %016llx",
                                  (unsigned long long)o.node, (unsigned long long)o.boot);
                    res.message = buf;
                } else {
                    res.message = "region lease held by another owner";
                }
                return res;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }
        svc->fence_ = {cfg.region, cfg.node, lease.epoch};
        svc->SetDeadline(t0, lease);
        svc->seq_.store(lease.committedSeq);
        auto snap = svc->store_->LoadRegion(cfg.region);
        if (!IsOk(snap)) {
            res.error = ErrOf(snap);
            res.message = std::string("region read failed: ") + store::ToString(res.error);
            svc->store_->Release(svc->fence_);  // best effort; otherwise it expires by TTL
            return res;
        }
        res.snapshot = std::move(std::get<store::RegionSnapshot>(snap));
        svc->seq_.store(res.snapshot.lease.committedSeq);
        res.lease = lease;
        svc->nextRenewMs_ = NowMs() + cfg.renewMs;
        svc->nextHpFlushMs_ = NowMs() + cfg.hpFlushMs;
    } catch (const std::exception& ex) {
        res.error = WErr::Io;
        res.message = std::string("world store exception: ") + ex.what();
        return res;
    }
    svc->worker_ = std::thread([p = svc.get()] { p->Run(); });
    res.service = std::move(svc);
    return res;
}

// Standby mode of Start (startup thread, before the worker exists). The RegionStandby only ever sees the store as an
// IWorldReader; the single Acquire and the best-effort Release are the hooks below.
bool WorldService::StartStandby(StartResult& res, store::Lease& lease, uint64_t& t0)
{
    RegionStandby::Hooks h;
    h.reader = store_.get();  // IWorldStore -> IWorldReader (read-only view)
    h.region = cfg_.region;
    h.self = cfg_.node;
    h.pollMs = cfg_.standbyPollMs;
    h.acquire = [this, &t0]() {
        t0 = LeaseNowMs();
        return store_->Acquire(cfg_.region, cfg_.node, cfg_.ttlMs);
    };
    h.release = [this](const store::Lease& l) { store_->Release(store::Fence{cfg_.region, cfg_.node, l.epoch}); };
    h.registrationOk = [this] {
        const world::RegistrationHealth r = cfg_.registrationHealth();
        return !r.failed && LeaseNowMs() < r.deadlineMs;
    };
    h.stopRequested = cfg_.stopRequested;
    RegionStandby sb(std::move(h));
    RegionStandby::Result r = sb.Run();
    res.standbyExpiryObservedMs = r.expiryObservedMs;
    res.standbyAcquiredMs = r.acquiredMs;
    res.standbyReadyMs = r.readyMs;
    res.standbyTailedThrough = r.tailedThrough;
    if (r.state != RegionStandby::State::Ready) {
        res.error = r.state == RegionStandby::State::Stopped ? WErr::Io : WErr::NotOwner;
        res.standbyExitCode = r.exitCode;
        res.message = r.state == RegionStandby::State::Stopped ? std::string("standby stopped") : "standby fault: " + r.reason;
        return false;
    }
    lease = r.lease;
    res.snapshot = std::move(r.snapshot);
    return true;
}

WorldService::~WorldService() { Stop(false); }

void WorldService::Stop(bool release)
{
    stopped_.store(true);
    authorityDown_.store(true);  // no longer an authority (lease released or left to expire)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_) {
            // already stopping/stopped
        } else {
            stop_ = true;
            releaseOnStop_ = release;
        }
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool WorldService::Enqueue(Request r)
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || inflight_ >= cfg_.maxQueue) return false;
        ++inflight_;
        queue_.push_back(std::move(r));
    }
    cv_.notify_all();
    return true;
}

bool WorldService::PostAppend(uint64_t tag, const store::RequestId& id, std::vector<store::Event> events,
                              std::vector<store::EntityState> upserts)
{
    Request r;
    r.kind = Reply::Kind::Append;
    r.tag = tag;
    r.request = id;
    r.events = std::move(events);
    r.upserts = std::move(upserts);
    return Enqueue(std::move(r));
}

bool WorldService::PostKill(uint64_t tag, store::KillRequest k)
{
    Request r;
    r.kind = Reply::Kind::Kill;
    r.tag = tag;
    r.request = k.request;
    r.kill = std::move(k);
    return Enqueue(std::move(r));
}

bool WorldService::PostKillParty(uint64_t tag, store::KillPartyRequest k)
{
    Request r;
    r.kind = Reply::Kind::Kill;
    r.tag = tag;
    r.request = k.base.request;
    r.isParty = true;
    r.killParty = std::move(k);
    return Enqueue(std::move(r));
}

bool WorldService::PostPickup(uint64_t tag, store::PickupRequest p)
{
    Request r;
    r.kind = Reply::Kind::Pickup;
    r.tag = tag;
    r.request = p.request;
    r.pickup = std::move(p);
    return Enqueue(std::move(r));
}

bool WorldService::PostExpire(uint64_t tag, const store::RequestId& id, std::vector<store::ItemKey> items)
{
    Request r;
    r.kind = Reply::Kind::Expire;
    r.tag = tag;
    r.request = id;
    r.expire = std::move(items);
    return Enqueue(std::move(r));
}

bool WorldService::PostLoad(uint64_t tag)
{
    Request r;
    r.kind = Reply::Kind::Load;
    r.tag = tag;
    return Enqueue(std::move(r));
}

std::vector<WorldService::Reply> WorldService::DrainReplies()
{
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<Reply> out;
    out.swap(replies_);
    inflight_ -= out.size();
    return out;
}

void WorldService::Flush()
{
    std::unique_lock<std::mutex> lk(mu_);
    idleCv_.wait(lk, [&] { return (queue_.empty() && !busy_ && !hpNow_) || !worker_.joinable(); });
}

void WorldService::MarkMonsterHp(uint64_t entityId, uint64_t generation, int32_t hp, float x, float y)
{
    if (entityId == 0 || generation == 0 || hp < 1) return;
    // A bad coordinate would make the whole batch InvalidInput: drop it here.
    if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x) > store::detail::kMaxCoord ||
        std::fabs(y) > store::detail::kMaxCoord)
        return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_) return;
        auto it = hpDirty_.find(entityId);
        if (it == hpDirty_.end()) {
            if (hpDirty_.size() >= cfg_.hpMaxDirty) { ++hpDropped_; return; }
            wake = hpDirty_.empty();  // the worker may be sleeping until the next renew
            hpDirty_.emplace(entityId, store::MonsterHp{entityId, generation, hp, x, y});
        } else if (generation >= it->second.generation) {
            it->second.generation = generation;  // latest value of the newest life wins
            it->second.hp = hp;
            it->second.x = x;
            it->second.y = y;
        }
    }
    if (wake) cv_.notify_all();
}

void WorldService::CheckpointHpNow()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (stop_ || !worker_.joinable()) return;
        hpNow_ = true;
    }
    cv_.notify_all();
}

WorldService::HpStats WorldService::GetHpStats() const
{
    HpStats s;
    s.calls = hpCalls_.load();
    s.rowsWritten = hpRows_.load();
    s.failures = hpFailures_.load();
    s.dropped = hpDropped_.load();
    return s;
}

size_t WorldService::HpDirty() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return hpDirty_.size();
}

void WorldService::CheckpointHp(std::vector<store::MonsterHp> all)
{
    // Stable order (entity id) keeps the row lock order of concurrent writers deterministic.
    std::sort(all.begin(), all.end(), [](const store::MonsterHp& a, const store::MonsterHp& b) { return a.entityId < b.entityId; });
    for (size_t at = 0; at < all.size(); at += cfg_.hpBatchMax) {
        const size_t end = (std::min)(all.size(), at + cfg_.hpBatchMax);
        std::vector<store::MonsterHp> chunk(all.begin() + std::ptrdiff_t(at), all.begin() + std::ptrdiff_t(end));
        if (lost_.load() || !LeaseUsableNow()) {
            // Never write without a usable lease; the values are not kept (a new owner restarts from the DB).
            hpFailures_ += (all.size() - at + cfg_.hpBatchMax - 1) / cfg_.hpBatchMax;
            return;
        }
        for (int attempt = 0;; attempt++) {
            WErr e = WErr::Io;
            uint32_t rows = 0;
            try {
                auto r = store_->CheckpointMonsterHp(fence_, chunk);
                e = ErrOf(r);
                if (e == WErr::Ok) rows = std::get<uint32_t>(r);
            } catch (const std::exception&) {
                e = WErr::Io;
            }
            ++hpCalls_;
            if (e == WErr::Ok) {
                hpRows_ += rows;
                break;
            }
            if (e == WErr::Io && attempt < cfg_.ioRetries && LeaseUsableNow()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.ioRetryDelayMs));
                continue;  // idempotent: the same values again
            }
            ++hpFailures_;
            if (world::IsWorldLeaseLoss(e)) {
                lost_.store(true);
                std::printf("[WORLD] region lease LOST on HP checkpoint: %s\n", store::ToString(e));
                return;
            }
            std::printf("[WORLD] HP checkpoint of %zu monster(s) not written: %s\n", chunk.size(), store::ToString(e));
            if (e == WErr::Io) {
                // Outcome unknown: keep the values for the next checkpoint unless a newer mark arrived meanwhile.
                std::lock_guard<std::mutex> lk(mu_);
                for (const auto& h : chunk)
                    if (hpDirty_.size() < cfg_.hpMaxDirty || hpDirty_.count(h.entityId)) hpDirty_.emplace(h.entityId, h);
            }
            break;
        }
    }
}

size_t WorldService::Inflight() const
{
    std::lock_guard<std::mutex> lk(mu_);
    return inflight_;
}

bool WorldService::PostReadyProof(uint64_t registrationEpoch, uint64_t replayedThrough)
{
    Request r;
    r.kind = Reply::Kind::Proof;
    r.registrationEpoch = registrationEpoch;
    r.replayedThrough = replayedThrough;
    return Enqueue(std::move(r));
}

WErr WorldService::PublishProof(uint64_t registrationEpoch, uint64_t replayedThrough)
{
    if (!cfg_.proofOpener) return WErr::InvalidInput;
    if (!proof_) {
        std::string err;
        proof_ = cfg_.proofOpener(err);
        if (!proof_) {
            std::printf("[WORLD] ready proof: cannot open the registry store: %s\n", err.c_str());
            return WErr::Io;
        }
    }
    // Anchor at the START of the call (the DB proof expiry is <= its own now + ttlMs, never later than ours).
    // A re-publish (a previous proof exists) can never revive a proof whose usable deadline already elapsed:
    // checked here on the worker before AND after the RPC, independent of snapshot polling.
    const bool hadProof = proofActive_.load();
    const uint64_t prevDeadline = proofDeadlineMs_.load();
    const uint64_t t0 = LeaseNowMs();
    if (hadProof && t0 >= prevDeadline) {
        authorityDown_.store(true);
        return WErr::ExpiredLease;
    }
    const WErr e = proof_->PublishReadyProof(fence_, registrationEpoch, replayedThrough, cfg_.ttlMs);
    if (e == WErr::Ok && hadProof && LeaseNowMs() >= prevDeadline) {
        authorityDown_.store(true);  // Ok arrived after the old proof cutoff: never extend / revive
        return WErr::ExpiredLease;
    }
    if (e == WErr::Ok) {
        // Only a successful publication moves the proof deadline (store before proofActive_ for readers).
        proofDeadlineMs_.store(world::UsableDeadline(t0 + cfg_.ttlMs, cfg_.marginMs));
        if (cfg_.testHookProofDeadlineStored) cfg_.testHookProofDeadlineStored();
        proofEpoch_ = registrationEpoch;
        proofActive_ = true;
    } else if (e == WErr::NotOwner || e == WErr::StaleEpoch) {
        proofActive_ = false;
        proofRefused_ = true;
    }
    return e;
}

void WorldService::RenewNow()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        renewNow_ = true;
    }
    cv_.notify_all();
}

void WorldService::DoRenew()
{
    renewTicks_.fetch_add(1);
    if (lost_.load()) {
        // Fail-stop already latched: never renew again, but push the timer forward so Run() keeps draining the
        // queue (a stale nextRenewMs_ made the renew branch win every iteration: Flush/Stop livelock).
        nextRenewMs_ = NowMs() + cfg_.renewMs;
        return;
    }
    const uint64_t t0 = LeaseNowMs();
    const uint64_t prevUsable = world::UsableDeadline(deadlineMs_.load(), cfg_.marginMs);
    // A renew can extend the lease for writes, but authority readiness never survives a gap: if the old usable
    // deadline elapsed before the RPC started or before its Ok returned, readiness latches off (worker-side).
    if (t0 >= prevUsable) authorityDown_.store(true);
    WErr e = WErr::Io;
    try {
        auto r = store_->Renew(fence_, cfg_.ttlMs);
        e = ErrOf(r);
        if (e == WErr::Ok && LeaseNowMs() >= prevUsable) authorityDown_.store(true);
        if (e == WErr::Ok) {
            const auto& l = std::get<store::Lease>(r);
            SetDeadline(t0, l);
            seq_.store(l.committedSeq);  // between writes: the committed sequence is exact
            seqUnknown_ = false;
        }
        if (e == WErr::Ok && proofActive_.load()) {
            // Keep the ready proof alive with the lease (only events of our own epoch follow the first proof).
            const WErr pe = PublishProof(proofEpoch_, seq_.load());
            if (pe != WErr::Ok) std::printf("[WORLD] ready proof re-publish: %s\n", store::ToString(pe));
        }
    } catch (const std::exception&) {
        e = WErr::Io;
    }
    if (world::IsWorldLeaseLoss(e)) {
        lost_.store(true);
        std::printf("[WORLD] region lease LOST on renew: %s\n", store::ToString(e));
    }
    nextRenewMs_ = NowMs() + (e == WErr::Ok ? cfg_.renewMs : 500u);
}

bool WorldService::Resync()
{
    DoRenew();
    return !seqUnknown_ && !lost_.load();
}

void WorldService::Process(Request& r, Reply& out)
{
    out.kind = r.kind;
    out.tag = r.tag;
    out.request = r.request;
    if (r.kind == Reply::Kind::Load) {
        auto s = store_->LoadRegion(cfg_.region);
        out.error = ErrOf(s);
        if (out.error == WErr::Ok) {
            out.snapshot = std::move(std::get<store::RegionSnapshot>(s));
            const auto& l = out.snapshot.lease;
            if (l.owner.node == fence_.owner.node && l.owner.boot == fence_.owner.boot && l.epoch == fence_.epoch) {
                seq_.store(l.committedSeq);
                seqUnknown_ = false;
            }
        }
        return;
    }
    if (r.kind == Reply::Kind::Proof) {
        out.error = (lost_.load() || !LeaseUsableNow()) ? WErr::ExpiredLease : PublishProof(r.registrationEpoch, r.replayedThrough);
        return;
    }
    // Never write without a usable lease.
    if (lost_.load() || !LeaseUsableNow()) {
        out.error = lost_.load() ? WErr::NotOwner : WErr::ExpiredLease;
        return;
    }
    if (seqUnknown_ && !Resync()) {
        out.error = lost_.load() ? WErr::NotOwner : WErr::Io;
        return;
    }
    uint64_t expected = seq_.load();
    bool conflictRetried = false;
    for (int attempt = 0;; attempt++) {
        WErr e = WErr::Io;
        bool replayed = false;
        uint64_t newSeq = 0;
        switch (r.kind) {
        case Reply::Kind::Append: {
            auto a = store_->Append(fence_, r.request, expected, r.events, r.upserts);
            e = ErrOf(a);
            if (e == WErr::Ok) newSeq = out.seq = std::get<uint64_t>(a);
            break;
        }
        case Reply::Kind::Kill: {
            if (r.isParty) {
                out.isParty = true;
                auto k = store_->CommitKillParty16(fence_, expected, r.killParty);
                e = ErrOf(k);
                if (e != WErr::Ok) break;  // Io: retried below with the same RequestId; seq Conflict: resync + same id
                out.party = std::get<store::KillPartyOutcome>(k);
                switch (out.party.status) {
                case store::PartyKillStatus::Committed:
                    replayed = false;
                    newSeq = out.kill.seq = out.party.seq;
                    break;
                case store::PartyKillStatus::Replayed:
                    replayed = out.kill.replayed = true;
                    out.kill.mustReload = true;
                    newSeq = out.kill.seq = out.party.seq;
                    break;
                case store::PartyKillStatus::Conflict:      // same RequestId, other content: FINAL, never re-keyed
                    out.error = WErr::Conflict;
                    return;
                case store::PartyKillStatus::FenceFailed:   // whole transaction rolled back: final
                    out.error = out.party.failure != WErr::Ok ? out.party.failure : WErr::InvalidInput;
                    return;
                case store::PartyKillStatus::Unsupported:   // not a schema-17 store / Durable: nothing written
                    out.error = WErr::InvalidInput;
                    return;
                }
                break;
            }
            auto k = store_->CommitKill(fence_, expected, r.kill);
            e = ErrOf(k);
            if (e == WErr::Ok) {
                out.kill = std::get<store::KillOutcome>(k);
                replayed = out.kill.replayed;
                newSeq = out.kill.seq;
            }
            break;
        }
        case Reply::Kind::Pickup: {
            auto p = store_->CommitPickup(fence_, expected, r.pickup);
            e = ErrOf(p);
            if (e == WErr::Ok) {
                out.pickup = std::get<store::PickupOutcome>(p);
                replayed = out.pickup.replayed;
                newSeq = out.pickup.seq;
            }
            break;
        }
        case Reply::Kind::Expire: {
            // A replay answers with the ORIGINAL sequence; it is not distinguishable here, so resync afterwards
            // whenever the answer is not exactly expected + 1.
            auto x = store_->ExpireGroundItems(fence_, r.request, expected, r.expire);
            e = ErrOf(x);
            if (e == WErr::Ok) {
                newSeq = out.seq = std::get<uint64_t>(x);
                replayed = newSeq != expected + 1;
            }
            break;
        }
        case Reply::Kind::Load:
        case Reply::Kind::Proof:
            break;
        }
        if (e == WErr::Io) {
            // Outcome unknown: retry the SAME request (same id, same expected sequence, same content). A commit
            // whose reply was lost answers as a replay; one that did not happen commits now.
            if (attempt < cfg_.ioRetries) {
                std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.ioRetryDelayMs));
                continue;
            }
            seqUnknown_ = true;
            out.error = WErr::Io;
            return;
        }
        if (e == WErr::Conflict && !conflictRetried) {
            // A sequence mismatch is resynced and retried once; any other Conflict is definitive.
            const uint64_t before = expected;
            if (Resync() && seq_.load() != before) {
                conflictRetried = true;
                expected = seq_.load();
                if (r.kind == Reply::Kind::Append)  // the Append fingerprint includes the sequence: new request id
                    r.request = {fence_.owner.boot, (1ull << 63) | ++workerRequests_};
                continue;
            }
        }
        out.error = e;
        if (e == WErr::Ok) {
            if (replayed) seqUnknown_ = true;  // a replay reports its original sequence: resync before writing
            else seq_.store(newSeq);
        } else if (world::IsWorldLeaseLoss(e)) {
            lost_.store(true);
            std::printf("[WORLD] region lease LOST on write: %s\n", store::ToString(e));
        }
        return;
    }
}

void WorldService::Run()
{
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
        if (stop_ && queue_.empty()) break;
        const uint64_t now = NowMs();
        const bool hpDue = hpNow_ || (!hpDirty_.empty() && now >= nextHpFlushMs_);
        if (queue_.empty() && !renewNow_ && !hpDue && now < nextRenewMs_) {
            uint64_t wake = nextRenewMs_;
            if (!hpDirty_.empty() && nextHpFlushMs_ < wake) wake = nextHpFlushMs_;
            const bool hadDirty = !hpDirty_.empty();
            cv_.wait_for(lk, std::chrono::milliseconds(wake - now),
                         [&] { return stop_ || !queue_.empty() || renewNow_ || hpNow_ || (!hadDirty && !hpDirty_.empty()); });
            continue;
        }
        if (renewNow_ || NowMs() >= nextRenewMs_) {
            renewNow_ = false;
            busy_ = true;
            lk.unlock();
            DoRenew();
            lk.lock();
            busy_ = false;
            if (queue_.empty()) idleCv_.notify_all();
            continue;
        }
        if (hpDue) {
            // Bounded write cost: one checkpoint round per cfg.hpFlushMs (dirty set deduplicated per monster).
            std::vector<store::MonsterHp> all;
            all.reserve(hpDirty_.size());
            for (const auto& kv : hpDirty_) all.push_back(kv.second);
            hpDirty_.clear();
            busy_ = true;
            lk.unlock();
            if (!all.empty()) CheckpointHp(std::move(all));
            lk.lock();
            hpNow_ = false;
            busy_ = false;
            nextHpFlushMs_ = NowMs() + cfg_.hpFlushMs;
            if (queue_.empty()) idleCv_.notify_all();
            continue;
        }
        Request req = std::move(queue_.front());
        queue_.pop_front();
        busy_ = true;
        lk.unlock();
        Reply rep;
        try {
            Process(req, rep);
        } catch (const std::exception& ex) {
            std::printf("[WORLD] worker exception: %s\n", ex.what());
            rep.kind = req.kind;
            rep.tag = req.tag;
            rep.request = req.request;
            rep.error = WErr::Io;
            seqUnknown_ = true;
        }
        lk.lock();
        replies_.push_back(std::move(rep));
        busy_ = false;
        if (queue_.empty()) idleCv_.notify_all();
    }
    const bool release = releaseOnStop_;
    // Graceful shutdown: the last HP values go out before the lease is released (skipped without a usable lease).
    std::vector<store::MonsterHp> lastHp;
    for (const auto& kv : hpDirty_) lastHp.push_back(kv.second);
    hpDirty_.clear();
    hpNow_ = false;
    busy_ = false;
    idleCv_.notify_all();
    lk.unlock();
    if (!lastHp.empty()) CheckpointHp(std::move(lastHp));
    if (release && LeaseUsableNow()) {
        try {
            const WErr e = ErrOf(store_->Release(fence_));
            std::printf("[WORLD] region lease release: %s\n", store::ToString(e));
        } catch (const std::exception&) {
        }
    }
    store_.reset();
}

} // namespace mmo::core
