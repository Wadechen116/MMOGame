#pragma once

#include <PartyRosterStateV2.h>
#include <algorithm>
#include <array>
#include <cstdint>

namespace mmo::qtclient {
// UI intents only. No opcode, framing, query ID or command encoding lives here.
// The host must revalidate current Core/profile/Context/serial/target before wire.
struct PartyRosterIntentV2 {
    enum class Kind : std::uint8_t { Sync,InviteDialog,LootDialog,Kick,Delegate };
    Kind kind = Kind::Sync;
    mmo::client::PartyRosterStateV2::Context context{};
    std::uint64_t acceptedSerial = 0,viewSerial = 0,viewerRef = 0,partyRef = 0,generation = 0;
    std::uint64_t characterRef = 0,membershipEpoch = 0,presenceSeq = 0,nodeRef = 0;
    std::uint32_t localAlias = 0;
};

// Fixed-size render copy, not another receiver or an authority cache. Permission
// and vitals admission are copied from Core; no serial/query/election state is
// advanced here. The owner ticks Core before every new capture.
class PartyRosterPanelV2Model {
public:
    using State = mmo::client::PartyRosterStateV2;
    using Kind = PartyRosterIntentV2::Kind;
    struct Extra {
        std::uint32_t grace = 0;
        bool vitalsKnown = false,kickAllowed = false,delegateAllowed = false;
        std::int32_t hp = 0,maxHp = 0;
    };
    std::uint64_t Capture(const State& state,std::uint64_t now,std::uint64_t selected = 0)
    {
        const auto* previous = FindMember(selected); const auto previousEpoch = previous ? previous->membershipEpoch : 0;
        const bool sameParty = context_ == state.Binding() && view_.partyRef == state.Cached().partyRef;
        context_ = state.Binding(); view_ = state.Cached(); availability_ = state.Availability();
        usable_ = state.Usable(); hasCache_ = state.HasCache(); knownNoParty_ = state.KnownNoParty();
        canQuery_ = state.CanQuery(); management_ = state.Management();
        acceptedSerial_ = state.LastAcceptedSerial(); storedLeader_ = state.StoredLeader();
        capturedAt_ = shownAt_ = now; clockUncertain_ = false; extra_ = {};
        if (!sameParty || !FindMember(selected) || FindMember(selected)->membershipEpoch != previousEpoch) selected = 0;
        for (std::size_t i = 0;i < Count();++i) {
            const auto& value = view_.members[i]; auto& extra = extra_[i];
            extra.grace = state.GraceRemaining(value.characterRef,now);
            extra.kickAllowed = state.TargetAllowed(PartyRosterV2::Kick,value.characterRef);
            extra.delegateAllowed = state.TargetAllowed(PartyRosterV2::Delegate,value.characterRef);
            const auto* health = state.FindVitals(value.characterRef);
            if (usable_ && LocalEligible(value) && health && health->characterRef == value.characterRef &&
                health->membershipEpoch == value.membershipEpoch && health->presenceSeq == value.presenceSeq &&
                health->hp >= 0 && health->maxHp > 0 && health->hp <= health->maxHp) {
                extra.vitalsKnown = true; extra.hp = health->hp; extra.maxHp = health->maxHp;
            }
        }
        return selected;
    }
    void Advance(std::uint64_t now) noexcept
    {
        if (now < shownAt_) clockUncertain_ = true;
        shownAt_ = (std::max)(shownAt_,now);
    }
    std::size_t Count() const noexcept { return hasCache_ ? (std::min)(std::size_t(view_.count),State::MaxMembers) : 0; }
    const State::View& Roster() const noexcept { return view_; }
    const State::Context& Binding() const noexcept { return context_; }
    PartyRosterV2::Status Availability() const noexcept { return availability_; }
    bool HasCache() const noexcept { return hasCache_; }
    bool Usable() const noexcept { return usable_; }
    bool KnownNoParty() const noexcept { return knownNoParty_; }
    bool ClockUncertain() const noexcept { return clockUncertain_; }
    std::uint64_t StoredLeader() const noexcept { return storedLeader_; }
    const State::MemberView* FindMember(std::uint64_t character) const noexcept
    {
        for (std::size_t i = 0;i < Count();++i) if (view_.members[i].characterRef == character) return &view_.members[i];
        return nullptr;
    }
    const Extra* Metadata(std::size_t row) const noexcept { return row < Count() ? &extra_[row] : nullptr; }
    bool VitalsKnown(std::size_t row) const noexcept { return usable_ && !clockUncertain_ && row < Count() && extra_[row].vitalsKnown; }
    std::uint32_t GraceRemaining(std::size_t row) const noexcept
    {
        if (row >= Count() || clockUncertain_) return 0;
        const auto elapsed = shownAt_ >= capturedAt_ ? shownAt_-capturedAt_ : 0;
        return elapsed >= extra_[row].grace ? 0 : std::uint32_t(extra_[row].grace-elapsed);
    }
    bool WaitingForSync() const noexcept
    {
        if (!usable_) return false;
        if (clockUncertain_ || view_.pendingElection) return true;
        for (std::size_t i = 0;i < Count();++i)
            if (view_.members[i].locationState == PartyRosterV2::Location::OfflineGrace && !GraceRemaining(i)) return true;
        return false;
    }
    bool Can(Kind kind,std::uint64_t target = 0) const noexcept
    {
        if (kind == Kind::Sync) return canQuery_; // Read-only recovery is independent of roster authority.
        if (!usable_ || clockUncertain_) return false;
        if (kind == Kind::InviteDialog) return (management_ & PartyRosterV2::Invite) != 0;
        if (kind == Kind::LootDialog) return (management_ & PartyRosterV2::Loot) != 0;
        if (view_.pendingElection || !target || target == view_.viewerRef) return false;
        for (std::size_t i = 0;i < Count();++i) {
            const auto& value = view_.members[i];
            if (value.characterRef != target || !LocalEligible(value)) continue;
            return kind == Kind::Kick ? (management_ & PartyRosterV2::Kick) && extra_[i].kickAllowed :
                kind == Kind::Delegate && (management_ & PartyRosterV2::Delegate) && extra_[i].delegateAllowed;
        }
        return false;
    }
    bool MakeIntent(Kind kind,std::uint64_t target,PartyRosterIntentV2& out) const noexcept
    {
        out = {};
        if (!Can(kind,target)) return false;
        PartyRosterIntentV2 value; value.kind = kind; value.context = context_; value.acceptedSerial = acceptedSerial_;
        value.viewSerial = view_.viewSerial; value.viewerRef = context_.viewerRef; value.partyRef = view_.partyRef; value.generation = view_.generation;
        if (kind == Kind::Kick || kind == Kind::Delegate) {
            const auto* member = FindMember(target); if (!member) return false;
            value.characterRef = member->characterRef; value.membershipEpoch = member->membershipEpoch;
            value.presenceSeq = member->presenceSeq; value.nodeRef = member->nodeRef; value.localAlias = member->localAlias;
        }
        out = value; return true;
    }
private:
    static bool LocalEligible(const State::MemberView& member) noexcept
    {
        return member.storedPresence == PartyRosterV2::Presence::Online &&
            member.locationState == PartyRosterV2::Location::OnlineLocal && member.eligible && member.nodeRef && member.localAlias;
    }
    State::Context context_{};
    State::View view_{};
    std::array<Extra,State::MaxMembers> extra_{};
    std::uint64_t capturedAt_ = 0,shownAt_ = 0,acceptedSerial_ = 0,storedLeader_ = 0;
    PartyRosterV2::Status availability_ = PartyRosterV2::Status::Unavailable;
    std::uint8_t management_ = 0;
    bool usable_ = false,hasCache_ = false,knownNoParty_ = false,canQuery_ = false,clockUncertain_ = false;
};
} // namespace mmo::qtclient
