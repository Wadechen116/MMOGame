#pragma once

#include "PartyRosterV2.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

namespace mmo::client {

// Bounded presentation state only. The trusted outer receiver supplies Context
// after matching the socket/world and exact paired-feature Ready. Inner codec
// bodies contain no connection/world token and cannot establish that binding.
class PartyRosterStateV2 {
public:
    static constexpr std::size_t MaxMembers = PartyRosterV2::MaxMembers;
    static constexpr std::uint64_t QueryTimeoutMs = 5000;
    enum class Result { Updated, Stale, WrongLifecycle, NotReady, Malformed, UnmatchedReply };
    struct Context {
        std::uint64_t connectionGeneration = 0, worldGeneration = 0, worldRef = 0, viewerRef = 0;
        friend bool operator==(const Context& a,const Context& b) noexcept
        {
            return a.connectionGeneration == b.connectionGeneration && a.worldGeneration == b.worldGeneration &&
                a.worldRef == b.worldRef && a.viewerRef == b.viewerRef;
        }
        friend bool operator!=(const Context& a,const Context& b) noexcept { return !(a == b); }
    };
    struct MemberView {
        std::uint64_t characterRef = 0, membershipEpoch = 0, presenceSeq = 0;
        PartyRosterV2::Presence storedPresence = PartyRosterV2::Presence::Unbound;
        bool eligible = false;
        PartyRosterV2::Location locationState = PartyRosterV2::Location::OfflineGrace;
        std::uint64_t nodeRef = 0;
        std::uint32_t localAlias = 0, graceRemainingMs = 0;
        std::uint8_t nameBytes = 0;
        std::array<char,PartyRosterV2::MaxNameBytes> name{};
        std::string_view Name() const noexcept { return {name.data(),nameBytes}; }
    };
    struct View {
        std::uint64_t viewSerial = 0, viewerRef = 0, partyRef = 0, generation = 0;
        bool pendingElection = false;
        std::uint64_t storedLeaderRef = 0;
        std::uint8_t viewerManagement = 0, count = 0;
        std::array<MemberView,MaxMembers> members{};
    };
    struct Vitals {
        std::uint64_t characterRef = 0, membershipEpoch = 0, presenceSeq = 0;
        std::int32_t hp = 0, maxHp = 0;
    };
    // Logical full-batch seam, not a wire body or a V1 alias-based HP adapter.
    struct VitalsBatch {
        std::uint64_t partyRef = 0, generation = 0, viewSerial = 0, serial = 0;
        std::uint8_t count = 0;
        std::array<Vitals,MaxMembers> members{};
    };

    static bool ValidContext(const Context& c) noexcept
    {
        return c.connectionGeneration && c.worldGeneration && c.worldRef && PartyRosterV2::CharacterRef(c.viewerRef);
    }
    bool Bind(const Context& context) noexcept
    {
        if (!ValidContext(context)) { Fail(); return false; }
        if (context == context_) return bound_; // Never resets floors, failed state or spent IDs.
        *this = PartyRosterStateV2{};
        context_ = context; bound_ = true;
        return true;
    }
    void Unbind() noexcept
    {
        const auto retired = context_;
        *this = PartyRosterStateV2{};
        context_ = retired; // Refuse immediate exact-token reuse; no unbounded history.
    }
    // codecVersion is 2; it is not the future PartyReady/profile version 4.
    bool Ready(const Context& context,bool pairedFeatureReady,std::uint16_t codecVersion) noexcept
    {
        if (!Current(context)) return false;
        if (failed_ || ready_ || !pairedFeatureReady || codecVersion != PartyRosterV2::Version) { Fail(); return false; }
        ready_ = true; return true;
    }
    bool BeginQuery(std::uint32_t id,std::uint64_t now) noexcept
    {
        Tick(now);
        if (!ready_ || failed_ || !id || pending_ || id <= lastQuery_) return false;
        if (now > (std::numeric_limits<std::uint64_t>::max)() - QueryTimeoutMs) { Fail(); return false; }
        pending_ = lastQuery_ = id; deadline_ = now + QueryTimeoutMs;
        return true;
    }
    bool CancelQuery(std::uint32_t id) noexcept
    {
        if (!id || id != pending_) return false;
        pending_ = 0; return true;
    }
    void Tick(std::uint64_t now) noexcept
    {
        if (!ready_ || failed_) return;
        const bool rollback = haveClock_ && now < lastNow_;
        haveClock_ = true; lastNow_ = now;
        if (rollback || (pending_ && now >= deadline_)) {
            pending_ = 0; status_ = PartyRosterV2::Status::Unavailable; ClearVitals();
        }
    }
    Result ApplyBytes(const void* data,std::size_t size,const Context& context,std::uint64_t now)
    {
        if (!Current(context)) return Result::WrongLifecycle;
        PartyRosterV2::Roster value;
        if (!PartyRosterV2::Decode(data,size,value)) { Fail(); return Result::Malformed; }
        return Apply(value,context,now);
    }
    Result Apply(const PartyRosterV2::Roster& value,const Context& context,std::uint64_t now)
    {
        if (!Current(context)) return Result::WrongLifecycle;
        if (!ready_ || failed_) { Fail(); return Result::NotReady; }
        if (!PartyRosterV2::Valid(value) || value.viewerRef != context_.viewerRef) { Fail(); return Result::Malformed; }
        // All codec allocations complete before any query/history mutation.
        // Canonical equality ignores exactly the four requestId bytes.
        std::vector<std::uint8_t> canonical;
        if (!PartyRosterV2::Encode(value,canonical)) { Fail(); return Result::Malformed; }
        std::fill(canonical.begin()+3,canonical.begin()+7,std::uint8_t(0));
        Tick(now);
        if (value.requestId) {
            if (value.requestId != pending_) return Result::UnmatchedReply;
            pending_ = 0; // Matching stale reply finishes only that query.
        }
        if (value.viewSerial < serial_) return Result::Stale;
        if (value.viewSerial == serial_) {
            if (canonical.size() != bodyBytes_ || !std::equal(canonical.begin(),canonical.end(),lastBody_.begin())) {
                Fail(); return Result::Malformed;
            }
            return Result::Stale;
        }
        if (value.status == PartyRosterV2::Status::Available && haveCache_ && value.partyRef == cache_.partyRef) {
            for (const auto& member : value.members) {
                const auto* old = FindMember(member.characterRef);
                if (!old || old->membershipEpoch != member.membershipEpoch) continue;
                if (member.presenceSeq < old->presenceSeq ||
                    (member.presenceSeq == old->presenceSeq && !SameOrDeactivated(member,*old))) {
                    Fail(); return Result::Malformed;
                }
            }
        }
        serial_ = value.viewSerial; status_ = value.status;
        bodyBytes_ = canonical.size(); std::copy(canonical.begin(),canonical.end(),lastBody_.begin());
        ClearVitals();
        if (value.status == PartyRosterV2::Status::Available) { cache_ = Project(value); haveCache_ = true; receipt_ = now; }
        else if (value.status == PartyRosterV2::Status::NoParty) { cache_ = {}; haveCache_ = false; }
        return Result::Updated;
    }
    Result ApplyVitals(const VitalsBatch& value,const Context& context,std::uint64_t now) noexcept
    {
        if (!Current(context)) return Result::WrongLifecycle;
        if (!ready_ || failed_) { Fail(); return Result::NotReady; }
        if (!ValidVitals(value)) { Fail(); return Result::Malformed; }
        Tick(now);
        if (!Usable() || value.partyRef != cache_.partyRef || value.generation != cache_.generation ||
            value.viewSerial != cache_.viewSerial || value.serial <= vitalsSerial_) return Result::Stale;
        for (std::size_t i = 0; i < value.count; ++i) {
            const auto& sample = value.members[i]; const auto* member = FindMember(sample.characterRef);
            if (!member || !LocalEligible(*member) || sample.membershipEpoch != member->membershipEpoch ||
                sample.presenceSeq != member->presenceSeq) return Result::Stale;
        }
        vitals_ = value.members; vitalsCount_ = value.count; vitalsSerial_ = value.serial;
        return Result::Updated;
    }

    const Context& Binding() const noexcept { return context_; }
    bool Bound() const noexcept { return bound_; }
    bool Failed() const noexcept { return failed_; }
    bool Usable() const noexcept { return bound_ && ready_ && !failed_ && status_ == PartyRosterV2::Status::Available && haveCache_; }
    bool HasCache() const noexcept { return haveCache_; }
    bool KnownNoParty() const noexcept { return ready_ && !failed_ && serial_ && status_ == PartyRosterV2::Status::NoParty; }
    PartyRosterV2::Status Availability() const noexcept { return status_; }
    const View& Cached() const noexcept { return cache_; }
    std::uint64_t LastAcceptedSerial() const noexcept { return serial_; }
    std::uint32_t PendingQuery() const noexcept { return pending_; }
    // Recovery queries need no usable roster or management rights. This is a
    // UI hint after Tick; BeginQuery still validates the actual ID/deadline.
    bool CanQuery() const noexcept
    {
        return bound_ && ready_ && !failed_ && !pending_ && lastQuery_ < (std::numeric_limits<std::uint32_t>::max)();
    }
    std::uint64_t StoredLeader() const noexcept { return haveCache_ ? cache_.storedLeaderRef : 0; }
    std::uint8_t Management() const noexcept
    {
        if (!Usable() || cache_.pendingElection || cache_.storedLeaderRef != context_.viewerRef) return 0;
        const auto* viewer = FindMember(context_.viewerRef);
        return viewer && LocalEligible(*viewer) ? cache_.viewerManagement : 0;
    }
    bool TargetAllowed(std::uint8_t bit,std::uint64_t target) const noexcept
    {
        if ((bit != PartyRosterV2::Kick && bit != PartyRosterV2::Delegate) || !(Management() & bit) || target == context_.viewerRef) return false;
        const auto* member = FindMember(target); return member && LocalEligible(*member);
    }
    const MemberView* FindMember(std::uint64_t character) const noexcept
    {
        if (!haveCache_) return nullptr;
        for (std::size_t i = 0; i < cache_.count; ++i) if (cache_.members[i].characterRef == character) return &cache_.members[i];
        return nullptr;
    }
    const Vitals* FindVitals(std::uint64_t character) const noexcept
    {
        if (!Usable()) return nullptr;
        for (std::size_t i = 0; i < vitalsCount_; ++i) if (vitals_[i].characterRef == character) return &vitals_[i];
        return nullptr;
    }
    std::uint32_t GraceRemaining(std::uint64_t character,std::uint64_t now) const noexcept
    {
        if (!Usable() || now < receipt_) return 0;
        const auto* member = FindMember(character);
        if (!member || member->locationState != PartyRosterV2::Location::OfflineGrace) return 0;
        const std::uint64_t elapsed = now - receipt_;
        return elapsed >= member->graceRemainingMs ? 0 : std::uint32_t(member->graceRemainingMs - elapsed);
    }
    bool NeedsGraceSync(std::uint64_t now) const noexcept
    {
        if (!Usable()) return false;
        for (std::size_t i = 0; i < cache_.count; ++i)
            if (cache_.members[i].locationState == PartyRosterV2::Location::OfflineGrace && GraceRemaining(cache_.members[i].characterRef,now) == 0) return true;
        return false;
    }

private:
    static bool LocalEligible(const MemberView& member) noexcept
    {
        return member.storedPresence == PartyRosterV2::Presence::Online && member.locationState == PartyRosterV2::Location::OnlineLocal &&
            member.eligible && member.localAlias;
    }
    static bool SameOrDeactivated(const PartyRosterV2::Member& a,const MemberView& b) noexcept
    {
        if (a.storedPresence == b.storedPresence && a.locationState == b.locationState && a.nodeRef == b.nodeRef && a.localAlias == b.localAlias) return true;
        if (a.locationState != PartyRosterV2::Location::OfflineGrace || a.localAlias || a.eligible) return false;
        if (b.locationState == PartyRosterV2::Location::OnlineLocal) return a.storedPresence == PartyRosterV2::Presence::Unbound || a.nodeRef == b.nodeRef;
        return b.locationState == PartyRosterV2::Location::OfflineGrace && b.storedPresence == PartyRosterV2::Presence::Offline && a.storedPresence == PartyRosterV2::Presence::Unbound;
    }
    static View Project(const PartyRosterV2::Roster& value) noexcept
    {
        View out;
        out.viewSerial = value.viewSerial; out.viewerRef = value.viewerRef; out.partyRef = value.partyRef; out.generation = value.generation;
        out.pendingElection = value.pendingElection; out.storedLeaderRef = value.storedLeaderRef; out.viewerManagement = value.viewerManagement;
        out.count = std::uint8_t(value.members.size());
        for (std::size_t i = 0; i < value.members.size(); ++i) {
            const auto& m = value.members[i]; auto& dst = out.members[i];
            dst.characterRef = m.characterRef; dst.membershipEpoch = m.membershipEpoch; dst.presenceSeq = m.presenceSeq;
            dst.storedPresence = m.storedPresence; dst.eligible = m.eligible; dst.locationState = m.locationState;
            dst.nodeRef = m.nodeRef; dst.localAlias = m.localAlias; dst.graceRemainingMs = m.graceRemainingMs;
            dst.nameBytes = std::uint8_t(m.name.size()); std::copy(m.name.begin(),m.name.end(),dst.name.begin());
        }
        return out;
    }
    static bool ValidVitals(const VitalsBatch& value) noexcept
    {
        if (!value.partyRef || !value.generation || !value.viewSerial || !value.serial || value.count > MaxMembers) return false;
        for (std::size_t i = 0; i < value.count; ++i) {
            const auto& v = value.members[i];
            if (!PartyRosterV2::CharacterRef(v.characterRef) || !v.membershipEpoch || !v.presenceSeq || v.hp < 0 || v.maxHp <= 0 || v.hp > v.maxHp) return false;
            for (std::size_t j = 0; j < i; ++j) if (value.members[j].characterRef == v.characterRef) return false;
        }
        return true;
    }
    bool Current(const Context& context) const noexcept { return bound_ && ValidContext(context) && context == context_; }
    void ClearVitals() noexcept { vitals_ = {}; vitalsCount_ = 0; vitalsSerial_ = 0; }
    void Fail() noexcept { ready_ = false; failed_ = true; pending_ = 0; status_ = PartyRosterV2::Status::Unavailable; ClearVitals(); }
    Context context_{};
    View cache_{};
    std::array<Vitals,MaxMembers> vitals_{};
    std::array<std::uint8_t,PartyRosterV2::MaxBodyBytes> lastBody_{};
    std::size_t bodyBytes_ = 0;
    std::uint64_t serial_ = 0, receipt_ = 0, lastNow_ = 0, deadline_ = 0, vitalsSerial_ = 0;
    std::uint32_t pending_ = 0, lastQuery_ = 0;
    std::uint8_t vitalsCount_ = 0;
    bool bound_ = false, ready_ = false, failed_ = false, haveCache_ = false, haveClock_ = false;
    PartyRosterV2::Status status_ = PartyRosterV2::Status::Unavailable;
};
} // namespace mmo::client
