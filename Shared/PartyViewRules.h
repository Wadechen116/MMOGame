#pragma once
// Canonical party-view body syntax only. No runtime opcode or release profile is enabled.
#include <ChatTextRules.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace PartyViewRules {
inline constexpr uint16_t Version = 1;
inline constexpr std::size_t HeaderBytes = 49, MaxMembers = 7, MaxNameBytes = 31;
inline constexpr std::size_t MaxBodyBytes = HeaderBytes + MaxMembers * (43 + MaxNameBytes);
enum class Status : uint8_t { NoParty = 0, Available = 1, Unavailable = 2 };
enum class Presence : uint8_t { Online = 1, Offline = 2, Unbound = 3 };
struct Member {
    uint64_t character = 0, membershipEpoch = 0, presenceSeq = 0;
    Presence storedPresence = Presence::Unbound;
    bool eligible = false;
    uint64_t node = 0;  // display metadata, never an authorization token
    uint32_t localAlias = 0, graceRemainingMs = 0;
    std::string name;
};
struct View {
    uint16_t version = Version;
    Status status = Status::NoParty;
    uint32_t requestId = 0; // zero for a push; nonzero for a query reply
    uint64_t serial = 0, viewer = 0, party = 0, generation = 0;
    bool pendingElection = false;
    uint64_t effectiveLeader = 0;
    std::vector<Member> members; // stored membership order; never reordered by the client
};
inline bool Character(uint64_t id)
{ return id && id <= uint64_t((std::numeric_limits<int64_t>::max)()); }
inline bool Valid(const View& view)
{
    if (view.version != Version || !view.serial || !Character(view.viewer) ||
        uint8_t(view.status) > uint8_t(Status::Unavailable)) return false;
    if (view.status != Status::Available)
        return !view.party && !view.generation && !view.pendingElection && !view.effectiveLeader && view.members.empty();
    if (!view.party || !view.generation || view.members.empty() || view.members.size() > MaxMembers) return false;
    bool viewerFound = false;
    for (std::size_t i = 0; i < view.members.size(); ++i) {
        const auto& member = view.members[i];
        if (!Character(member.character) || !member.membershipEpoch || !member.presenceSeq || member.name.size() > MaxNameBytes ||
            !ChatTextRules::Valid(member.name) || member.graceRemainingMs > 300000) return false;
        if (member.storedPresence == Presence::Online) {
            if (!member.node || member.graceRemainingMs) return false;
        } else if (member.storedPresence == Presence::Offline) {
            if (!member.node || member.eligible || member.localAlias) return false;
        } else if (member.storedPresence == Presence::Unbound) {
            if (member.node || member.eligible || member.localAlias) return false;
        } else return false;
        if (member.localAlias && !member.eligible) return false;
        for (std::size_t j = 0; j < i; ++j)
            if (view.members[j].character == member.character ||
                (member.localAlias && view.members[j].localAlias == member.localAlias)) return false;
        viewerFound = viewerFound || member.character == view.viewer;
    }
    if (!viewerFound || (!view.pendingElection && view.members.front().storedPresence != Presence::Online)) return false;
    const auto leader = !view.pendingElection && view.members.front().eligible ? view.members.front().character : 0;
    return view.effectiveLeader == leader;
}

namespace detail {
inline void Put(std::vector<uint8_t>& out,uint64_t value,unsigned bytes)
{ for (unsigned i = 0; i < bytes; ++i) out.push_back(uint8_t(value >> (8 * i))); }
class Reader {
public:
    Reader(const uint8_t* data,std::size_t size) : data_(data), size_(size) {}
    bool Get(uint64_t& value,unsigned bytes) {
        if (bytes > size_ - position_) return false;
        value = 0;
        for (unsigned i = 0; i < bytes; ++i) value |= uint64_t(data_[position_++]) << (8 * i);
        return true;
    }
    bool Text(std::string& value,std::size_t bytes) {
        if (bytes > MaxNameBytes || bytes > size_ - position_) return false;
        value.assign(reinterpret_cast<const char*>(data_ + position_),bytes); position_ += bytes; return true;
    }
    bool End() const { return position_ == size_; }
private:
    const uint8_t* data_;
    std::size_t size_, position_ = 0;
};
}

inline bool Encode(const View& view,std::vector<uint8_t>& out)
{
    if (!Valid(view)) return false;
    std::vector<uint8_t> bytes; bytes.reserve(MaxBodyBytes);
    const auto put = [&](uint64_t value,unsigned count) { detail::Put(bytes,value,count); };
    put(view.version,2); put(uint8_t(view.status),1); put(view.requestId,4); put(view.serial,8);
    put(view.viewer,8); put(view.party,8); put(view.generation,8); put(view.pendingElection,1);
    put(view.effectiveLeader,8); put(view.members.size(),1);
    for (const auto& member : view.members) {
        put(member.character,8); put(member.membershipEpoch,8); put(member.presenceSeq,8); put(uint8_t(member.storedPresence),1);
        put(member.eligible,1); put(member.node,8); put(member.localAlias,4); put(member.graceRemainingMs,4);
        put(member.name.size(),1); bytes.insert(bytes.end(),member.name.begin(),member.name.end());
    }
    out.swap(bytes); return true;
}
inline bool Decode(const void* data,std::size_t size,View& out)
{
    if (!data || size < HeaderBytes || size > MaxBodyBytes) return false;
    detail::Reader reader(static_cast<const uint8_t*>(data),size); View value;
    uint64_t field = 0;
    if (!reader.Get(field,2)) return false;
    value.version = uint16_t(field);
    if (!reader.Get(field,1)) return false;
    value.status = Status(field);
    if (!reader.Get(field,4)) return false;
    value.requestId = uint32_t(field);
    if (!reader.Get(value.serial,8) || !reader.Get(value.viewer,8) || !reader.Get(value.party,8) ||
        !reader.Get(value.generation,8) || !reader.Get(field,1) || field > 1) return false;
    value.pendingElection = field != 0;
    if (!reader.Get(value.effectiveLeader,8) || !reader.Get(field,1) || field > MaxMembers) return false;
    const auto count = std::size_t(field);
    for (std::size_t i = 0; i < count; ++i) {
        Member member;
        if (!reader.Get(member.character,8) || !reader.Get(member.membershipEpoch,8) ||
            !reader.Get(member.presenceSeq,8) || !reader.Get(field,1)) return false;
        member.storedPresence = Presence(field);
        if (!reader.Get(field,1) || field > 1) return false;
        member.eligible = field != 0;
        if (!reader.Get(member.node,8) || !reader.Get(field,4)) return false;
        member.localAlias = uint32_t(field);
        if (!reader.Get(field,4)) return false;
        member.graceRemainingMs = uint32_t(field);
        if (!reader.Get(field,1) || !reader.Text(member.name,std::size_t(field))) return false;
        value.members.push_back(std::move(member));
    }
    if (!reader.End() || !Valid(value)) return false;
    out = std::move(value); return true;
}

inline constexpr std::size_t VitalsHeaderBytes = 35, VitalsMemberBytes = 41;
inline constexpr std::size_t MaxVitalsBytes = VitalsHeaderBytes + MaxMembers * VitalsMemberBytes;
struct Health {
    uint64_t character = 0, membershipEpoch = 0, presenceSeq = 0;
    int32_t hp = 0, maxHp = 0, shield = 0, maxShield = 0;
    bool shieldAvailable = false;
};
struct Vitals {
    uint16_t version = Version;
    uint64_t party = 0, generation = 0, viewSerial = 0, serial = 0;
    std::vector<Health> members; // full set of known current samples; missing = unknown
};
inline bool Valid(const Vitals& value)
{
    if (value.version != Version || !value.party || !value.generation || !value.viewSerial || !value.serial ||
        value.members.size() > MaxMembers) return false;
    for (std::size_t i = 0; i < value.members.size(); ++i) {
        const auto& h = value.members[i];
        if (!Character(h.character) || !h.membershipEpoch || !h.presenceSeq || h.hp < 0 || h.maxHp <= 0 ||
            h.hp > h.maxHp || h.shield < 0 || h.maxShield < 0 || h.shield > h.maxShield ||
            (!h.shieldAvailable && (h.shield || h.maxShield))) return false;
        for (std::size_t j = 0; j < i; ++j) if (value.members[j].character == h.character) return false;
    }
    return true;
}
inline bool Encode(const Vitals& value,std::vector<uint8_t>& out)
{
    if (!Valid(value)) return false;
    std::vector<uint8_t> bytes; bytes.reserve(MaxVitalsBytes);
    const auto put = [&](uint64_t field,unsigned count) { detail::Put(bytes,field,count); };
    put(value.version,2); put(value.party,8); put(value.generation,8);
    put(value.viewSerial,8); put(value.serial,8); put(value.members.size(),1);
    for (const auto& h : value.members) {
        put(h.character,8); put(h.membershipEpoch,8); put(h.presenceSeq,8);
        put(uint32_t(h.hp),4); put(uint32_t(h.maxHp),4); put(uint32_t(h.shield),4); put(uint32_t(h.maxShield),4);
        put(h.shieldAvailable,1);
    }
    out.swap(bytes); return true;
}
inline bool Decode(const void* data,std::size_t size,Vitals& out)
{
    if (!data || size < VitalsHeaderBytes || size > MaxVitalsBytes) return false;
    detail::Reader reader(static_cast<const uint8_t*>(data),size); Vitals value; uint64_t field = 0;
    if (!reader.Get(field,2)) return false;
    value.version = uint16_t(field);
    if (!reader.Get(value.party,8) || !reader.Get(value.generation,8) || !reader.Get(value.viewSerial,8) ||
        !reader.Get(value.serial,8) || !reader.Get(field,1) || field > MaxMembers) return false;
    const auto count = std::size_t(field);
    for (std::size_t i = 0; i < count; ++i) {
        Health h;
        if (!reader.Get(h.character,8) || !reader.Get(h.membershipEpoch,8) || !reader.Get(h.presenceSeq,8)) return false;
        for (int32_t* number : {&h.hp,&h.maxHp,&h.shield,&h.maxShield}) {
            if (!reader.Get(field,4) || field > uint64_t(INT32_MAX)) return false;
            *number = int32_t(field);
        }
        if (!reader.Get(field,1) || field > 1) return false;
        h.shieldAvailable = field != 0; value.members.push_back(h);
    }
    if (!reader.End() || !Valid(value)) return false;
    out = std::move(value); return true;
}

} // namespace PartyViewRules
