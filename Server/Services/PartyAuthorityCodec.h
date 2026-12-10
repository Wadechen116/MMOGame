#pragma once

// Internal service RPC syntax only. A Grant is a candidate snapshot, never an
// authorization capability; session ACLs and the authority store decide access.
#include "../Core/PartyAuthorityCore.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mmo::services {
namespace party_rpc_core = mmo::core::partyauth;

inline constexpr uint16_t PartyRpcSchemaVersion = 1;
inline constexpr std::size_t PartyRpcMaxPayloadBytes = 1024;

enum class PartyRpcType : uint16_t {
    Mutation = 200, MutationResult = 201, CurrentGrant = 202,
    CurrentGrantResult = 203, AuthorizeDelivery = 204, AuthorizeDeliveryResult = 205
};
enum class PartyRpcStatus : uint16_t { Ok = 0, Unauthorized = 1, Unavailable = 2 };

struct PartyMutation {
    uint64_t world = 0;
    uint64_t actorLeaseEpoch = 0; // distinct from sessionGeneration; the backend must verify the actual fence.
    party_rpc_core::RequestIdentity request;
    party_rpc_core::RequestBody body;
};
struct PartyMutationSummary {
    party_rpc_core::Result result = party_rpc_core::Result::Ok;
    bool replayed = false;
    party_rpc_core::PartyId party = 0;
    uint64_t generation = 0,inviteId = 0,epoch = 0;
    bool invitationsChanged = false;
};
struct PartyMutationResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    PartyMutation mutation;
    std::optional<PartyMutationSummary> outcome;
};
struct PartyGrantRequest { uint64_t world = 0; party_rpc_core::CharId sender = 0,recipient = 0; };
struct PartyGrantResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    PartyGrantRequest query;
    std::optional<party_rpc_core::Grant> grant;
};
struct PartyAuthorizeRequest { uint64_t world = 0; party_rpc_core::Grant grant; };
struct PartyAuthorizeResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    PartyAuthorizeRequest authorization;
    std::optional<party_rpc_core::Result> result;
};
using PartyRpcMessage = std::variant<PartyMutation,PartyMutationResult,PartyGrantRequest,
                                    PartyGrantResult,PartyAuthorizeRequest,PartyAuthorizeResult>;

inline bool SamePartyMutation(const PartyMutation& a,const PartyMutation& b)
{
    return a.world == b.world && a.actorLeaseEpoch == b.actorLeaseEpoch && a.request.actor == b.request.actor &&
        a.request.sessionGeneration == b.request.sessionGeneration && a.request.requestId == b.request.requestId && a.body == b.body;
}
inline bool SamePartyGrantRequest(const PartyGrantRequest& a,const PartyGrantRequest& b)
{ return a.world == b.world && a.sender == b.sender && a.recipient == b.recipient; }
inline bool SamePartyGrantParty(const party_rpc_core::GrantParty& a,const party_rpc_core::GrantParty& b)
{ return a.id == b.id && a.membershipEpoch == b.membershipEpoch && a.sessionGeneration == b.sessionGeneration; }
inline bool SamePartyGrant(const party_rpc_core::Grant& a,const party_rpc_core::Grant& b)
{
    return a.party == b.party && a.partyGeneration == b.partyGeneration &&
        SamePartyGrantParty(a.sender,b.sender) && SamePartyGrantParty(a.recipient,b.recipient);
}
inline bool SamePartyAuthorizeRequest(const PartyAuthorizeRequest& a,const PartyAuthorizeRequest& b)
{ return a.world == b.world && SamePartyGrant(a.grant,b.grant); }
inline bool SamePartyMutationSummary(const PartyMutationSummary& a,const PartyMutationSummary& b)
{
    return a.result == b.result && a.replayed == b.replayed && a.party == b.party && a.generation == b.generation &&
        a.inviteId == b.inviteId && a.epoch == b.epoch && a.invitationsChanged == b.invitationsChanged;
}

namespace party_rpc_detail {
namespace pa = party_rpc_core;
inline bool World(uint64_t world) { return world && world <= uint64_t(std::numeric_limits<int64_t>::max()); }
inline bool Valid(PartyRpcStatus status) { return static_cast<uint16_t>(status) <= 2; }
inline bool Valid(pa::Result result) { return static_cast<uint8_t>(result) <= 26; }
inline bool Valid(const PartyMutation& v)
{
    if (!World(v.world) || !v.actorLeaseEpoch || v.request.actor <= 0 || !v.request.sessionGeneration || !v.request.requestId) return false;
    switch (v.body.op) {
    case pa::Op::Create: case pa::Op::Leave: return v.body.target == 0 && v.body.inviteId == 0;
    case pa::Op::Invite: case pa::Op::Kick: case pa::Op::Delegate: return v.body.target > 0 && v.body.inviteId == 0;
    case pa::Op::Accept: case pa::Op::Decline: return v.body.target == 0 && v.body.inviteId != 0;
    }
    return false;
}
inline bool Valid(const PartyMutationSummary& v) { return Valid(v.result) && v.party >= 0; }
inline bool Valid(const PartyMutationResult& v)
{
    return Valid(v.status) && Valid(v.mutation) && (v.status == PartyRpcStatus::Ok ?
        v.outcome && Valid(*v.outcome) : !v.outcome);
}
inline bool Valid(const PartyGrantRequest& v) { return World(v.world) && v.sender > 0 && v.recipient > 0; }
inline bool Valid(const pa::Grant& v) { return v.party >= 0 && v.sender.id > 0 && v.recipient.id > 0; }
inline bool Valid(const PartyGrantResult& v)
{
    return Valid(v.status) && Valid(v.query) && (v.status == PartyRpcStatus::Ok ?
        v.grant && Valid(*v.grant) && v.grant->sender.id == v.query.sender && v.grant->recipient.id == v.query.recipient : !v.grant);
}
inline bool Valid(const PartyAuthorizeRequest& v) { return World(v.world) && Valid(v.grant); }
inline bool Valid(const PartyAuthorizeResult& v)
{
    return Valid(v.status) && Valid(v.authorization) && (v.status == PartyRpcStatus::Ok ?
        v.result && Valid(*v.result) : !v.result);
}
inline uint16_t TypeOf(const PartyMutation&) { return uint16_t(PartyRpcType::Mutation); }
inline uint16_t TypeOf(const PartyMutationResult&) { return uint16_t(PartyRpcType::MutationResult); }
inline uint16_t TypeOf(const PartyGrantRequest&) { return uint16_t(PartyRpcType::CurrentGrant); }
inline uint16_t TypeOf(const PartyGrantResult&) { return uint16_t(PartyRpcType::CurrentGrantResult); }
inline uint16_t TypeOf(const PartyAuthorizeRequest&) { return uint16_t(PartyRpcType::AuthorizeDelivery); }
inline uint16_t TypeOf(const PartyAuthorizeResult&) { return uint16_t(PartyRpcType::AuthorizeDeliveryResult); }

class Writer {
public:
    Writer() { Number(PartyRpcSchemaVersion); Number(uint16_t(0)); }
    template<class U> void Number(U value)
    {
        static_assert(std::is_unsigned<U>::value && sizeof(U) <= 8,"unsigned wire integers only");
        for (std::size_t i = 0; i < sizeof(U); ++i) bytes_.push_back(uint8_t((uint64_t(value) >> (8*i)) & 255));
    }
    void Signed(int64_t value) { Number(uint64_t(value)); } // Valid() rejects negative identifiers before encoding.
    void Boolean(bool value) { Number(uint8_t(value ? 1 : 0)); }
    std::vector<uint8_t> Finish() { return std::move(bytes_); }
private:
    std::vector<uint8_t> bytes_;
};
inline void Write(Writer& w,const PartyMutation& v)
{
    w.Number(v.world); w.Number(v.actorLeaseEpoch); w.Signed(v.request.actor); w.Number(v.request.sessionGeneration); w.Number(v.request.requestId);
    w.Number(uint8_t(v.body.op)); w.Signed(v.body.target); w.Number(v.body.inviteId); w.Number(v.body.expectedGeneration);
}
inline void Write(Writer& w,const PartyMutationSummary& v)
{
    w.Number(uint8_t(v.result)); w.Boolean(v.replayed); w.Signed(v.party); w.Number(v.generation);
    w.Number(v.inviteId); w.Number(v.epoch); w.Boolean(v.invitationsChanged);
}
inline void Write(Writer& w,const PartyMutationResult& v)
{ w.Number(uint16_t(v.status)); Write(w,v.mutation); if (v.outcome) Write(w,*v.outcome); }
inline void Write(Writer& w,const PartyGrantRequest& v) { w.Number(v.world); w.Signed(v.sender); w.Signed(v.recipient); }
inline void Write(Writer& w,const pa::GrantParty& v) { w.Signed(v.id); w.Number(v.membershipEpoch); w.Number(v.sessionGeneration); }
inline void Write(Writer& w,const pa::Grant& v)
{ w.Signed(v.party); w.Number(v.partyGeneration); Write(w,v.sender); Write(w,v.recipient); }
inline void Write(Writer& w,const PartyGrantResult& v)
{ w.Number(uint16_t(v.status)); Write(w,v.query); if (v.grant) Write(w,*v.grant); }
inline void Write(Writer& w,const PartyAuthorizeRequest& v) { w.Number(v.world); Write(w,v.grant); }
inline void Write(Writer& w,const PartyAuthorizeResult& v)
{ w.Number(uint16_t(v.status)); Write(w,v.authorization); if (v.result) w.Number(uint8_t(*v.result)); }

class Reader {
public:
    explicit Reader(const std::vector<uint8_t>& bytes) : bytes_(bytes) {}
    template<class U> bool Number(U& value)
    {
        static_assert(std::is_unsigned<U>::value && sizeof(U) <= 8,"unsigned wire integers only");
        if (bytes_.size()-offset_ < sizeof(U)) return false;
        uint64_t result = 0;
        for (std::size_t i = 0; i < sizeof(U); ++i) result |= uint64_t(bytes_[offset_++]) << (8*i);
        value = U(result); return true;
    }
    bool Signed(int64_t& value)
    {
        uint64_t raw = 0;
        if (!Number(raw) || raw > uint64_t(std::numeric_limits<int64_t>::max())) return false;
        value = int64_t(raw); return true;
    }
    bool Boolean(bool& value)
    {
        uint8_t raw = 0; if (!Number(raw) || raw > 1) return false;
        value = raw != 0; return true;
    }
    bool End() const { return offset_ == bytes_.size(); }
private:
    const std::vector<uint8_t>& bytes_;
    std::size_t offset_ = 0;
};
inline bool Read(Reader& r,PartyMutation& v)
{
    uint8_t op = 0;
    if (!r.Number(v.world) || !r.Number(v.actorLeaseEpoch) || !r.Signed(v.request.actor) || !r.Number(v.request.sessionGeneration) ||
        !r.Number(v.request.requestId) || !r.Number(op) || !r.Signed(v.body.target) ||
        !r.Number(v.body.inviteId) || !r.Number(v.body.expectedGeneration)) return false;
    v.body.op = pa::Op(op); return true;
}
inline bool Read(Reader& r,PartyMutationSummary& v)
{
    uint8_t result = 0;
    if (!r.Number(result) || !r.Boolean(v.replayed) || !r.Signed(v.party) || !r.Number(v.generation) ||
        !r.Number(v.inviteId) || !r.Number(v.epoch) || !r.Boolean(v.invitationsChanged)) return false;
    v.result = pa::Result(result); return true;
}
inline bool Read(Reader& r,PartyMutationResult& v)
{
    uint16_t status = 0; if (!r.Number(status) || !Read(r,v.mutation)) return false;
    v.status = PartyRpcStatus(status);
    if (v.status == PartyRpcStatus::Ok) { PartyMutationSummary o; if (!Read(r,o)) return false; v.outcome = o; }
    return true;
}
inline bool Read(Reader& r,PartyGrantRequest& v) { return r.Number(v.world) && r.Signed(v.sender) && r.Signed(v.recipient); }
inline bool Read(Reader& r,pa::GrantParty& v) { return r.Signed(v.id) && r.Number(v.membershipEpoch) && r.Number(v.sessionGeneration); }
inline bool Read(Reader& r,pa::Grant& v)
{ return r.Signed(v.party) && r.Number(v.partyGeneration) && Read(r,v.sender) && Read(r,v.recipient); }
inline bool Read(Reader& r,PartyGrantResult& v)
{
    uint16_t status = 0; if (!r.Number(status) || !Read(r,v.query)) return false;
    v.status = PartyRpcStatus(status);
    if (v.status == PartyRpcStatus::Ok) { pa::Grant g; if (!Read(r,g)) return false; v.grant = g; }
    return true;
}
inline bool Read(Reader& r,PartyAuthorizeRequest& v) { return r.Number(v.world) && Read(r,v.grant); }
inline bool Read(Reader& r,PartyAuthorizeResult& v)
{
    uint16_t status = 0; if (!r.Number(status) || !Read(r,v.authorization)) return false;
    v.status = PartyRpcStatus(status);
    if (v.status == PartyRpcStatus::Ok) { uint8_t result = 0; if (!r.Number(result)) return false; v.result = pa::Result(result); }
    return true;
}
template<class T> bool ReadMessage(Reader& r,PartyRpcMessage& output)
{ T value; if (!Read(r,value) || !r.End() || !Valid(value)) return false; output = std::move(value); return true; }
} // namespace party_rpc_detail

inline uint16_t PartyRpcTypeOf(const PartyRpcMessage& message)
{ return std::visit([](const auto& value) { return party_rpc_detail::TypeOf(value); },message); }
inline bool ValidPartyRpc(const PartyRpcMessage& message)
{ return std::visit([](const auto& value) { return party_rpc_detail::Valid(value); },message); }
inline std::vector<uint8_t> EncodePartyRpc(const PartyRpcMessage& message)
{
    if (!ValidPartyRpc(message)) throw std::invalid_argument("invalid party authority RPC payload");
    party_rpc_detail::Writer writer;
    std::visit([&writer](const auto& value) { party_rpc_detail::Write(writer,value); },message);
    auto bytes = writer.Finish();
    if (bytes.size() > PartyRpcMaxPayloadBytes) throw std::invalid_argument("party authority RPC payload too large");
    return bytes;
}
inline bool DecodePartyRpc(uint16_t type,const std::vector<uint8_t>& bytes,PartyRpcMessage& output)
{
    if (bytes.size() < 4 || bytes.size() > PartyRpcMaxPayloadBytes) return false;
    party_rpc_detail::Reader reader(bytes);
    uint16_t version = 0,reserved = 0;
    if (!reader.Number(version) || !reader.Number(reserved) || version != PartyRpcSchemaVersion || reserved) return false;
    // ReadMessage assigns only after complete parsing and canonical validation.
    switch (PartyRpcType(type)) {
    case PartyRpcType::Mutation: return party_rpc_detail::ReadMessage<PartyMutation>(reader,output);
    case PartyRpcType::MutationResult: return party_rpc_detail::ReadMessage<PartyMutationResult>(reader,output);
    case PartyRpcType::CurrentGrant: return party_rpc_detail::ReadMessage<PartyGrantRequest>(reader,output);
    case PartyRpcType::CurrentGrantResult: return party_rpc_detail::ReadMessage<PartyGrantResult>(reader,output);
    case PartyRpcType::AuthorizeDelivery: return party_rpc_detail::ReadMessage<PartyAuthorizeRequest>(reader,output);
    case PartyRpcType::AuthorizeDeliveryResult: return party_rpc_detail::ReadMessage<PartyAuthorizeResult>(reader,output);
    }
    return false;
}
} // namespace mmo::services
