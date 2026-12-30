#include "DungeonRequestState.h"

#include <set>

namespace DungeonReq {

Context::Context(std::uint32_t sid, std::uint32_t worldId, CapsPredicate caps, bool wireEnabled)
    : m_sid(sid), m_world(worldId), m_caps(std::move(caps)), m_wire(wireEnabled)
{
}

bool Context::Allowed() const { return m_wire && m_caps && m_caps(m_sid, kDungeonV1Feature); }

std::size_t Context::InFlight() const
{
    std::size_t n = 0;
    for (const Entry& e : m_cache)
        if (!e.terminal) ++n;
    return n;
}

Context::Entry* Context::Find_(std::uint32_t id)
{
    for (Entry& e : m_cache)
        if (e.id == id) return &e;
    return nullptr;
}

AdmitResult Context::OnRequest(Op op, std::uint32_t requestId, const Bytes& body)
{
    AdmitResult r;
    if (!Allowed()) { r.admit = Admit::NotAllowed; return r; }
    if (m_retired) { r.admit = Admit::Retired; return r; }
    if (requestId == 0) { r.admit = Admit::Malformed; return r; }
    if (requestId <= m_high) {
        Entry* e = Find_(requestId);
        if (!e) {
#ifdef DREQ_MUTANT_STALE_REEXEC
            r.admit = Admit::Accepted;
            return r;
#else
            r.admit = Admit::StaleDrop;
            return r;
#endif
        }
        if (e->op != op || e->body != body) { r.admit = Admit::Reused; return r; }
        if (!e->terminal) { r.admit = Admit::Coalesced; return r; }
        r.admit = Admit::Replay;
        r.replay = e->result;
        return r;
    }
    if (m_high == 0xFFFFFFFFu) { r.admit = Admit::Exhausted; return r; } // unreachable: id > H impossible
    if (InFlight() >= kMaxInFlight) {
#ifdef DREQ_MUTANT_BUSY_ADVANCES_H
        m_high = requestId;
#endif
        r.admit = Admit::ServerBusy;
        return r;
    }
    if (m_cache.size() >= kCacheSize) {
#ifdef DREQ_MUTANT_EVICT_INFLIGHT
        m_cache.pop_front();
#else
        for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
            if (it->terminal) { m_cache.erase(it); break; }
        }
#endif
    }
    m_high = requestId;
    Entry e;
    e.id = requestId;
    e.op = op;
    e.body = body;
    m_cache.push_back(std::move(e));
    r.admit = Admit::Accepted;
    return r;
}

Completion Context::Complete(std::uint32_t requestId, const Bytes& terminalBytes)
{
#ifndef DREQ_MUTANT_LATE_COMPLETION_STORED
    if (m_retired) return Completion::DroppedRetired;
#endif
    Entry* e = Find_(requestId);
    if (!e) return Completion::UnknownId;
    if (e->terminal) return Completion::AlreadyTerminal;
    e->terminal = true;
    e->result = terminalBytes;
    return Completion::Stored;
}

Delivery Context::Deliver(std::uint32_t instanceSeq, std::uint32_t sourceRevision, Event ev, InstState st)
{
    Delivery d;
    if (m_retired) { d.status = DeliveryStatus::Retired; return d; }
    if (m_ended.count(instanceSeq)) { d.status = DeliveryStatus::Ended; return d; }
    auto it = m_subs.find(instanceSeq);
    if (it == m_subs.end()) {
        const bool fullState = ev == Event::Snapshot || ev == Event::Opened || ev == Event::ObserverExpired ||
                               st == InstState::Failed;
        if (!fullState) { d.status = DeliveryStatus::FirstNotFullState; return d; }
        it = m_subs.emplace(instanceSeq, Sub{}).first;
    } else if (sourceRevision < it->second.lastRevision) {
        d.status = DeliveryStatus::StaleRevision;
        return d;
    }
    Sub& s = it->second;
    if (s.lastSerial == 0xFFFFFFFFu) {
        if (Tombstone_(instanceSeq) == EndResult::ContextRetired) { d.status = DeliveryStatus::Retired; return d; }
        d.status = DeliveryStatus::SerialExhausted;
        return d;
    }
#ifdef DREQ_MUTANT_SERIAL_NOT_INCREMENTED
    if (s.lastSerial == 0) ++s.lastSerial;
#else
    ++s.lastSerial;
#endif
    s.lastRevision = sourceRevision;
    d.status = DeliveryStatus::Ok;
    d.deliverySerial = s.lastSerial;
    return d;
}

EndResult Context::Tombstone_(std::uint32_t instanceSeq)
{
    m_subs.erase(instanceSeq);
    if (m_ended.count(instanceSeq)) return EndResult::AlreadyEnded;
    if (m_ended.size() >= kMaxEndedSubscriptions) {
        Retire();
        return EndResult::ContextRetired;
    }
    m_ended.insert(instanceSeq);
    return EndResult::Ended;
}

EndResult Context::EndSubscription(std::uint32_t instanceSeq)
{
    if (m_retired) return EndResult::Retired;
#ifdef DREQ_MUTANT_ENDSUB_ERASES_FLOOR
    m_subs.erase(instanceSeq);
    return EndResult::Ended;
#else
    return Tombstone_(instanceSeq);
#endif
}

void Context::Retire()
{
    m_retired = true;
    m_cache.clear();
    m_subs.clear();
    m_ended.clear(); // retired Context refuses everything; tombstones no longer needed
}

// ---------------- observers ----------------

std::size_t ObserverRegistry::CountForInstance(std::uint32_t seq) const
{
    std::size_t n = 0;
    for (const auto& kv : m_byCtx)
        if (kv.second.seq == seq) ++n;
    return n;
}

bool ObserverRegistry::IsRegistered(std::uint64_t ctx, std::uint32_t seq) const
{
    auto it = m_byCtx.find(ctx);
    return it != m_byCtx.end() && it->second.seq == seq;
}

Register ObserverRegistry::Add(std::uint64_t ctx, std::uint32_t seq, std::uint64_t allocDeadlineMs)
{
#ifndef DREQ_MUTANT_UNCHECKED_DEADLINE
    if (allocDeadlineMs > kMaxAllocDeadlineMs) return Register::InvalidDeadline;
#endif
    if (m_byCtx.count(ctx) >= kMaxObserversPerContext) return Register::BusyContext;
    if (CountForInstance(seq) >= kMaxObserversPerInstance) return Register::BusyInstance;
    m_byCtx.emplace(ctx, Obs{seq, allocDeadlineMs + kObserverGraceMs});
    return Register::Registered;
}

RetireResult ObserverRegistry::RetireObserver(std::uint32_t seq, std::uint64_t ctx, ObserverOutcome outcome,
                                              const Enqueue& enq)
{
    auto it = m_byCtx.find(ctx);
    if (it == m_byCtx.end() || it->second.seq != seq) return RetireResult::NotRegistered;
#ifndef DREQ_MUTANT_RETIRE_KEEPS_OBSERVER
    m_byCtx.erase(it);
#endif
    if (!enq || !enq(ctx, seq, outcome)) return RetireResult::CloseConnection;
    return RetireResult::Enqueued;
}

std::vector<std::uint64_t> ObserverRegistry::OnInstanceTransition(std::uint32_t seq, ObserverOutcome outcome,
                                                                  const Enqueue& enq)
{
    std::vector<std::uint64_t> ctxs, close;
    for (const auto& kv : m_byCtx)
        if (kv.second.seq == seq) ctxs.push_back(kv.first);
    for (std::uint64_t c : ctxs)
        if (RetireObserver(seq, c, outcome, enq) == RetireResult::CloseConnection) close.push_back(c);
    return close;
}

std::vector<std::uint64_t> ObserverRegistry::ExpireDue(std::uint64_t nowMs,
                                                       const std::function<InstState(std::uint32_t)>& stateOf,
                                                       const Enqueue& enq)
{
    std::vector<std::pair<std::uint64_t, std::uint32_t>> due;
    for (const auto& kv : m_byCtx)
        if (nowMs >= kv.second.expireAt) due.emplace_back(kv.first, kv.second.seq);
    std::vector<std::uint64_t> close;
    for (const auto& d : due) {
        const InstState st = stateOf(d.second);
        const ObserverOutcome o = st == InstState::Failed ? ObserverOutcome::Failed
                                  : st == InstState::Open ? ObserverOutcome::Opened
                                                          : ObserverOutcome::ObserverExpired;
        if (RetireObserver(d.second, d.first, o, enq) == RetireResult::CloseConnection) close.push_back(d.first);
    }
    return close;
}

void ObserverRegistry::DropContext(std::uint64_t ctx) { m_byCtx.erase(ctx); }

// ---------------- 1065 ----------------

std::optional<std::uint32_t> LockoutVersion::Bump()
{
    if (m_v == 0xFFFFFFFFu) return std::nullopt;
    return ++m_v;
}

bool ClientLockoutMerge::Apply(const LockoutPacket& p)
{
    std::set<LockoutKey> seen;
    for (const LockoutRow& r : p.rows)
        if (!seen.insert(r.key).second) return false; // duplicate key: discard whole packet
    if (p.complete && p.version < m_complete) return false;
    for (const LockoutRow& r : p.rows) {
        auto it = m_table.find(r.key);
        const std::uint32_t kv = it == m_table.end() ? 0u : it->second.keyVersion;
#ifdef DREQ_MUTANT_NO_COMPLETE_FLOOR
        const std::uint32_t floor = kv;
#else
        const std::uint32_t floor = kv > m_complete ? kv : m_complete;
#endif
        if (p.version >= floor) m_table[r.key] = Cell{p.version, r};
    }
#ifdef DREQ_MUTANT_FILTERED_DELETES
    const bool deletes = true;
#else
    const bool deletes = p.complete;
#endif
    if (deletes) {
        for (auto it = m_table.begin(); it != m_table.end();) {
            if (!seen.count(it->first) && it->second.keyVersion <= p.version) it = m_table.erase(it);
            else ++it;
        }
    }
    if (p.complete) m_complete = p.version;
    return true;
}

} // namespace DungeonReq
