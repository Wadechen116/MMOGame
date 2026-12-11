#pragma once

// Internal schema-2 syntax only: no session gate, DAL calls, or authorization.
// Transport peer identity is deliberately absent from these payload DTOs.
#include "PartyAuthorityCodec.h"

namespace mmo::services::partybound {
inline constexpr uint16_t SchemaVersion = 2;
inline constexpr std::size_t MaxPayloadBytes = 1024;
enum class Type : uint16_t {
    Mutation = 208, MutationResult = 209, AuthorizeGrant = 210,
    AuthorizeGrantResult = 211, AuthorizeDelivery = 212, AuthorizeDeliveryResult = 213,
    FinalizePresence = 214, FinalizePresenceResult = 215
};
enum class DomainResult : uint8_t {
    Ok = 0, InvalidId = 1, SelfTarget = 2, NotLeader = 3, NotMember = 4,
    TargetInParty = 5, PartyFull = 6, InvitePending = 7, NoInvite = 8,
    Expired = 9, InviteStale = 10, CapReached = 11, IdsExhausted = 12,
    InviteMismatch = 13, AlreadyInParty = 14, StaleGeneration = 15,
    RequestConflict = 16, RequestExpired = 17, StaleSession = 18, InvalidTime = 19,
    NoSuchParty = 20, SenderNotMember = 21, RecipientNotMember = 22,
    SenderEpochMismatch = 23, RecipientEpochMismatch = 24, NoPresence = 25,
    SessionMismatch = 26, PeerUnauthorized = 27, NoCharacter = 28,
    LeaseNotOwner = 29, LeaseExpired = 30, BindingMismatch = 31,
    SenderUnbound = 32, RecipientUnbound = 33, LeaderPending = 34,
    TargetUnbound = 35, TransferDeadline = 36
};
struct ActorBinding {
    int64_t actor = 0;
    uint64_t leaseEpoch = 0, sessionGeneration = 0, presenceSeq = 0;
};
struct Mutation {
    uint64_t world = 0;
    ActorBinding who;
    uint64_t requestId = 0;
    party_rpc_core::RequestBody body;
};
struct Summary {
    DomainResult result = DomainResult::Ok;
    bool replayed = false;
    int64_t party = 0;
    uint64_t generation = 0, inviteId = 0, epoch = 0;
    bool invitationsChanged = false;
};
struct MutationResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    Mutation mutation;
    std::optional<Summary> outcome;
};
struct GrantParty {
    int64_t id = 0;
    uint64_t membershipEpoch = 0, node = 0, boot = 0, leaseEpoch = 0, presenceSeq = 0;
};
struct Grant {
    int64_t party = 0;
    uint64_t partyGeneration = 0;
    GrantParty sender, recipient;
};
struct GrantRequest { uint64_t world = 0; int64_t sender = 0, recipient = 0; };
struct GrantResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    GrantRequest query;
    std::optional<DomainResult> result;
    std::optional<Grant> grant;
};
struct AuthorizeRequest { uint64_t world = 0; Grant grant; };
struct AuthorizeResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    AuthorizeRequest authorization;
    std::optional<DomainResult> result;
};
struct PresenceClaim {
    uint64_t world = 0;
    int64_t who = 0;
    uint64_t leaseEpoch = 0, sessionGeneration = 0;
};
struct PresenceReceipt {
    DomainResult result = DomainResult::Ok;
    uint64_t presenceSeq = 0;
    bool replayed = false, graceExpiredLeave = false;
};
struct PresenceResult {
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    PresenceClaim claim;
    std::optional<PresenceReceipt> receipt;
};
using Message = std::variant<Mutation, MutationResult, GrantRequest, GrantResult, AuthorizeRequest, AuthorizeResult, PresenceClaim, PresenceResult>;

inline bool SameActorBinding(const ActorBinding& a, const ActorBinding& b)
{ return a.actor == b.actor && a.leaseEpoch == b.leaseEpoch && a.sessionGeneration == b.sessionGeneration && a.presenceSeq == b.presenceSeq; }
inline bool SameMutation(const Mutation& a, const Mutation& b)
{ return a.world == b.world && SameActorBinding(a.who,b.who) && a.requestId == b.requestId && a.body == b.body; }
inline bool SameSummary(const Summary& a, const Summary& b)
{ return a.result == b.result && a.replayed == b.replayed && a.party == b.party && a.generation == b.generation && a.inviteId == b.inviteId && a.epoch == b.epoch && a.invitationsChanged == b.invitationsChanged; }
inline bool SameGrantParty(const GrantParty& a, const GrantParty& b)
{ return a.id == b.id && a.membershipEpoch == b.membershipEpoch && a.node == b.node && a.boot == b.boot && a.leaseEpoch == b.leaseEpoch && a.presenceSeq == b.presenceSeq; }
inline bool SameGrant(const Grant& a, const Grant& b)
{ return a.party == b.party && a.partyGeneration == b.partyGeneration && SameGrantParty(a.sender,b.sender) && SameGrantParty(a.recipient,b.recipient); }
inline bool SameGrantRequest(const GrantRequest& a, const GrantRequest& b)
{ return a.world == b.world && a.sender == b.sender && a.recipient == b.recipient; }
inline bool SameAuthorizeRequest(const AuthorizeRequest& a, const AuthorizeRequest& b)
{ return a.world == b.world && SameGrant(a.grant,b.grant); }
inline bool SamePresenceClaim(const PresenceClaim& a, const PresenceClaim& b)
{ return a.world == b.world && a.who == b.who && a.leaseEpoch == b.leaseEpoch && a.sessionGeneration == b.sessionGeneration; }
inline bool SamePresenceReceipt(const PresenceReceipt& a, const PresenceReceipt& b)
{ return a.result == b.result && a.presenceSeq == b.presenceSeq && a.replayed == b.replayed && a.graceExpiredLeave == b.graceExpiredLeave; }

inline bool ValidWorld(uint64_t value)
{ return value != 0 && value <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()); }
inline bool Valid(PartyRpcStatus value)
{ return value == PartyRpcStatus::Ok || value == PartyRpcStatus::Unauthorized || value == PartyRpcStatus::Unavailable; }
inline bool Valid(DomainResult value) { return static_cast<uint8_t>(value) <= 36; }
inline bool Valid(const ActorBinding& value)
{ return value.actor > 0 && value.leaseEpoch && value.sessionGeneration && value.presenceSeq; }
inline bool Valid(const Mutation& value)
{
    if (!ValidWorld(value.world) || !Valid(value.who) || !value.requestId) return false;
    using Op = party_rpc_core::Op;
    switch (value.body.op) {
    case Op::Create: case Op::Leave: return value.body.target == 0 && value.body.inviteId == 0;
    case Op::Invite: case Op::Kick: case Op::Delegate: return value.body.target > 0 && value.body.inviteId == 0;
    case Op::Accept: case Op::Decline: return value.body.target == 0 && value.body.inviteId != 0;
    }
    return false;
}
inline bool Valid(const Summary& value) { return Valid(value.result) && value.party >= 0; }
inline bool Valid(const MutationResult& value)
{
    return Valid(value.status) && Valid(value.mutation) && (value.status == PartyRpcStatus::Ok ?
        value.outcome && Valid(*value.outcome) : !value.outcome);
}
inline bool Valid(const GrantParty& value)
{ return value.id > 0 && value.membershipEpoch && value.node && value.boot && value.leaseEpoch && value.presenceSeq; }
inline bool Valid(const Grant& value)
{ return value.party > 0 && value.partyGeneration && Valid(value.sender) && Valid(value.recipient); }
inline bool Valid(const GrantRequest& value)
{ return ValidWorld(value.world) && value.sender > 0 && value.recipient > 0; }
inline bool Valid(const GrantResult& value)
{
    if (!Valid(value.status) || !Valid(value.query)) return false;
    if (value.status != PartyRpcStatus::Ok) return !value.result && !value.grant;
    if (!value.result || !Valid(*value.result)) return false;
    if (*value.result != DomainResult::Ok) return !value.grant;
    return value.grant && Valid(*value.grant) && value.grant->sender.id == value.query.sender &&
        value.grant->recipient.id == value.query.recipient;
}
inline bool Valid(const AuthorizeRequest& value) { return ValidWorld(value.world) && Valid(value.grant); }
inline bool Valid(const AuthorizeResult& value)
{
    return Valid(value.status) && Valid(value.authorization) && (value.status == PartyRpcStatus::Ok ?
        value.result && Valid(*value.result) : !value.result);
}
inline bool Valid(const PresenceClaim& value)
{ return ValidWorld(value.world) && value.who > 0 && value.leaseEpoch && value.sessionGeneration; }
inline bool Valid(const PresenceReceipt& value)
{
    if (!Valid(value.result)) return false;
    if (value.result != DomainResult::Ok) return !value.presenceSeq && !value.replayed && !value.graceExpiredLeave;
    // Grace describes work in this transaction, never historical replay proof.
    return value.presenceSeq && !(value.replayed && value.graceExpiredLeave);
}
inline bool Valid(const PresenceResult& value)
{
    return Valid(value.status) && Valid(value.claim) && (value.status == PartyRpcStatus::Ok ?
        value.receipt && Valid(*value.receipt) : !value.receipt);
}
inline bool Valid(const Message& value) { return std::visit([](const auto& v) { return Valid(v); }, value); }
inline uint16_t TypeOf(const Message& value) { return static_cast<uint16_t>(208 + value.index()); }

namespace detail {
struct Writer {
    std::vector<uint8_t> bytes;
    void Put(uint64_t value, unsigned count)
    { for (unsigned i=0; i<count; ++i) bytes.push_back(static_cast<uint8_t>(value >> (8*i))); }
    void Request(const Mutation& value)
    {
        Put(value.world,8); Put(static_cast<uint64_t>(value.who.actor),8);
        Put(value.who.leaseEpoch,8); Put(value.who.sessionGeneration,8); Put(value.who.presenceSeq,8);
        Put(value.requestId,8); Put(static_cast<uint8_t>(value.body.op),1);
        Put(static_cast<uint64_t>(value.body.target),8); Put(value.body.inviteId,8); Put(value.body.expectedGeneration,8);
    }
    void Side(const GrantParty& value)
    { Put(static_cast<uint64_t>(value.id),8); Put(value.membershipEpoch,8); Put(value.node,8); Put(value.boot,8); Put(value.leaseEpoch,8); Put(value.presenceSeq,8); }
    void GrantValue(const Grant& value)
    { Put(static_cast<uint64_t>(value.party),8); Put(value.partyGeneration,8); Side(value.sender); Side(value.recipient); }
    void Request(const GrantRequest& value)
    { Put(value.world,8); Put(static_cast<uint64_t>(value.sender),8); Put(static_cast<uint64_t>(value.recipient),8); }
    void Request(const AuthorizeRequest& value) { Put(value.world,8); GrantValue(value.grant); }
    void Request(const PresenceClaim& value)
    { Put(value.world,8); Put(static_cast<uint64_t>(value.who),8); Put(value.leaseEpoch,8); Put(value.sessionGeneration,8); }
    void Outcome(const Summary& value)
    { Put(static_cast<uint8_t>(value.result),1); Put(value.replayed,1); Put(static_cast<uint64_t>(value.party),8); Put(value.generation,8); Put(value.inviteId,8); Put(value.epoch,8); Put(value.invitationsChanged,1); }
    void Receipt(const PresenceReceipt& value)
    { Put(static_cast<uint8_t>(value.result),1); Put(value.presenceSeq,8); Put(value.replayed,1); Put(value.graceExpiredLeave,1); }
};
struct Reader {
    const std::vector<uint8_t>& bytes;
    std::size_t offset = 0;
    bool ok = true;
    uint64_t Get(unsigned count)
    {
        if (count > bytes.size() - offset) { ok=false; return 0; }
        uint64_t value=0;
        for (unsigned i=0; i<count; ++i) value |= uint64_t(bytes[offset++]) << (8*i);
        return value;
    }
    int64_t Id()
    {
        const auto value=Get(8);
        if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) { ok=false; return 0; }
        return static_cast<int64_t>(value);
    }
    bool Bool() { const auto value=Get(1); if (value>1) ok=false; return value==1; }
    Mutation MutationValue()
    {
        Mutation v; v.world=Get(8); v.who.actor=Id(); v.who.leaseEpoch=Get(8);
        v.who.sessionGeneration=Get(8); v.who.presenceSeq=Get(8); v.requestId=Get(8);
        v.body.op=static_cast<party_rpc_core::Op>(Get(1)); v.body.target=Id();
        v.body.inviteId=Get(8); v.body.expectedGeneration=Get(8); return v;
    }
    GrantParty Side()
    { GrantParty v; v.id=Id(); v.membershipEpoch=Get(8); v.node=Get(8); v.boot=Get(8); v.leaseEpoch=Get(8); v.presenceSeq=Get(8); return v; }
    Grant GrantValue()
    { Grant v; v.party=Id(); v.partyGeneration=Get(8); v.sender=Side(); v.recipient=Side(); return v; }
    GrantRequest Query()
    { GrantRequest v; v.world=Get(8); v.sender=Id(); v.recipient=Id(); return v; }
    AuthorizeRequest Authorization()
    { AuthorizeRequest v; v.world=Get(8); v.grant=GrantValue(); return v; }
    Summary Outcome()
    { Summary v; v.result=static_cast<DomainResult>(Get(1)); v.replayed=Bool(); v.party=Id(); v.generation=Get(8); v.inviteId=Get(8); v.epoch=Get(8); v.invitationsChanged=Bool(); return v; }
    PresenceClaim Claim()
    { PresenceClaim v; v.world=Get(8); v.who=Id(); v.leaseEpoch=Get(8); v.sessionGeneration=Get(8); return v; }
    PresenceReceipt Receipt()
    { PresenceReceipt v; v.result=static_cast<DomainResult>(Get(1)); v.presenceSeq=Get(8); v.replayed=Bool(); v.graceExpiredLeave=Bool(); return v; }
};
} // namespace detail

inline std::vector<uint8_t> Encode(const Message& value)
{
    if (!Valid(value)) throw std::invalid_argument("invalid party bound message");
    detail::Writer writer; writer.bytes.reserve(143); writer.Put(SchemaVersion,2); writer.Put(0,2);
    std::visit([&](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T,Mutation> || std::is_same_v<T,GrantRequest> || std::is_same_v<T,AuthorizeRequest> || std::is_same_v<T,PresenceClaim>) writer.Request(v);
        else {
            if constexpr (std::is_same_v<T,MutationResult>) writer.Request(v.mutation);
            else if constexpr (std::is_same_v<T,GrantResult>) writer.Request(v.query);
            else if constexpr (std::is_same_v<T,AuthorizeResult>) writer.Request(v.authorization);
            else writer.Request(v.claim);
            writer.Put(static_cast<uint16_t>(v.status),2);
            if (v.status == PartyRpcStatus::Ok) {
                if constexpr (std::is_same_v<T,MutationResult>) writer.Outcome(*v.outcome);
                else if constexpr (std::is_same_v<T,PresenceResult>) writer.Receipt(*v.receipt);
                else {
                    writer.Put(static_cast<uint8_t>(*v.result),1);
                    if constexpr (std::is_same_v<T,GrantResult>) if (*v.result == DomainResult::Ok) writer.GrantValue(*v.grant);
                }
            }
        }
    }, value);
    return std::move(writer.bytes);
}
inline bool Decode(uint16_t type, const std::vector<uint8_t>& bytes, Message& output)
{
    if (bytes.size()>MaxPayloadBytes || bytes.size()<4 || type<208 || type>215) return false;
    detail::Reader reader{bytes};
    if (reader.Get(2)!=SchemaVersion || reader.Get(2)!=0) return false;
    Message decoded;
    switch (static_cast<Type>(type)) {
    case Type::Mutation: decoded=reader.MutationValue(); break;
    case Type::MutationResult: {
        MutationResult v; v.mutation=reader.MutationValue(); v.status=static_cast<PartyRpcStatus>(reader.Get(2));
        if (v.status==PartyRpcStatus::Ok) v.outcome=reader.Outcome();
        decoded=std::move(v); break;
    }
    case Type::AuthorizeGrant: decoded=reader.Query(); break;
    case Type::AuthorizeGrantResult: {
        GrantResult v; v.query=reader.Query(); v.status=static_cast<PartyRpcStatus>(reader.Get(2));
        if (v.status==PartyRpcStatus::Ok) {
            v.result=static_cast<DomainResult>(reader.Get(1));
            if (*v.result==DomainResult::Ok) v.grant=reader.GrantValue();
        }
        decoded=std::move(v); break;
    }
    case Type::AuthorizeDelivery: decoded=reader.Authorization(); break;
    case Type::AuthorizeDeliveryResult: {
        AuthorizeResult v; v.authorization=reader.Authorization(); v.status=static_cast<PartyRpcStatus>(reader.Get(2));
        if (v.status==PartyRpcStatus::Ok) v.result=static_cast<DomainResult>(reader.Get(1));
        decoded=std::move(v); break;
    }
    case Type::FinalizePresence: decoded=reader.Claim(); break;
    case Type::FinalizePresenceResult: {
        PresenceResult v; v.claim=reader.Claim(); v.status=static_cast<PartyRpcStatus>(reader.Get(2));
        if (v.status==PartyRpcStatus::Ok) v.receipt=reader.Receipt();
        decoded=std::move(v); break;
    }
    }
    if (!reader.ok || reader.offset!=bytes.size() || !Valid(decoded)) return false;
    output=std::move(decoded); return true;
}

} // namespace mmo::services::partybound
