#pragma once
// Experimental presentation oracle, not linked to product, protocol, or opcode.
#include <PartyRosterV2.h>
#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>
namespace r57::receiver_oracle_v2 {
using namespace PartyRosterV2;
struct Health { uint64_t characterRef=0,membershipEpoch=0,presenceSeq=0; int32_t hp=0,maxHp=0; };
// Logical sample input ONLY: deliberately no Encode/Decode or wire version.
struct Samples { uint64_t partyRef=0,generation=0,viewSerial=0,serial=0; std::vector<Health> members; };
class Receiver {
public:
    enum class Result { Updated, Stale, WrongLifecycle, NotReady, Malformed, UnmatchedReply };
    static constexpr uint64_t QueryTimeoutMs=5000;
    // A lifecycle is a unique caller-issued socket/world episode token. Reusing
    // the token after transfer defeats replay isolation and is forbidden.
    bool Begin(uint64_t lifecycle,uint64_t viewer=0) {
        *this=Receiver{}; lifecycle_=lifecycle; viewer_=viewer;
        if (!lifecycle || (viewer && !CharacterRef(viewer))) { Fail(); return false; }
        return true;
    }
    bool Ready(bool pairedFeatureReady,uint16_t version) {
        if (failed_ || ready_ || !lifecycle_ || !pairedFeatureReady || version!=Version) { Fail(); return false; }
        ready_=true; return true;
    }
    void Disconnect() { *this=Receiver{}; }
    bool BeginQuery(uint32_t id,uint64_t now) {
        Tick(now);
        if (!ready_ || failed_ || !id || pending_ || id<=lastQuery_) return false;
        if (now>UINT64_MAX-QueryTimeoutMs) { Fail(); return false; }
        pending_=lastQuery_=id; queryStart_=now; deadline_=now+QueryTimeoutMs; return true;
    }
    bool CancelQuery(uint32_t id) {
        if (!id || id!=pending_) return false;
        pending_=0; return true;
    }
    void Tick(uint64_t now) {
        if (!ready_ || failed_) return;
        const bool rollback=haveClock_ && now<lastNow_;
        haveClock_=true; lastNow_=now;
        if (rollback || (pending_ && now>=deadline_)) {
            pending_=0; status_=Status::Unavailable; health_.clear(); healthSerial_=0;
        }
    }
    Result ApplyBytes(const void* data,std::size_t size,uint64_t lifecycle,uint64_t now) {
        if (!Current(lifecycle)) return Result::WrongLifecycle;
        Roster value;
        if (!Decode(data,size,value)) { Fail(); return Result::Malformed; }
        return Apply(value,lifecycle,now);
    }
    Result Apply(const Roster& value,uint64_t lifecycle,uint64_t now) {
        if (!Current(lifecycle)) return Result::WrongLifecycle;
        if (!ready_ || failed_) { Fail(); return Result::NotReady; }
        if (!Valid(value) || (viewer_ && value.viewerRef!=viewer_)) { Fail(); return Result::Malformed; }
        Tick(now);
        if (value.requestId) {
            if (value.requestId!=pending_) return Result::UnmatchedReply;
            pending_=0; // A matching stale reply still completes this query.
        }
        if (value.viewSerial<serial_) return Result::Stale;
        if (value.viewSerial==serial_) {
            if (Canonical(value)!=lastBody_) { Fail(); return Result::Malformed; }
            return Result::Stale;
        }
        // Generation is party/leader/roster revision, NOT socket/world lifecycle.
        // Within the same party, retained equal membership identity cannot move presence backwards or
        // reactivate/change its binding without a new presence sequence. One-way
        // Local -> OfflineGrace -> Unbound deactivation may retain the sequence. Epochs are opaque;
        // this oracle does not invent numeric ordering for membership epochs.
        if (value.status==Status::Available && haveCache_ &&
            value.partyRef==cache_.partyRef) {
            for (const auto& member:value.members) {
                const auto old=FindMember(cache_,member.characterRef);
                if (!old || old->membershipEpoch!=member.membershipEpoch) continue;
                if (member.presenceSeq<old->presenceSeq ||
                    (member.presenceSeq==old->presenceSeq && !SameOrDeactivated(member,*old))) {
                    Fail(); return Result::Malformed;
                }
            }
        }
        serial_=value.viewSerial; viewer_=value.viewerRef; status_=value.status;
        lastBody_=Canonical(value); health_.clear(); healthSerial_=0;
        if (value.status==Status::Available) { cache_=value; haveCache_=true; receipt_=now; }
        else if (value.status==Status::NoParty) { cache_={}; haveCache_=false; }
        return Result::Updated;
    }
    Result ApplySamples(const Samples& value,uint64_t lifecycle,uint64_t now) {
        if (!Current(lifecycle)) return Result::WrongLifecycle;
        if (!ready_ || failed_) { Fail(); return Result::NotReady; }
        if (!ValidSamples(value)) { Fail(); return Result::Malformed; }
        Tick(now);
        if (!Usable() || value.partyRef!=cache_.partyRef || value.generation!=cache_.generation ||
            value.viewSerial!=cache_.viewSerial || value.serial<=healthSerial_) return Result::Stale;
        for (const auto& h:value.members) {
            const auto m=FindMember(cache_,h.characterRef);
            if (!m || !LocalEligible(*m) || h.membershipEpoch!=m->membershipEpoch || h.presenceSeq!=m->presenceSeq)
                return Result::Stale;
        }
        health_=value.members; healthSerial_=value.serial; return Result::Updated;
    }
    bool Usable() const { return ready_ && !failed_ && status_==Status::Available && haveCache_; }
    bool Failed() const { return failed_; }
    bool HasCache() const { return haveCache_; }
    bool KnownNoParty() const { return ready_ && !failed_ && serial_ && status_==Status::NoParty; }
    uint32_t PendingQuery() const { return pending_; }
    uint64_t Serial() const { return serial_; }
    const Roster& Cached() const { return cache_; }
    // Stored identity is display metadata, never derived from online ordering.
    uint64_t StoredLeader() const { return haveCache_ ? cache_.storedLeaderRef : 0; }
    // Call Tick(monotonicNow) immediately before drawing/action admission. No
    // age-based TTL is invented here; a runtime must choose that policy.
    uint8_t Management() const {
        if (!Usable() || cache_.pendingElection || cache_.storedLeaderRef!=viewer_) return 0;
        const auto viewer=FindMember(cache_,viewer_);
        return viewer && LocalEligible(*viewer) ? cache_.viewerManagement : 0;
    }
    bool TargetAllowed(uint8_t bit,uint64_t target) const {
        if ((bit!=Kick && bit!=Delegate) || !(Management()&bit) || target==viewer_) return false;
        const auto member=FindMember(cache_,target); return member && LocalEligible(*member);
    }
    uint32_t GraceRemaining(uint64_t character,uint64_t now) const {
        if (!Usable() || now<receipt_) return 0;
        const auto m=FindMember(cache_,character);
        if (!m || m->locationState!=Location::OfflineGrace) return 0;
        const uint64_t elapsed=now-receipt_;
        return elapsed>=m->graceRemainingMs ? 0 : uint32_t(m->graceRemainingMs-elapsed);
    }
    bool NeedsGraceSync(uint64_t now) const {
        if (!Usable()) return false;
        for (const auto& m:cache_.members)
            if (m.locationState==Location::OfflineGrace && GraceRemaining(m.characterRef,now)==0) return true;
        return false;
    }
    const Health* FindHealth(uint64_t character) const {
        if (!Usable()) return nullptr;
        const auto it=std::find_if(health_.begin(),health_.end(),[&](const Health& h){return h.characterRef==character;});
        return it==health_.end()?nullptr:&*it;
    }
private:
    static const Member* FindMember(const Roster& roster,uint64_t character) {
        const auto it=std::find_if(roster.members.begin(),roster.members.end(),[&](const Member& m){return m.characterRef==character;});
        return it==roster.members.end()?nullptr:&*it;
    }
    static bool LocalEligible(const Member& member) {
        return member.storedPresence==Presence::Online && member.locationState==Location::OnlineLocal && member.eligible && member.localAlias;
    }
    static bool SameOrDeactivated(const Member& a,const Member& b) {
        if (a.storedPresence==b.storedPresence && a.locationState==b.locationState && a.nodeRef==b.nodeRef && a.localAlias==b.localAlias) return true;
        if (a.locationState!=Location::OfflineGrace || a.localAlias || a.eligible) return false;
        if (b.locationState==Location::OnlineLocal)
            return a.storedPresence==Presence::Unbound || a.nodeRef==b.nodeRef;
        return b.locationState==Location::OfflineGrace && b.storedPresence==Presence::Offline && a.storedPresence==Presence::Unbound;
    }
    static std::vector<uint8_t> Canonical(Roster value) {
        value.requestId=0; std::vector<uint8_t> bytes; Encode(value,bytes); return bytes;
    }
    static bool ValidSamples(const Samples& value) {
        if (!value.partyRef || !value.generation || !value.viewSerial || !value.serial || value.members.size()>7) return false;
        for (std::size_t i=0;i<value.members.size();++i) {
            const auto& h=value.members[i];
            if (!CharacterRef(h.characterRef) || !h.membershipEpoch || !h.presenceSeq || h.hp<0 || h.maxHp<=0 || h.hp>h.maxHp) return false;
            for (std::size_t j=0;j<i;++j) if (value.members[j].characterRef==h.characterRef) return false;
        }
        return true;
    }
    bool Current(uint64_t lifecycle) const { return lifecycle && lifecycle==lifecycle_; }
    void Fail() { ready_=false; failed_=true; pending_=0; status_=Status::Unavailable; health_.clear(); healthSerial_=0; }
    uint64_t lifecycle_=0,viewer_=0,serial_=0,receipt_=0,lastNow_=0,queryStart_=0,deadline_=0,healthSerial_=0;
    uint32_t pending_=0,lastQuery_=0;
    bool ready_=false,failed_=false,haveCache_=false,haveClock_=false;
    Status status_=Status::Unavailable;
    Roster cache_;
    std::vector<uint8_t> lastBody_;
    std::vector<Health> health_;
};
}
