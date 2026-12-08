#include "RegionStandby.h"

#include "Platform.h"

#include <chrono>
#include <cstdio>
#include <thread>
#include <variant>

namespace mmo::core {

using store::WErr;

namespace {
template <typename T> bool IsOk(const store::WResult<T>& r) { return std::holds_alternative<T>(r); }
template <typename T> WErr ErrOf(const store::WResult<T>& r) { return IsOk(r) ? WErr::Ok : std::get<WErr>(r); }
constexpr uint32_t kBatch = 256;
constexpr uint32_t kMaxBatchesPerPoll = 64;  // Tailing: bounded work per poll
} // namespace

const char* StandbyBindRefusal(const StandbyBindCheck& c)
{
    if (c.stop) return "stop requested";
    if (!c.registrationPresent) return "no registration heartbeat";
    if (c.registrationFailed) return "registration heartbeat failed";
    if (c.registrationDeadlineMs == 0 || c.nowMs >= c.registrationDeadlineMs) return "registration heartbeat cutoff passed";
    if (!c.authorityReady) return "region authority not ready";
    if (c.validUntilMs == 0 || c.nowMs >= c.validUntilMs) return "region lease usable cutoff passed";
    return nullptr;
}

const char* RegionStandby::ToString(State s)
{
    switch (s) {
    case State::Registering: return "Registering";
    case State::Tailing: return "Tailing";
    case State::Acquiring: return "Acquiring";
    case State::CatchUp: return "CatchUp";
    case State::Ready: return "Ready";
    case State::Fault: return "Fault";
    case State::Stopped: return "Stopped";
    }
    return "?";
}

RegionStandby::RegionStandby(Hooks h) : h_(std::move(h)) {}

uint64_t RegionStandby::Now() const { return h_.nowMs ? h_.nowMs() : mmo::platform::NowMs(); }

void RegionStandby::Sleep(uint32_t ms) const
{
    if (h_.sleepMs) h_.sleepMs(ms);
    else std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

void RegionStandby::Enter(State s)
{
    if (h_.verbose)
        printf("[STANDBY] %s -> %s cursor=%llu epoch=%llu t=%llu\n", ToString(state_), ToString(s),
               (unsigned long long)cursor_, (unsigned long long)lastEpoch_, (unsigned long long)Now());
    state_ = s;
}

bool RegionStandby::RegOk() const { return !h_.registrationOk || h_.registrationOk(); }
bool RegionStandby::StopNow() const { return h_.stopRequested && h_.stopRequested(); }

void RegionStandby::ReleaseHeld()
{
    if (!leaseHeld_) return;
    leaseHeld_ = false;
    if (h_.release) h_.release(heldLease_);
}

bool RegionStandby::Gate(const char* where)
{
    if (StopNow()) {
        ReleaseHeld();
        res_.exitCode = 0;
        Enter(State::Stopped);
        return false;
    }
    if (!RegOk()) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "registration heartbeat lost (%s)", where);
        return Fault(buf);
    }
    return true;
}

bool RegionStandby::Fault(const char* why, int exitCode)
{
    ReleaseHeld();
    res_.reason = why;
    res_.exitCode = exitCode;
    if (h_.verbose) printf("[STANDBY] FAULT: %s\n", why);
    Enter(State::Fault);
    return false;
}

// Reads events (cursor_, targetSeq] (targetSeq 0 = to the end). Every event must be seq == cursor + 1, epoch
// non-decreasing and (epochBelow != 0) epoch < epochBelow. Fewer events than targetSeq -> gap -> Fault.
bool RegionStandby::ReadForward(uint64_t targetSeq, uint64_t epochBelow, uint32_t maxBatches)
{
    char buf[200];
    for (uint32_t batch = 0;; batch++) {
        if (targetSeq != 0 && cursor_ >= targetSeq) return true;
        if (maxBatches != 0 && batch >= maxBatches) return true;  // bounded: the rest at the next poll
        if (!Gate("before ReadEvents")) return false;
        auto r = h_.reader->ReadEvents(h_.region, cursor_, kBatch);
        if (!Gate("after ReadEvents")) return false;
        if (!IsOk(r)) {
            std::snprintf(buf, sizeof buf, "ReadEvents after %llu failed: %s", (unsigned long long)cursor_, store::ToString(ErrOf(r)));
            return Fault(buf);
        }
        const auto& evs = std::get<std::vector<store::Event>>(r);
        if (evs.empty()) {
            if (targetSeq == 0) return true;
            std::snprintf(buf, sizeof buf, "event gap: committed seq %llu but no event after %llu",
                          (unsigned long long)targetSeq, (unsigned long long)cursor_);
            return Fault(buf);
        }
        for (const auto& e : evs) {
            if (e.seq != cursor_ + 1) {
                std::snprintf(buf, sizeof buf, "event gap: expected seq %llu got %llu", (unsigned long long)(cursor_ + 1),
                              (unsigned long long)e.seq);
                return Fault(buf);
            }
            if (e.epoch < lastEpoch_) {
                std::snprintf(buf, sizeof buf, "epoch regression at seq %llu: %llu < %llu", (unsigned long long)e.seq,
                              (unsigned long long)e.epoch, (unsigned long long)lastEpoch_);
                return Fault(buf);
            }
            if (epochBelow != 0 && e.epoch >= epochBelow) {
                std::snprintf(buf, sizeof buf, "event seq %llu epoch %llu not below the new fence epoch %llu",
                              (unsigned long long)e.seq, (unsigned long long)e.epoch, (unsigned long long)epochBelow);
                return Fault(buf);
            }
            cursor_ = e.seq;
            lastEpoch_ = e.epoch;
            res_.eventsRead++;
        }
    }
}

// Warm (non-authoritative) snapshot while tailing: must not be behind the cursor.
bool RegionStandby::Snapshot()
{
    auto s = h_.reader->LoadRegion(h_.region);
    if (!IsOk(s)) return true;  // transient read failure: retried at the next poll
    res_.snapshots++;
    lastSnapshotMs_ = Now();
    snapshotDue_ = false;
    const auto& snap = std::get<store::RegionSnapshot>(s);
    if (snap.lease.committedSeq < cursor_) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "snapshot committed seq %llu behind tailed seq %llu",
                      (unsigned long long)snap.lease.committedSeq, (unsigned long long)cursor_);
        return Fault(buf);
    }
    return true;
}

RegionStandby::Result RegionStandby::Run()
{
    if (!h_.reader || !h_.acquire || h_.self.node == 0 || h_.self.boot == 0 || h_.pollMs == 0) {
        Fault("invalid standby configuration", 2);
        return res_;
    }
    auto regOk = [&] { return RegOk(); };
    auto stop = [&] { return StopNow(); };

    // Registering: the heartbeat must report healthy before anything else.
    const uint64_t regDeadline = Now() + h_.registeringWaitMs;
    while (!regOk()) {
        if (stop()) { Enter(State::Stopped); res_.state = State::Stopped; res_.exitCode = 0; return res_; }
        if (Now() >= regDeadline) { Fault("registration not healthy"); res_.state = state_; return res_; }
        Sleep(h_.pollMs);
    }
    Enter(State::Tailing);
    res_.tailStartMs = Now();
    char buf[200];
    store::Lease lease;
    for (;;) {
        if (stop()) { Enter(State::Stopped); res_.state = State::Stopped; res_.exitCode = 0; return res_; }
        if (!regOk()) { Fault("registration heartbeat lost while tailing"); res_.state = state_; return res_; }
        auto hr = h_.reader->ReadRegionHead(h_.region);
        res_.headReads++;
        if (!Gate("after ReadRegionHead")) { res_.state = state_; return res_; }
        if (IsOk(hr)) {
            const store::RegionHead& head = std::get<store::RegionHead>(hr);
            if (head.committedSeq < lastHeadSeq_ || head.committedSeq < cursor_) {
                std::snprintf(buf, sizeof buf, "committed seq went back: %llu < %llu", (unsigned long long)head.committedSeq,
                              (unsigned long long)(lastHeadSeq_ > cursor_ ? lastHeadSeq_ : cursor_));
                Fault(buf); res_.state = state_; return res_;
            }
            if (head.epoch < lastHeadEpoch_) {
                std::snprintf(buf, sizeof buf, "region epoch went back: %llu < %llu", (unsigned long long)head.epoch,
                              (unsigned long long)lastHeadEpoch_);
                Fault(buf); res_.state = state_; return res_;
            }
            lastHeadSeq_ = head.committedSeq;
            lastHeadEpoch_ = head.epoch;
            if (head.committedSeq > cursor_) {
                if (!ReadForward(head.committedSeq, 0, kMaxBatchesPerPoll)) { res_.state = state_; return res_; }
                snapshotDue_ = true;
            }
            if (snapshotDue_ || Now() - lastSnapshotMs_ >= h_.snapshotEveryMs) {
                if (!Gate("before LoadRegion")) { res_.state = state_; return res_; }
                if (!Snapshot()) { res_.state = state_; return res_; }
                if (!Gate("after LoadRegion")) { res_.state = state_; return res_; }
            }
            const bool free = !head.exists || head.owner.node == 0 || head.leaseExpiresDbMs <= head.dbNowMs;
            if (free && cursor_ >= head.committedSeq) {  // never acquire while behind the head (bounded tailing)
                if (res_.expiryObservedMs == 0) res_.expiryObservedMs = Now();
                if (!Gate("before Acquire")) { res_.state = state_; return res_; }
                Enter(State::Acquiring);
                res_.acquireAttempts++;
                auto acq = h_.acquire();
                if (IsOk(acq)) {
                    lease = std::get<store::Lease>(acq);
                    heldLease_ = lease;
                    leaseHeld_ = true;  // from here every Fault / Stopped releases it (best effort)
                    res_.acquiredMs = Now();
                    if (!Gate("after Acquire")) { res_.state = state_; return res_; }
                    if (lease.owner.node != h_.self.node || lease.owner.boot != h_.self.boot || lease.epoch <= lastEpoch_ ||
                        lease.epoch <= head.epoch) {
                        std::snprintf(buf, sizeof buf, "acquired lease not ours or epoch %llu not new (events %llu, head %llu)",
                                      (unsigned long long)lease.epoch, (unsigned long long)lastEpoch_, (unsigned long long)head.epoch);
                        Fault(buf); res_.state = state_; return res_;
                    }
                    break;
                }
                const WErr e = ErrOf(acq);
                if (e == WErr::LeaseHeld || e == WErr::Io) {
                    Enter(State::Tailing);  // someone else won (or outcome unknown): keep tailing
                    if (!Gate("after Acquire")) { res_.state = state_; return res_; }
                } else {
                    if (!Gate("after Acquire")) { res_.state = state_; return res_; }
                    std::snprintf(buf, sizeof buf, "region acquire refused: %s", store::ToString(e));
                    Fault(buf); res_.state = state_; return res_;
                }
            }
        }
        Sleep(h_.pollMs);
    }

    // CatchUp under the new fence: reads only.
    Enter(State::CatchUp);
    auto failRelease = [&](const char* why) {
        Fault(why);  // releases the held lease (best effort)
        res_.state = state_;
        return res_;
    };
    // ReadForward failures already went through Fault / Gate (lease released, state Fault or Stopped).
    if (!ReadForward(0, lease.epoch, 0)) { res_.state = state_; return res_; }
    if (!Gate("before final LoadRegion")) { res_.state = state_; return res_; }
    auto fin = h_.reader->LoadRegion(h_.region);
    if (!Gate("after final LoadRegion")) { res_.state = state_; return res_; }
    if (!IsOk(fin)) {
        std::snprintf(buf, sizeof buf, "final LoadRegion failed: %s", store::ToString(ErrOf(fin)));
        return failRelease(buf);
    }
    store::RegionSnapshot snap = std::move(std::get<store::RegionSnapshot>(fin));
    if (snap.lease.epoch != lease.epoch || snap.lease.owner.node != h_.self.node || snap.lease.owner.boot != h_.self.boot ||
        snap.lease.committedSeq != cursor_ || lease.committedSeq != cursor_) {
        std::snprintf(buf, sizeof buf,
                      "final LoadRegion mismatch: epoch %llu/%llu owner %llu seq %llu tailed %llu acquired-seq %llu",
                      (unsigned long long)snap.lease.epoch, (unsigned long long)lease.epoch,
                      (unsigned long long)snap.lease.owner.node, (unsigned long long)snap.lease.committedSeq,
                      (unsigned long long)cursor_, (unsigned long long)lease.committedSeq);
        return failRelease(buf);
    }
    if (!Gate("before Ready")) { res_.state = state_; return res_; }
    leaseHeld_ = false;  // Ready: the caller owns the lease now
    res_.lease = lease;
    res_.snapshot = std::move(snap);
    res_.tailedThrough = cursor_;
    res_.readyMs = Now();
    res_.exitCode = 0;
    Enter(State::Ready);
    res_.state = State::Ready;
    return res_;
}

} // namespace mmo::core
