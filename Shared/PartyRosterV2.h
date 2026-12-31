#pragma once
// R57 next-version Phase0 roster syntax only. No opcode/profile/runtime activation.
#include <ChatTextRules.h>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace PartyRosterV2 {
inline constexpr uint16_t Version = 2;
inline constexpr std::size_t HeaderBytes = 50, MemberFixedBytes = 44, MaxMembers = 7, MaxNameBytes = 31;
inline constexpr std::size_t MaxBodyBytes = HeaderBytes + MaxMembers * (MemberFixedBytes + MaxNameBytes);
inline constexpr uint32_t MaxGraceMs = 300000;
enum class Status : uint8_t { NoParty = 0, Available = 1, Unavailable = 2 };
enum class Presence : uint8_t { Online = 1, Offline = 2, Unbound = 3 };
enum class Location : uint8_t { Unknown = 0, OnlineLocal = 1, OnlineRemote = 2, Transferring = 3, OfflineGrace = 4 };
enum Management : uint8_t { Invite = 1, Kick = 2, Delegate = 4, Loot = 8 };
inline constexpr uint8_t AllManagement = Invite | Kick | Delegate | Loot;
struct Member {
    uint64_t characterRef = 0, membershipEpoch = 0, presenceSeq = 0;
    Presence storedPresence = Presence::Unbound;
    bool eligible = false;
    Location locationState = Location::OfflineGrace;
    uint64_t nodeRef = 0;
    uint32_t localAlias = 0, graceRemainingMs = 0;
    std::string name;
};
struct Roster {
    uint16_t version = Version;
    Status status = Status::NoParty;
    uint32_t requestId = 0;
    uint64_t viewSerial = 0, viewerRef = 0, partyRef = 0, generation = 0;
    bool pendingElection = false;
    uint64_t storedLeaderRef = 0;
    uint8_t viewerManagement = 0;
    std::vector<Member> members;
};
inline bool CharacterRef(uint64_t value)
{ return value != 0 && value <= uint64_t((std::numeric_limits<int64_t>::max)()); }
inline bool Valid(const Roster& value)
{
    if (value.version != Version || !value.viewSerial || !CharacterRef(value.viewerRef) ||
        uint8_t(value.status) > uint8_t(Status::Unavailable) || (value.viewerManagement & uint8_t(~AllManagement))) return false;
    if (value.status != Status::Available)
        return !value.partyRef && !value.generation && !value.pendingElection && !value.storedLeaderRef &&
               !value.viewerManagement && value.members.empty();
    if (!value.partyRef || !value.generation || !CharacterRef(value.storedLeaderRef) ||
        value.members.empty() || value.members.size() > MaxMembers) return false;
    const Member* viewer = nullptr;
    bool leaderFound = false;
    for (std::size_t i = 0; i < value.members.size(); ++i) {
        const Member& m = value.members[i];
        if (!CharacterRef(m.characterRef) || !m.membershipEpoch || !m.presenceSeq || m.name.size() > MaxNameBytes ||
            !ChatTextRules::Valid(m.name) || m.graceRemainingMs > MaxGraceMs) return false;
        if (m.locationState == Location::OnlineLocal) {
            if (m.storedPresence != Presence::Online || !m.nodeRef || !m.localAlias || m.graceRemainingMs) return false;
        } else if (m.locationState == Location::OfflineGrace) {
            if (m.eligible || m.localAlias) return false;
            if (m.storedPresence == Presence::Offline) { if (!m.nodeRef) return false; }
            else if (m.storedPresence == Presence::Unbound) { if (m.nodeRef) return false; }
            else return false;
        } else return false; // Reserved cross-map/unknown states are not active in Phase0.
        for (std::size_t j = 0; j < i; ++j)
            if (value.members[j].characterRef == m.characterRef ||
                (m.localAlias && value.members[j].localAlias == m.localAlias)) return false;
        if (m.characterRef == value.viewerRef) viewer = &m;
        leaderFound = leaderFound || m.characterRef == value.storedLeaderRef;
    }
    if (!viewer || !leaderFound) return false;
    if (value.viewerManagement && (value.pendingElection || value.viewerRef != value.storedLeaderRef ||
        viewer->storedPresence != Presence::Online || viewer->locationState != Location::OnlineLocal || !viewer->eligible)) return false;
    return true;
}
namespace detail {
inline void Put(std::vector<uint8_t>& out,uint64_t value,unsigned bytes)
{ for (unsigned i = 0; i < bytes; ++i) out.push_back(uint8_t(value >> (i * 8))); }
class Reader {
public:
    Reader(const uint8_t* data,std::size_t size) : data_(data),size_(size) {}
    bool Get(uint64_t& value,unsigned bytes) {
        if (bytes > 8 || bytes > size_ - at_) return false;
        value = 0;
        for (unsigned i = 0; i < bytes; ++i) value |= uint64_t(data_[at_++]) << (i * 8);
        return true;
    }
    bool Text(std::string& value,std::size_t bytes) {
        if (!bytes || bytes > MaxNameBytes || bytes > size_ - at_) return false;
        value.assign(reinterpret_cast<const char*>(data_ + at_),bytes); at_ += bytes; return true;
    }
    bool End() const { return at_ == size_; }
private:
    const uint8_t* data_;
    std::size_t size_,at_ = 0;
};
}
inline bool Encode(const Roster& value,std::vector<uint8_t>& out)
{
    if (!Valid(value)) return false;
    std::vector<uint8_t> bytes; bytes.reserve(MaxBodyBytes);
    const auto put = [&](uint64_t v,unsigned n) { detail::Put(bytes,v,n); };
    put(value.version,2); put(uint8_t(value.status),1); put(value.requestId,4); put(value.viewSerial,8);
    put(value.viewerRef,8); put(value.partyRef,8); put(value.generation,8); put(value.pendingElection,1);
    put(value.storedLeaderRef,8); put(value.viewerManagement,1); put(value.members.size(),1);
    for (const Member& m : value.members) {
        put(m.characterRef,8); put(m.membershipEpoch,8); put(m.presenceSeq,8); put(uint8_t(m.storedPresence),1);
        put(m.eligible,1); put(uint8_t(m.locationState),1); put(m.nodeRef,8); put(m.localAlias,4); put(m.graceRemainingMs,4);
        put(m.name.size(),1); bytes.insert(bytes.end(),m.name.begin(),m.name.end());
    }
    out.swap(bytes); return true;
}
inline bool Decode(const void* data,std::size_t size,Roster& out)
{
    if (!data || size < HeaderBytes || size > MaxBodyBytes) return false;
    detail::Reader reader(static_cast<const uint8_t*>(data),size); Roster value; uint64_t field = 0;
    if (!reader.Get(field,2)) return false;
    value.version = uint16_t(field);
    if (!reader.Get(field,1)) return false;
    value.status = Status(field);
    if (!reader.Get(field,4)) return false;
    value.requestId = uint32_t(field);
    if (!reader.Get(value.viewSerial,8) || !reader.Get(value.viewerRef,8) || !reader.Get(value.partyRef,8) ||
        !reader.Get(value.generation,8) || !reader.Get(field,1) || field > 1) return false;
    value.pendingElection = field != 0;
    if (!reader.Get(value.storedLeaderRef,8) || !reader.Get(field,1)) return false;
    value.viewerManagement = uint8_t(field);
    if (!reader.Get(field,1) || field > MaxMembers) return false;
    const auto count = std::size_t(field); value.members.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        Member m;
        if (!reader.Get(m.characterRef,8) || !reader.Get(m.membershipEpoch,8) || !reader.Get(m.presenceSeq,8) ||
            !reader.Get(field,1)) return false;
        m.storedPresence = Presence(field);
        if (!reader.Get(field,1) || field > 1) return false;
        m.eligible = field != 0;
        if (!reader.Get(field,1)) return false;
        m.locationState = Location(field);
        if (!reader.Get(m.nodeRef,8) || !reader.Get(field,4)) return false;
        m.localAlias = uint32_t(field);
        if (!reader.Get(field,4)) return false;
        m.graceRemainingMs = uint32_t(field);
        if (!reader.Get(field,1) || !reader.Text(m.name,std::size_t(field))) return false;
        value.members.push_back(std::move(m));
    }
    if (!reader.End() || !Valid(value)) return false;
    out = std::move(value); return true;
}
} // namespace PartyRosterV2
