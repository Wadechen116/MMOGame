#pragma once
#include <PartyViewRules.h>

// Connection-local presentation state only. No operation grants authority or
// writes persistence. Callers must close the socket on a protocol failure.
namespace mmo::client::partyview {
using PartyViewRules::View;
using PartyViewRules::Status;
using PartyViewRules::Presence;
using PartyViewRules::Member;
using PartyViewRules::Vitals;
using PartyViewRules::Health;
using PartyViewRules::Version;
using PartyViewRules::Character;
using PartyViewRules::Valid;
using PartyViewRules::Decode;
class Receiver {
public:
    static constexpr uint64_t QueryTimeoutMs = 5000;
    enum class Applied { Updated, Stale, WrongConnection, NotReady, Malformed, UnmatchedReply };
    // On a fresh character login viewer may be unknown (0); the first valid
    // negotiated view binds it. A map transfer supplies the known character id.
    void Begin(uint64_t connection,uint64_t viewer = 0) {
        connection_ = connection; viewer_ = viewer; ready_ = false; serial_ = 0;
        pendingQuery_ = lastQuery_ = 0;
        started_ = deadline_ = 0; failed_ = false;
        state_ = Status::Unavailable; cached_ = {}; haveCache_ = false;
    }
    bool AcceptCapabilities(uint16_t version) {
        if (failed_) return false;
        if (!connection_ || (viewer_ && !Character(viewer_)) || ready_ || version != Version) {
            ProtocolFailure(); return false;
        }
        ready_ = true; return true;
    }
    bool BeginSync(uint32_t request,uint64_t now) {
        if (!ready_ || !request || pendingQuery_ || request <= lastQuery_) return false;
        if (now > (std::numeric_limits<uint64_t>::max)() - QueryTimeoutMs) { ProtocolFailure(); return false; }
        started_ = now; deadline_ = now + QueryTimeoutMs;
        pendingQuery_ = lastQuery_ = request; return true;
    }
    bool CancelSync(uint32_t request) {
        if (!request || request != pendingQuery_) return false;
        pendingQuery_ = 0; started_ = deadline_ = 0; return true;
    }
    uint32_t PendingQuery() const { return pendingQuery_; }
    bool Failed() const { return failed_; }
    bool Negotiated() const { return ready_ && !failed_; }
    void ProtocolFailure() {
        ready_ = false; failed_ = true; pendingQuery_ = 0; started_ = deadline_ = 0;
        state_ = Status::Unavailable;
    }
    bool Expire(uint64_t now) {
        if (!pendingQuery_ || (now >= started_ && now < deadline_)) return false;
        pendingQuery_ = 0; started_ = deadline_ = 0; state_ = Status::Unavailable; return true;
    }
    Applied ApplyBytes(const void* data,std::size_t size,uint64_t connection,uint64_t now) {
        if (!connection || connection != connection_) return Applied::WrongConnection;
        View view;
        if (!Decode(data,size,view)) { ProtocolFailure(); return Applied::Malformed; }
        return Apply(view,connection,now);
    }
    Applied Apply(const View& view,uint64_t connection,uint64_t now) {
        if (connection != connection_ || !connection) return Applied::WrongConnection;
        if (!ready_) { ProtocolFailure(); return Applied::NotReady; }
        if (!Valid(view) || (viewer_ && view.viewer != viewer_)) { ProtocolFailure(); return Applied::Malformed; }
        Expire(now); // receipt-time deadline check, even before the periodic UI timer fires
        if (view.requestId) {
            if (view.requestId != pendingQuery_) return Applied::UnmatchedReply;
            pendingQuery_ = 0; started_ = deadline_ = 0; // a stale reply still completes its matching query
        }
        if (view.serial <= serial_) return Applied::Stale;
        viewer_ = view.viewer;
        serial_ = view.serial; state_ = view.status;
        if (view.status == Status::Available) { cached_ = view; haveCache_ = true; }
        else if (view.status == Status::NoParty) { cached_ = {}; haveCache_ = false; }
        return Applied::Updated; // Unavailable retains a visibly stale cache
    }
    bool UsableRoster() const { return ready_ && state_ == Status::Available && haveCache_; }
    bool KnownNoParty() const { return ready_ && serial_ && state_ == Status::NoParty; }
    uint64_t EffectiveLeader() const { return UsableRoster() ? cached_.effectiveLeader : 0; }
    bool ViewerIsEffectiveLeader() const { return EffectiveLeader() && EffectiveLeader() == viewer_; }
    bool HasCachedRoster() const { return haveCache_; }
    uint64_t ConnectionToken() const { return connection_; }
    const View& Cached() const { return cached_; }
private:
    uint64_t connection_ = 0, viewer_ = 0, serial_ = 0;
    uint64_t started_ = 0, deadline_ = 0;
    uint32_t pendingQuery_ = 0, lastQuery_ = 0;
    bool ready_ = false, haveCache_ = false, failed_ = false;
    Status state_ = Status::Unavailable;
    View cached_;
};
class VitalsReceiver {
public:
    enum class Applied { Updated, Stale, WrongConnection, Malformed };
    Applied ApplyBytes(const void* data,std::size_t size,Receiver& roster,uint64_t connection)
    {
        if (!connection || connection != roster.ConnectionToken()) return Applied::WrongConnection;
        Vitals value;
        if (!Decode(data,size,value)) { roster.ProtocolFailure(); Clear(); return Applied::Malformed; }
        return Apply(value,roster,connection);
    }
    Applied Apply(const Vitals& value,Receiver& roster,uint64_t connection)
    {
        if (!connection || connection != roster.ConnectionToken()) return Applied::WrongConnection;
        if (!Valid(value)) { roster.ProtocolFailure(); Clear(); return Applied::Malformed; }
        if (!roster.Negotiated()) { roster.ProtocolFailure(); Clear(); return Applied::Malformed; }
        if (!roster.UsableRoster()) { Clear(); return Applied::Stale; }
        const auto& view = roster.Cached();
        if (connection_ != connection || view_ != view.serial || party_ != view.party || generation_ != view.generation) {
            Clear(); connection_ = connection; view_ = view.serial; party_ = view.party; generation_ = view.generation;
        }
        if (value.party != view.party || value.generation != view.generation || value.viewSerial != view.serial ||
            value.serial <= serial_) return Applied::Stale;
        for (const auto& health : value.members) {
            const auto found = std::find_if(view.members.begin(),view.members.end(),[&](const Member& member) {
                return member.character == health.character && member.membershipEpoch == health.membershipEpoch &&
                    member.presenceSeq == health.presenceSeq && member.eligible && member.storedPresence == Presence::Online;
            });
            if (found == view.members.end()) return Applied::Stale;
        }
        serial_ = value.serial; samples_ = value.members; return Applied::Updated;
    }
    const Health* Find(uint64_t character,const Receiver& roster) const
    {
        if (!roster.UsableRoster() || connection_ != roster.ConnectionToken() || view_ != roster.Cached().serial ||
            party_ != roster.Cached().party || generation_ != roster.Cached().generation) return nullptr;
        const auto found = std::find_if(samples_.begin(),samples_.end(),[&](const Health& h) { return h.character == character; });
        return found == samples_.end() ? nullptr : &*found;
    }
private:
    void Clear() { connection_ = view_ = party_ = generation_ = serial_ = 0; samples_.clear(); }
    uint64_t connection_ = 0, view_ = 0, party_ = 0, generation_ = 0, serial_ = 0;
    std::vector<Health> samples_;
};
} // namespace mmo::client::partyview
