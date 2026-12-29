// Dungeon instance core model (owner: Claude). See DungeonInstance.h for the spec map.
#include "DungeonInstance.h"

#include <cassert>

#include <cstddef>
#include <utility>

namespace mmo::world::dungeon {

int DungeonInstance::FindMember(std::uint64_t c) const {
    for (int i = 0; i < memberCount; ++i)
        if (members[i].characterId == c) return i;
    return -1;
}

// §4.3: empty = online 0 AND no pending admission AND no offline member inside the grace AND no in-flight return.
bool DungeonInstance::IsEmpty(Ms now, Ms graceMs) const {
    for (int i = 0; i < memberCount; ++i) {
        const Member& m = members[i];
        if (m.online || m.returning) return false;
#ifndef DUNGEON_MUTANT_IGNORE_GRACE
        if (now < m.offlineSince + graceMs) return false;
#else
        (void)graceMs;
#endif
    }
    for (int i = 0; i < ticketCount; ++i)
        if (now < tickets[i].expiresAt) return false;
    return true;
}

InstanceManager::InstanceManager(Clock clock, const IPartyView& party, Config cfg, std::uint32_t nextSeq)
    : clock_(std::move(clock)), party_(party), cfg_(cfg), nextSeq_(nextSeq == 0 ? 1 : nextSeq) {
    if (cfg_.poolCap < 0) cfg_.poolCap = 0;
    if (cfg_.poolCap > Limits::kMaxInstances) cfg_.poolCap = Limits::kMaxInstances;
    if (cfg_.lockoutPeriodMs <= 0) cfg_.lockoutPeriodMs = 1;
}

DungeonInstance* InstanceManager::Get(std::uint32_t seq) {
    if (seq == 0) return nullptr;
    for (int i = 0; i < Limits::kMaxInstances; ++i)
        if (used_[i] && slots_[i].seq == seq) return &slots_[i];
    return nullptr;
}
const DungeonInstance* InstanceManager::Find(std::uint32_t seq) const {
    return const_cast<InstanceManager*>(this)->Get(seq);
}
int InstanceManager::ActiveCount() const {
    int n = 0;
    for (bool u : used_) n += u ? 1 : 0;
    return n;
}

CreateResult InstanceManager::Create(const CreateRequest& r) {
    const Ms now = clock_();
    const auto di = static_cast<unsigned>(r.difficulty);
    if (di >= kDifficultyCount || !(cfg_.enabledDifficultyMask & (1u << di))) return {Status::DifficultyDisabled, 0};
    if (r.partyId > 0) {
        if (!party_.IsLeader(r.partyId, r.partyGeneration, r.leaderCharacterId)) return {Status::NotLeader, 0};
        for (int i = 0; i < Limits::kMaxInstances; ++i)
            if (used_[i] && slots_[i].partyId == r.partyId && slots_[i].partyGeneration == r.partyGeneration)
                return {Status::PartyHasInstance, 0};
    }
    // §9 per-account creation 5 per 10 min (sliding window). Purge expired rows first.
    int recent = 0, w = 0;
    for (int i = 0; i < createLogCount_; ++i) {
        if (now - createLog_[i].at < cfg_.createWindowMs) {
            createLog_[w++] = createLog_[i];
            if (createLog_[i].accountId == r.accountId) ++recent;
        }
    }
    createLogCount_ = w;
    if (recent >= Limits::kCreatePerWindow) return {Status::RateLimited, 0};
    if (createLogCount_ >= Limits::kMaxCreateLog) return {Status::TableFull, 0};
    if (nextSeq_ == 0 || nextSeq_ > Limits::kMaxSeq) return {Status::InstanceExhausted, 0};
    if (ActiveCount() >= cfg_.poolCap) return {Status::InstanceBusy, 0};
    int slot = -1;
    for (int i = 0; i < Limits::kMaxInstances && slot < 0; ++i)
        if (!used_[i]) slot = i;
    if (slot < 0) return {Status::InstanceBusy, 0};

    DungeonInstance in{};
    in.seq = nextSeq_;
#ifndef DUNGEON_MUTANT_SEQ_REUSE
    ++nextSeq_;  // §2.1 never reused; consumed only by a successful allocation (rolled back otherwise)
#endif
    in.templateMap = r.templateMap;
    in.difficulty = r.difficulty;
    in.creatorId = r.leaderCharacterId;
    in.partyId = r.partyId;
    in.partyGeneration = r.partyId > 0 ? r.partyGeneration : 0;
    in.assignmentGen = r.assignmentGen;
    in.state = State::Allocating;
    in.createdAt = now;
    in.allocDeadline = now + cfg_.allocDeadlineMs;
    slots_[slot] = in;
    used_[slot] = true;
    createLog_[createLogCount_++] = {r.accountId, now};
    return {Status::Ok, in.seq};
}

// §3.2 step 6: Allocating -> Open only if assignment_gen matches AND now_db < deadline. The deadline path (Tick) uses
// the same comparison, so a late Ready and the timeout have exactly one winner.
Status InstanceManager::MarkReady(std::uint32_t seq, std::uint32_t gen) {
    const Ms now = clock_();
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    if (in->state != State::Allocating) return Status::WrongState;
    if (in->assignmentGen != gen) return Status::StaleAssignment;
    if (now >= in->allocDeadline) return Status::DeadlinePassed;
    in->state = State::Open;
    in->openedAt = now;
    in->emptySince = now;  // Open with nobody inside: idle clock starts at Open
    return Status::Ok;
}

// §3.2 step 7: tickets only after Open. A pending ticket is a pending admission (§4.3 "empty").
Status InstanceManager::IssueTicket(std::uint32_t seq, std::uint64_t c, std::uint64_t ticketId) {
    const Ms now = clock_();
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    if (in->state != State::Open) return Status::WrongState;
    int w = 0;  // drop expired tickets; their expiry is the moment they stopped occupying
    for (int i = 0; i < in->ticketCount; ++i) {
        if (now < in->tickets[i].expiresAt) in->tickets[w++] = in->tickets[i];
    }
    in->ticketCount = w;
    for (int i = 0; i < in->ticketCount; ++i)
        if (in->tickets[i].ticketId == ticketId) return Status::Ok;  // idempotent re-issue
    if (in->ticketCount >= Limits::kMaxTickets) return Status::TableFull;
    in->tickets[in->ticketCount++] = {ticketId, c, now + cfg_.ticketTtlMs};
    in->emptySince = -1;  // a live ticket is a pending admission
    return Status::Ok;
}

InstanceManager::Lockout* InstanceManager::FindLockout(std::uint64_t c, std::uint32_t t, Difficulty d) {
    for (auto& l : lockouts_)
        if (l.used && l.characterId == c && l.templateMap == t && l.difficulty == d) return &l;
    return nullptr;
}
const InstanceManager::Lockout* InstanceManager::FindLockout(std::uint64_t c, std::uint32_t t, Difficulty d) const {
    return const_cast<InstanceManager*>(this)->FindLockout(c, t, d);
}
InstanceManager::Lockout* InstanceManager::GetOrAddLockout(std::uint64_t c, std::uint32_t t, Difficulty d) {
    if (Lockout* l = FindLockout(c, t, d)) return l;
    const Ms now = clock_();
    Lockout* l = FindFreeLockoutSlot(now);
    if (l) *l = Lockout{c, t, d, PeriodStart(now), 0, 0, true};
    return l;
}
// Read-only: the slot a new row would take. A row from a past period with no binding carries no information.
InstanceManager::Lockout* InstanceManager::FindFreeLockoutSlot(Ms now) {
    const Ms ps = PeriodStart(now);
    for (auto& l : lockouts_)
        if (!l.used || (l.periodStart < ps && l.boundSeq == 0)) return &l;
    return nullptr;
}

std::uint8_t InstanceManager::EntriesLeft(std::uint64_t c, std::uint32_t t, Difficulty d) const {
    const std::uint8_t limit = cfg_.dailyEntries[static_cast<unsigned>(d) % kDifficultyCount];
    if (limit == 0) return 255;
    const Lockout* l = FindLockout(c, t, d);
    if (!l || l->periodStart != PeriodStart(clock_())) return limit;
    return l->entries >= limit ? 0 : static_cast<std::uint8_t>(limit - l->entries);
}
std::uint32_t InstanceManager::BoundInstance(std::uint64_t c, std::uint32_t t, Difficulty d) const {
    const Lockout* l = FindLockout(c, t, d);
    return l ? l->boundSeq : 0;
}

// §4.2 atomic admission. Order: replay -> 1 destination -> 2 state -> 5 membership -> 6 capacity + lockout -> 7 write.
// A rejected attempt writes nothing (the transaction rolls back); only a success is a ledger row.
Status InstanceManager::Enter(std::uint32_t seq, std::uint64_t ticketId, std::uint32_t attempt, std::uint64_t c) {
    const Ms now = clock_();
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
#ifndef DUNGEON_MUTANT_REPLAY_READMITS
    for (int i = 0; i < in->ledgerCount; ++i)
        if (in->ledger[i].ticketId == ticketId && in->ledger[i].attempt == attempt)
            return in->ledger[i].characterId == c ? in->ledger[i].result : Status::WrongDestination;
#endif
    int ti = -1;
    for (int i = 0; i < in->ticketCount; ++i)
        if (in->tickets[i].ticketId == ticketId) ti = i;
#ifndef DUNGEON_MUTANT_REPLAY_READMITS
    if (ti < 0 || in->tickets[ti].characterId != c || now >= in->tickets[ti].expiresAt) return Status::WrongDestination;
#else
    if (ti >= 0 && (in->tickets[ti].characterId != c || now >= in->tickets[ti].expiresAt)) return Status::WrongDestination;
#endif
    if (in->state != State::Open) return Status::WrongState;
#ifdef DUNGEON_MUTANT_PRE_REJECT_WRITE
    if (Lockout* mw = GetOrAddLockout(c, in->templateMap, in->difficulty))  // Q4 regression: write before reject
        if (mw->periodStart != PeriodStart(now)) { mw->periodStart = PeriodStart(now); mw->entries = 0; }
#endif
    if (in->partyId > 0) {
        if (!party_.IsMember(in->partyId, in->partyGeneration, c)) return Status::NotMember;
    } else if (c != in->creatorId) {
        return Status::NotMember;  // §4.2 step 5: solo instance admits only its creator
    }
    if (in->FindMember(c) >= 0) return Status::AlreadyInside;
    if (in->memberCount >= Limits::kMaxMembers) return Status::Full;
    if (in->ledgerCount >= Limits::kMaxLedger) return Status::TableFull;
    // §6 lockout. Bound to another live instance -> refused.
    Lockout* lk = FindLockout(c, in->templateMap, in->difficulty);
    if (lk && lk->boundSeq != 0 && lk->boundSeq != seq) return Status::LockedToOtherInstance;
    // Daily entries are charged once per (character, instance_seq): re-entering an instance this character was
    // already admitted to (e.g. after a disconnect-return, or its bound instance) is not a new entry.
    bool admittedBefore = false;
    for (int i = 0; i < in->ledgerCount; ++i)
        if (in->ledger[i].characterId == c) admittedBefore = true;
    const std::uint8_t limit = cfg_.dailyEntries[static_cast<unsigned>(in->difficulty)];
    // Q4: decide on a read-only view of the lockout row; nothing is written until every check has passed.
    Lockout* slot = nullptr;
    std::uint8_t newEntries = 0;
    const Ms ps = PeriodStart(now);
    if (limit > 0 && !admittedBefore) {
        slot = lk ? lk : FindFreeLockoutSlot(now);
        if (!slot) return Status::TableFull;
        const std::uint8_t used = (lk && lk->periodStart == ps) ? lk->entries : 0;  // new period counts from 0
        if (used >= limit) return Status::DailyLimit;
        newEntries = static_cast<std::uint8_t>(used + 1);
    }
    // Step 7 write: lockout charge, consume ticket, ledger row, occupancy.
    if (slot) {
        if (slot != lk) *slot = Lockout{c, in->templateMap, in->difficulty, ps, 0, 0, true};
        slot->periodStart = ps;
        slot->entries = newEntries;
    }
    if (ti >= 0) {
        in->tickets[ti] = in->tickets[in->ticketCount - 1];
        --in->ticketCount;
    }
    in->ledger[in->ledgerCount++] = {ticketId, attempt, c, Status::Ok};
    DungeonInstance::Member m{};
    m.characterId = c;
    m.online = true;
    in->members[in->memberCount++] = m;
    in->emptySince = -1;
    return Status::Ok;
}

void InstanceManager::RemoveMember(DungeonInstance& in, int idx) {
    in.members[idx] = in.members[in.memberCount - 1];
    in.members[in.memberCount - 1] = DungeonInstance::Member{};
    --in.memberCount;
}

Status InstanceManager::Leave(std::uint32_t seq, std::uint64_t c) {
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    const int i = in->FindMember(c);
    if (i < 0) return Status::NotInside;
    in->members[i].returning = true;
    return Status::Ok;
}

Status InstanceManager::ReturnCompleted(std::uint32_t seq, std::uint64_t c) {
    const Ms now = clock_();
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    const int i = in->FindMember(c);
    if (i < 0) return Status::NotInside;
    if (!in->members[i].returning) return Status::WrongState;
    RemoveMember(*in, i);
    in->lastOccupiedAt = now;
    RefreshEmpty(*in, now);
    return Status::Ok;
}

Status InstanceManager::Disconnect(std::uint32_t seq, std::uint64_t c) {
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    const int i = in->FindMember(c);
    if (i < 0) return Status::NotInside;
    if (!in->members[i].online) return Status::WrongState;
    in->members[i].online = false;
    in->members[i].offlineSince = clock_();  // §5: location stays in the instance; 5 min grace
    return Status::Ok;
}

Status InstanceManager::Reconnect(std::uint32_t seq, std::uint64_t c) {
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;  // §8: instance gone -> caller moves character to return tombstone
    const int i = in->FindMember(c);
    if (i < 0) return Status::NotInside;
    if (in->members[i].online) return Status::WrongState;
    in->members[i].online = true;
    in->emptySince = -1;
    return Status::Ok;
}

// §5 / Q3: left or kicked from the party while inside -> return after 60 s. Re-joining the party does not cancel the
// scheduled return (the spec defines no cancel); the character may re-enter later with a new ticket if it is a member.
Status InstanceManager::PartyMemberLeft(std::uint32_t seq, std::uint64_t c) {
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    const int i = in->FindMember(c);
    if (i < 0) return Status::NotInside;
    if (in->partyId == 0) return Status::WrongState;
    if (in->members[i].evictAt == 0) in->members[i].evictAt = clock_() + cfg_.partyLeaveReturnMs;
    return Status::Ok;
}

// §4.1 clear + §6 binding: everyone admitted and still inside is bound to this instance_seq until Destroyed.
Status InstanceManager::BossKilled(std::uint32_t seq) {
    const Ms now = clock_();
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    if (in->state != State::Open) return Status::WrongState;
#ifdef DUNGEON_MUTANT_BOSS_PARTIAL_WRITE
    if (in->clearedAt == 0) in->clearedAt = now;  // regression: rows inserted / clearedAt set before TableFull
    std::array<Lockout*, Limits::kMaxMembers> mrows{};
    for (int i = 0; i < in->memberCount; ++i) {
        mrows[static_cast<std::size_t>(i)] = GetOrAddLockout(in->members[i].characterId, in->templateMap, in->difficulty);
        if (!mrows[static_cast<std::size_t>(i)]) return Status::TableFull;
    }
#endif
#ifdef DUNGEON_MUTANT_BOSS_PREFLIGHT_NO_RESERVE
    // Regression (dq5): matched existing rows were not reserved in the virtual view, so a later member could
    // "reuse" an earlier member's stale unbound row; the write pass then silently skipped the null row.
    {
        std::array<int, Limits::kMaxMembers> claimedSlot{};
        std::array<std::uint64_t, Limits::kMaxMembers> claimedChar{};
        int claimed = 0;
        const Ms ps = PeriodStart(now);
        for (int i = 0; i < in->memberCount; ++i) {
            const std::uint64_t c = in->members[i].characterId;
            int found = -1, freeSlot = -1;
            for (int k = 0; k < Limits::kMaxLockouts && found < 0; ++k) {
                int cj = -1;
                for (int j = 0; j < claimed; ++j) if (claimedSlot[static_cast<std::size_t>(j)] == k) cj = j;
                const Lockout& l = lockouts_[static_cast<std::size_t>(k)];
                if (cj >= 0) {
                    if (claimedChar[static_cast<std::size_t>(cj)] == c) found = k;
                } else if (l.used && l.characterId == c && l.templateMap == in->templateMap &&
                           l.difficulty == in->difficulty) {
                    found = k;
                } else if (freeSlot < 0 && (!l.used || (l.periodStart < ps && l.boundSeq == 0))) {
                    freeSlot = k;
                }
            }
            if (found >= 0) continue;
            if (freeSlot < 0) return Status::TableFull;
            claimedSlot[static_cast<std::size_t>(claimed)] = freeSlot;
            claimedChar[static_cast<std::size_t>(claimed)] = c;
            ++claimed;
        }
    }
    if (in->clearedAt == 0) in->clearedAt = now;
    for (int i = 0; i < in->memberCount; ++i) {
        Lockout* row = GetOrAddLockout(in->members[i].characterId, in->templateMap, in->difficulty);
        if (row) row->boundSeq = seq;
    }
    return Status::Ok;
#else
    // Plan pass (read-only). Every member's target slot is decided here and the write pass applies exactly this
    // plan, so the two cannot disagree. Phase 1: members with an existing (character, template, difficulty) row
    // keep it and that slot is reserved (it will be bound, hence no longer reclaimable) -- whatever its period or
    // binding. Phase 2: members without a row take the lowest slot that is free or stale-unbound and not
    // reserved. The outcome does not depend on member order. A rejected call writes nothing.
    const Ms ps = PeriodStart(now);
    std::array<int, Limits::kMaxMembers> target{};
    std::array<bool, Limits::kMaxLockouts> reserved{};
    for (int i = 0; i < in->memberCount; ++i) {
        target[static_cast<std::size_t>(i)] = -1;
        const std::uint64_t c = in->members[i].characterId;
        for (int k = 0; k < Limits::kMaxLockouts; ++k) {  // first match, as FindLockout
            const Lockout& l = lockouts_[static_cast<std::size_t>(k)];
            if (l.used && l.characterId == c && l.templateMap == in->templateMap && l.difficulty == in->difficulty) {
                target[static_cast<std::size_t>(i)] = k;
                reserved[static_cast<std::size_t>(k)] = true;
                break;
            }
        }
    }
    for (int i = 0; i < in->memberCount; ++i) {
        if (target[static_cast<std::size_t>(i)] >= 0) continue;
        for (int k = 0; k < Limits::kMaxLockouts; ++k) {
            const Lockout& l = lockouts_[static_cast<std::size_t>(k)];
            if (reserved[static_cast<std::size_t>(k)]) continue;
            if (!l.used || (l.periodStart < ps && l.boundSeq == 0)) {
                target[static_cast<std::size_t>(i)] = k;
                reserved[static_cast<std::size_t>(k)] = true;
                break;
            }
        }
        if (target[static_cast<std::size_t>(i)] < 0) return Status::TableFull;
    }
    // Write pass: apply the plan. Every target is a valid slot (checked above, before any write).
    if (in->clearedAt == 0) in->clearedAt = now;
    for (int i = 0; i < in->memberCount; ++i) {
        const int k = target[static_cast<std::size_t>(i)];
        assert(k >= 0 && k < Limits::kMaxLockouts);
        Lockout& row = lockouts_[static_cast<std::size_t>(k)];
        const std::uint64_t c = in->members[i].characterId;
        if (!(row.used && row.characterId == c && row.templateMap == in->templateMap &&
              row.difficulty == in->difficulty))
            row = Lockout{c, in->templateMap, in->difficulty, ps, 0, 0, true};  // new row, as GetOrAddLockout
        row.boundSeq = seq;
    }
#endif
    return Status::Ok;
}

void InstanceManager::RefreshEmpty(DungeonInstance& in, Ms now) {
    if (in.state != State::Open) return;
    if (!in.IsEmpty(now, cfg_.offlineGraceMs)) { in.emptySince = -1; return; }
    if (in.emptySince >= 0) return;
    // Became empty: the instant is the latest of "now-known" events that ended occupancy. Grace / ticket ends are
    // exact times, so the result does not depend on Tick cadence.
    Ms t = in.openedAt > in.lastOccupiedAt ? in.openedAt : in.lastOccupiedAt;
    for (int i = 0; i < in.memberCount; ++i) {
        const Ms g = in.members[i].offlineSince + cfg_.offlineGraceMs;
        if (g > t) t = g;
    }
    for (int i = 0; i < in.ticketCount; ++i)
        if (in.tickets[i].expiresAt > t) t = in.tickets[i].expiresAt;
    in.emptySince = t > now ? now : t;
}

// §4.1 reset: leader (party) or creator (solo), and nobody inside (§4.3 "empty").
Status InstanceManager::Reset(std::uint32_t seq, std::uint64_t requester) {
    const Ms now = clock_();
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    if (in->state != State::Open) return Status::WrongState;
    const bool leader = in->partyId > 0 ? party_.IsLeader(in->partyId, in->partyGeneration, requester)
                                        : requester == in->creatorId;
    if (!leader) return Status::NotLeader;
    if (!in->IsEmpty(now, cfg_.offlineGraceMs)) return Status::NotEmpty;
    BeginClosing(*in, CloseReason::Reset, now);
    return Status::Ok;
}

// §4.3 steps 1-3: fence (no claim/finalize after this), drop pending tickets, every member gets a return.
void InstanceManager::BeginClosing(DungeonInstance& in, CloseReason why, Ms) {
    in.state = State::Closing;
    in.closeReason = why;
    in.ticketCount = 0;
    for (int i = 0; i < in.memberCount; ++i) in.members[i].returning = true;
    in.emptySince = -1;
}

void InstanceManager::ClearBindings(std::uint32_t seq) {
    for (auto& l : lockouts_)
        if (l.used && l.boundSeq == seq) l.boundSeq = 0;
}

// §4.3 step 5: Closing -> Destroyed only with the current assignment and nobody left inside.
Status InstanceManager::MarkClosed(std::uint32_t seq, std::uint32_t gen) {
    DungeonInstance* in = Get(seq);
    if (!in) return Status::NoSuchInstance;
    if (in->state != State::Closing) return Status::WrongState;
    if (in->assignmentGen != gen) return Status::StaleAssignment;
    if (in->memberCount != 0) return Status::NotEmpty;
    in->state = State::Destroyed;
    ClearBindings(seq);
    used_[static_cast<std::size_t>(in - slots_.data())] = false;  // party key + pool slot released
    return Status::Ok;
}

void InstanceManager::Tick() {
    const Ms now = clock_();
    for (int s = 0; s < Limits::kMaxInstances; ++s) {
        if (!used_[s]) continue;
        DungeonInstance& in = slots_[s];
        if (in.state == State::Allocating) {
            if (now >= in.allocDeadline) {  // same comparison as MarkReady -> single winner
                in.state = State::Failed;
                in.closeReason = CloseReason::Failed;
                ClearBindings(in.seq);
                used_[s] = false;
            }
            continue;
        }
        if (in.state != State::Open) continue;
        for (int i = 0; i < in.memberCount; ++i)
            if (in.members[i].evictAt != 0 && now >= in.members[i].evictAt) in.members[i].returning = true;
        if (now - in.openedAt >= cfg_.lifetimeMs) { BeginClosing(in, CloseReason::Lifetime, now); continue; }
        int w = 0;
        for (int i = 0; i < in.ticketCount; ++i)
            if (now < in.tickets[i].expiresAt) in.tickets[w++] = in.tickets[i];
        // keep expired tickets visible to RefreshEmpty for exact timing, then drop them
        const int live = w;
        RefreshEmpty(in, now);
        in.ticketCount = live;
        if (in.emptySince >= 0 && now - in.emptySince >= cfg_.idleCloseMs) BeginClosing(in, CloseReason::Idle, now);
    }
}

bool InstanceManager::CheckInvariants() const {
    for (int s = 0; s < Limits::kMaxInstances; ++s) {
        if (!used_[s]) continue;
        const DungeonInstance& a = slots_[s];
        if (a.seq == 0 || a.seq >= nextSeq_) return false;
        if (a.state == State::Destroyed || a.state == State::Failed) return false;
        if (a.memberCount < 0 || a.memberCount > Limits::kMaxMembers) return false;
        for (int i = 0; i < a.memberCount; ++i)
            for (int j = i + 1; j < a.memberCount; ++j)
                if (a.members[i].characterId == a.members[j].characterId) return false;
        for (int t = s + 1; t < Limits::kMaxInstances; ++t) {
            if (!used_[t]) continue;
            if (slots_[t].seq == a.seq) return false;
            if (a.partyId > 0 && slots_[t].partyId == a.partyId && slots_[t].partyGeneration == a.partyGeneration)
                return false;
        }
    }
    return true;
}

}  // namespace mmo::world::dungeon
