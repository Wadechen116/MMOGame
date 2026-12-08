#pragma once
// Proposed social payload schema. Syntax only: authorization, durable outbox,
// membership snapshots and inbox deduplication belong to the service/provider.
#include "ControlCodec.h"
#include "../../Shared/ChatTextRules.h"

#include <limits>

namespace mmo::services {

inline constexpr size_t SocialMaxTextBytes = 512;
inline constexpr size_t SocialMaxPayloadBytes = 1024;
inline constexpr uint32_t SocialMaxRecipients = 4096;
enum class SocialType : uint16_t {
    Publish = 100, Receipt = 101, Deliver = 102, Ack = 103, AckResult = 104,
    Poll = 105, PollResult = 106, Accept = 107, AcceptResult = 108
};
enum class ChatScope : uint8_t { Whisper = 1, Guild = 2, Party = 3 };
// Values 0..14 agree with the control statuses. Unsupported is social-only;
// it does not change ControlCodec's accepted status range.
enum class SocialStatus : uint16_t {
    Ok = 0, InvalidInput = 1, Unauthorized = 2, NotFound = 3, NotOwner = 4, StaleEpoch = 5,
    ExpiredLease = 6, Conflict = 7, RetryLater = 8, Overloaded = 9, ResyncRequired = 10,
    AlreadyTaken = 11, InventoryFull = 12, LeaseHeld = 13, StaleSnapshot = 14, Unsupported = 15
};
struct ChatId {
    uint64_t hi = 0, lo = 0;
    bool operator==(const ChatId& other) const { return hi == other.hi && lo == other.lo; }
};
struct SocialPublish {
    uint64_t world = 0, sender = 0, senderLeaseEpoch = 0;
    ChatId client;
    ChatScope scope = ChatScope::Whisper;
    uint64_t target = 0;
    std::string text;
};
struct SocialReceipt {
    SocialStatus status = SocialStatus::RetryLater;
    uint64_t world = 0, sender = 0;
    ChatId client;
    std::optional<ChatId> server;
    std::optional<uint32_t> recipientCount;
};
struct SocialDelivery {
    uint64_t world = 0, sender = 0, recipient = 0, recipientLeaseEpoch = 0;
    ChatId client, server;
    ChatScope scope = ChatScope::Whisper;
    uint64_t target = 0, recipientSequence = 0;
    std::string text;
};
struct SocialAck {
    uint64_t world = 0, recipient = 0, recipientLeaseEpoch = 0;
    ChatId server;
    uint64_t recipientSequence = 0;
};
struct SocialAckResult { SocialStatus status = SocialStatus::RetryLater; SocialAck ack; };
struct SocialPoll { uint64_t world = 0, recipient = 0, recipientLeaseEpoch = 0; };
struct SocialPollResult {
    SocialStatus status = SocialStatus::RetryLater;
    SocialPoll poll;
    std::optional<SocialDelivery> candidate;
};
struct SocialAccept { SocialDelivery delivery; };
enum class SocialAcceptOutcome : uint8_t { Unknown = 0, Accepted = 1, Duplicate = 2, Cancelled = 3 };
struct SocialAcceptResult {
    SocialStatus status = SocialStatus::RetryLater;
    SocialAck identity;
    SocialAcceptOutcome outcome = SocialAcceptOutcome::Unknown;
};
using SocialMessage = std::variant<SocialPublish, SocialReceipt, SocialDelivery, SocialAck, SocialAckResult,
                                  SocialPoll, SocialPollResult, SocialAccept, SocialAcceptResult>;

namespace social_codec_detail {
inline void Require(bool condition) { if (!condition) throw std::invalid_argument("invalid social payload"); }
inline bool ValidId(const ChatId& id) { return (id.hi | id.lo) != 0; }
inline bool ValidScope(ChatScope scope) { const auto n = static_cast<uint8_t>(scope); return n >= 1 && n <= 3; }
inline bool ValidStatus(SocialStatus status) { return static_cast<uint16_t>(status) <= 15; }
inline bool ValidText(const std::string& text) { return ChatTextRules::Valid(text); }

inline bool Valid(const SocialPublish& v) {
    return v.world && v.sender && v.senderLeaseEpoch && ValidId(v.client) && ValidScope(v.scope) && v.target && ValidText(v.text);
}
inline bool Valid(const SocialReceipt& v) {
    if (!ValidStatus(v.status) || !v.world || !v.sender || !ValidId(v.client)) return false;
    if (v.status != SocialStatus::Ok) return !v.server && !v.recipientCount;
    return v.server && ValidId(*v.server) && v.recipientCount && *v.recipientCount <= SocialMaxRecipients;
}
inline bool Valid(const SocialDelivery& v) {
    return v.world && v.sender && v.recipient && v.recipientLeaseEpoch && ValidId(v.client) && ValidId(v.server) &&
        ValidScope(v.scope) && v.target && v.recipientSequence && ValidText(v.text) &&
        (v.scope != ChatScope::Whisper || v.target == v.recipient);
}
inline bool Valid(const SocialAck& v) {
    return v.world && v.recipient && v.recipientLeaseEpoch && ValidId(v.server) && v.recipientSequence;
}
inline bool Valid(const SocialAckResult& v) { return ValidStatus(v.status) && Valid(v.ack); }
inline bool Valid(const SocialPoll& v) { return v.world && v.recipient && v.recipientLeaseEpoch; }
inline bool Valid(const SocialPollResult& v) {
    if (!ValidStatus(v.status) || !Valid(v.poll)) return false;
    if (v.status != SocialStatus::Ok) return !v.candidate;
    return !v.candidate || (Valid(*v.candidate) && v.candidate->world == v.poll.world &&
        v.candidate->recipient == v.poll.recipient && v.candidate->recipientLeaseEpoch == v.poll.recipientLeaseEpoch);
}
inline bool Valid(const SocialAccept& v) { return Valid(v.delivery); }
inline bool Valid(const SocialAcceptResult& v) {
    if (!ValidStatus(v.status) || !Valid(v.identity)) return false;
    const auto outcome = static_cast<uint8_t>(v.outcome);
    return v.status == SocialStatus::Ok ? outcome >= 1 && outcome <= 3 : outcome == 0;
}

class Writer {
public:
    Writer() : bytes_{1, 0, 0, 0} {} // schema uint16=1, reserved uint16=0
    template<class U> void Number(U value) {
        static_assert(std::is_unsigned<U>::value, "unsigned wire number");
        for (size_t i = 0; i < sizeof(U); ++i) bytes_.push_back(static_cast<uint8_t>((static_cast<uint64_t>(value) >> (i*8)) & 255));
    }
    void Id(ChatId id) { Number(id.hi); Number(id.lo); }
    void Text(const std::string& value) {
        Require(ValidText(value));
        Number(static_cast<uint16_t>(value.size())); bytes_.insert(bytes_.end(), value.begin(), value.end());
    }
    std::vector<uint8_t> Finish() { Require(bytes_.size() <= SocialMaxPayloadBytes); return std::move(bytes_); }
private:
    std::vector<uint8_t> bytes_;
};
class Reader {
public:
    explicit Reader(const std::vector<uint8_t>& bytes) : bytes_(bytes) {
        Require(bytes.size() >= 4 && bytes.size() <= SocialMaxPayloadBytes);
        Require(Number<uint16_t>() == 1); Require(Number<uint16_t>() == 0);
    }
    template<class U> U Number() {
        static_assert(std::is_unsigned<U>::value, "unsigned wire number");
        Require(bytes_.size() - offset_ >= sizeof(U));
        uint64_t result = 0;
        for (size_t i = 0; i < sizeof(U); ++i) result |= static_cast<uint64_t>(bytes_[offset_++]) << (i*8);
        return static_cast<U>(result);
    }
    ChatId Id() { const auto hi = Number<uint64_t>(); const auto lo = Number<uint64_t>(); return {hi, lo}; }
    std::string Text() {
        const auto count = Number<uint16_t>();
        Require(count && count <= SocialMaxTextBytes && count <= bytes_.size() - offset_);
        std::string text(bytes_.begin() + static_cast<std::ptrdiff_t>(offset_),
            bytes_.begin() + static_cast<std::ptrdiff_t>(offset_ + count));
        offset_ += count; Require(ValidText(text)); return text;
    }
    void End() const { Require(offset_ == bytes_.size()); }
private:
    const std::vector<uint8_t>& bytes_;
    size_t offset_ = 0;
};
inline SocialType Type(const SocialPublish&) { return SocialType::Publish; }
inline SocialType Type(const SocialReceipt&) { return SocialType::Receipt; }
inline SocialType Type(const SocialDelivery&) { return SocialType::Deliver; }
inline SocialType Type(const SocialAck&) { return SocialType::Ack; }
inline SocialType Type(const SocialAckResult&) { return SocialType::AckResult; }
inline SocialType Type(const SocialPoll&) { return SocialType::Poll; }
inline SocialType Type(const SocialPollResult&) { return SocialType::PollResult; }
inline SocialType Type(const SocialAccept&) { return SocialType::Accept; }
inline SocialType Type(const SocialAcceptResult&) { return SocialType::AcceptResult; }
inline void Write(Writer& w, const SocialPublish& v) {
    w.Number(v.world); w.Number(v.sender); w.Number(v.senderLeaseEpoch); w.Id(v.client);
    w.Number(static_cast<uint8_t>(v.scope)); w.Number(v.target); w.Text(v.text);
}
inline void Write(Writer& w, const SocialReceipt& v) {
    w.Number(static_cast<uint16_t>(v.status)); w.Number(v.world); w.Number(v.sender); w.Id(v.client);
    if (v.status == SocialStatus::Ok) { w.Id(*v.server); w.Number(*v.recipientCount); }
}
inline void Write(Writer& w, const SocialDelivery& v) {
    w.Number(v.world); w.Number(v.sender); w.Number(v.recipient); w.Number(v.recipientLeaseEpoch);
    w.Id(v.client); w.Id(v.server); w.Number(static_cast<uint8_t>(v.scope)); w.Number(v.target);
    w.Number(v.recipientSequence); w.Text(v.text);
}
inline void Write(Writer& w, const SocialAck& v) {
    w.Number(v.world); w.Number(v.recipient); w.Number(v.recipientLeaseEpoch); w.Id(v.server); w.Number(v.recipientSequence);
}
inline void Write(Writer& w, const SocialAckResult& v) { w.Number(static_cast<uint16_t>(v.status)); Write(w, v.ack); }
inline void Write(Writer& w, const SocialPoll& v) {
    w.Number(v.world); w.Number(v.recipient); w.Number(v.recipientLeaseEpoch);
}
inline void Write(Writer& w, const SocialPollResult& v) {
    w.Number(static_cast<uint16_t>(v.status)); Write(w, v.poll);
    w.Number(uint8_t(v.candidate ? 1 : 0));
    if (v.candidate) Write(w, *v.candidate);
}
inline void Write(Writer& w, const SocialAccept& v) { Write(w, v.delivery); }
inline void Write(Writer& w, const SocialAcceptResult& v) {
    w.Number(static_cast<uint16_t>(v.status)); Write(w, v.identity); w.Number(static_cast<uint8_t>(v.outcome));
}
inline SocialAck ReadAck(Reader& r) {
    SocialAck v; v.world = r.Number<uint64_t>(); v.recipient = r.Number<uint64_t>();
    v.recipientLeaseEpoch = r.Number<uint64_t>(); v.server = r.Id(); v.recipientSequence = r.Number<uint64_t>(); return v;
}
inline SocialPoll ReadPoll(Reader& r) {
    SocialPoll v; v.world = r.Number<uint64_t>(); v.recipient = r.Number<uint64_t>();
    v.recipientLeaseEpoch = r.Number<uint64_t>(); return v;
}
inline SocialDelivery ReadDelivery(Reader& r) {
    SocialDelivery v; v.world = r.Number<uint64_t>(); v.sender = r.Number<uint64_t>(); v.recipient = r.Number<uint64_t>();
    v.recipientLeaseEpoch = r.Number<uint64_t>(); v.client = r.Id(); v.server = r.Id();
    v.scope = static_cast<ChatScope>(r.Number<uint8_t>()); v.target = r.Number<uint64_t>();
    v.recipientSequence = r.Number<uint64_t>(); v.text = r.Text(); return v;
}
inline SocialMessage Read(uint16_t type, Reader& r) {
    switch (static_cast<SocialType>(type)) {
    case SocialType::Publish: {
        SocialPublish v; v.world = r.Number<uint64_t>(); v.sender = r.Number<uint64_t>();
        v.senderLeaseEpoch = r.Number<uint64_t>(); v.client = r.Id(); v.scope = static_cast<ChatScope>(r.Number<uint8_t>());
        v.target = r.Number<uint64_t>(); v.text = r.Text(); return v;
    }
    case SocialType::Receipt: {
        SocialReceipt v; v.status = static_cast<SocialStatus>(r.Number<uint16_t>()); v.world = r.Number<uint64_t>();
        v.sender = r.Number<uint64_t>(); v.client = r.Id();
        if (v.status == SocialStatus::Ok) { v.server = r.Id(); v.recipientCount = r.Number<uint32_t>(); } return v;
    }
    case SocialType::Deliver: return ReadDelivery(r);
    case SocialType::Ack: return ReadAck(r);
    case SocialType::AckResult: { const auto status = static_cast<SocialStatus>(r.Number<uint16_t>()); return SocialAckResult{status, ReadAck(r)}; }
    case SocialType::Poll: return ReadPoll(r);
    case SocialType::PollResult: {
        SocialPollResult v; v.status = static_cast<SocialStatus>(r.Number<uint16_t>()); v.poll = ReadPoll(r);
        const auto present = r.Number<uint8_t>(); Require(present <= 1);
        if (present) v.candidate = ReadDelivery(r);
        return v;
    }
    case SocialType::Accept: return SocialAccept{ReadDelivery(r)};
    case SocialType::AcceptResult: {
        SocialAcceptResult v; v.status = static_cast<SocialStatus>(r.Number<uint16_t>()); v.identity = ReadAck(r);
        v.outcome = static_cast<SocialAcceptOutcome>(r.Number<uint8_t>()); return v;
    }
    }
    throw std::invalid_argument("unknown social message type");
}
} // namespace social_codec_detail

inline uint16_t SocialTypeOf(const SocialMessage& value) {
    return std::visit([](const auto& v) { return static_cast<uint16_t>(social_codec_detail::Type(v)); }, value);
}
inline std::vector<uint8_t> EncodeSocial(const SocialMessage& value) {
    social_codec_detail::Writer writer;
    std::visit([&](const auto& v) { social_codec_detail::Require(social_codec_detail::Valid(v)); social_codec_detail::Write(writer, v); }, value);
    return writer.Finish();
}
inline bool DecodeSocial(uint16_t type, const std::vector<uint8_t>& payload, SocialMessage& output) {
    try {
        social_codec_detail::Reader reader(payload);
        auto candidate = social_codec_detail::Read(type, reader);
        reader.End();
        social_codec_detail::Require(std::visit([](const auto& v) { return social_codec_detail::Valid(v); }, candidate));
        output = std::move(candidate); return true;
    } catch (const std::invalid_argument&) { return false; }
}
} // namespace mmo::services
