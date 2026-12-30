#pragma once
// Dungeon wire V1 byte codec (owner: Claude). Lane dgs 2026-12-30. PURE: no IO, no GameServer, no Protocol.h.
// Spec: docs/design/dungeon-wire.md Revision 4 (§1 sizes, §3 validation, §4.1-§4.7 layouts, §4.6.2 countdowns,
// §5 explicit status table). All multi-byte fields little-endian, bodies exclude the 6 B PacketHeader.
// The opcodes are NOT part of Protocol.h nor of the DevelopmentFeaturesV1 framer allowlist: the wire stays OFF.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "../World/DungeonInstance.h"

namespace DungeonWire {

using Bytes = std::vector<std::uint8_t>;

inline constexpr std::uint16_t kEnterOpcode = 56;      // C2S DungeonEnterV1, 24 B
inline constexpr std::uint16_t kResetOpcode = 57;      // C2S DungeonResetV1, 12 B
inline constexpr std::uint16_t kLeaveOpcode = 58;      // C2S DungeonLeaveV1, 12 B
inline constexpr std::uint16_t kResultOpcode = 1063;   // S2C DungeonEnterResultV1, 24 B
inline constexpr std::uint16_t kStateOpcode = 1064;    // S2C DungeonStateV1, 32 B
inline constexpr std::uint16_t kLockoutsOpcode = 1065; // S2C DungeonLockoutsV1, 20 + 12 n (n <= 16)
inline constexpr std::size_t kEnterSize = 24, kSeqReqSize = 12, kResultSize = 24, kStateSize = 32;
inline constexpr std::size_t kLockoutsBase = 20, kLockoutsStride = 12, kLockoutsMaxRows = 16;
inline constexpr std::size_t kLockoutsMax = kLockoutsBase + kLockoutsStride * kLockoutsMaxRows;  // 212
static_assert(kLockoutsMax == 212, "rev4 §4.7: max 212 B");
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::uint8_t kFlagCreateIfNone = 0x01;
inline constexpr std::uint8_t kLockoutComplete = 0x01;
inline constexpr std::uint32_t kMaxInstanceSeq = 0x7FFFFFFFu;

// §5 wire status (explicit table, never static_cast).
enum class Status : std::uint16_t {
    Ok = 0, InstanceExhausted = 1, InstanceBusy = 2, NotLeader = 3, PartyHasInstance = 4, RateLimited = 5,
    DifficultyDisabled = 6, NoSuchInstance = 7, WrongState = 8, Full = 9, NotMember = 10, LockedToOtherInstance = 11,
    DailyLimit = 12, NotEmpty = 13, AlreadyInside = 14, NotInside = 15, TicketInvalid = 16, ServerBusy = 17,
    Pending = 0x100, BadRequest = 0x101, RequestIdReused = 0x102, ContextChanged = 0x104, NotAtEntrance = 0x105,
};

// §5: model Status -> wire. Unlisted (none today) -> ServerBusy (fail-closed; caller logs).
inline Status FromModel(mmo::world::dungeon::Status s)
{
    using M = mmo::world::dungeon::Status;
    switch (s) {
    case M::Ok: return Status::Ok;
    case M::InstanceExhausted: return Status::InstanceExhausted;
    case M::InstanceBusy: return Status::InstanceBusy;
    case M::NotLeader: return Status::NotLeader;
    case M::PartyHasInstance: return Status::PartyHasInstance;
    case M::RateLimited: return Status::RateLimited;
    case M::DifficultyDisabled: return Status::DifficultyDisabled;
    case M::NoSuchInstance: return Status::NoSuchInstance;
    case M::WrongState: return Status::WrongState;
    case M::StaleAssignment: return Status::TicketInvalid;
    case M::DeadlinePassed: return Status::TicketInvalid;
    case M::WrongDestination: return Status::TicketInvalid;
    case M::NotMember: return Status::NotMember;
    case M::Full: return Status::Full;
    case M::LockedToOtherInstance: return Status::LockedToOtherInstance;
    case M::DailyLimit: return Status::DailyLimit;
    case M::NotEmpty: return Status::NotEmpty;
    case M::AlreadyInside: return Status::AlreadyInside;
    case M::NotInside: return Status::NotInside;
    case M::TableFull: return Status::ServerBusy;
    }
    return Status::ServerBusy;
}
// §5 retryAfter hints.
inline std::uint32_t RetryAfterMs(Status s)
{
    switch (s) {
    case Status::InstanceBusy: return 5000;
    case Status::Full: return 3000;
    case Status::ServerBusy: return 1000;
    default: return 0;
    }
}

namespace detail {
inline void Put16(Bytes& b, std::size_t at, std::uint16_t v) { b[at] = std::uint8_t(v); b[at + 1] = std::uint8_t(v >> 8); }
inline void Put32(Bytes& b, std::size_t at, std::uint32_t v)
{
    for (int i = 0; i < 4; ++i) b[at + std::size_t(i)] = std::uint8_t(v >> (8 * i));
}
inline std::uint32_t Get32(const std::uint8_t* p) { return std::uint32_t(p[0]) | std::uint32_t(p[1]) << 8 | std::uint32_t(p[2]) << 16 | std::uint32_t(p[3]) << 24; }
inline std::uint64_t Get64(const std::uint8_t* p) { return std::uint64_t(Get32(p)) | std::uint64_t(Get32(p + 4)) << 32; }
}  // namespace detail

// §3 decode outcome: Drop = silent (version != 1, requestId 0, wrong size); BadRequest = reply 1063 BadRequest.
enum class Decode : std::uint8_t { Ok, Drop, BadRequest };

struct EnterReq {
    std::uint8_t flags = 0, difficulty = 0;
    std::uint32_t templateMap = 0, requestId = 0;
    std::uint64_t expectedPartyId = 0;
    std::uint32_t expectedPartyGen = 0;
};
inline Decode DecodeEnter(const void* data, std::size_t size, EnterReq& out)
{
    if (size != kEnterSize || !data) return Decode::Drop;
    const auto* p = static_cast<const std::uint8_t*>(data);
    if (p[0] != kVersion) return Decode::Drop;
    out.flags = p[1];
    out.difficulty = p[2];
    out.templateMap = detail::Get32(p + 4);
    out.requestId = detail::Get32(p + 8);
    out.expectedPartyId = detail::Get64(p + 12);
    out.expectedPartyGen = detail::Get32(p + 20);
    if (out.requestId == 0) return Decode::Drop;  // §6.1 Malformed
    if ((out.flags & ~kFlagCreateIfNone) != 0 || out.difficulty > 3 || p[3] != 0 || out.templateMap == 0)
        return Decode::BadRequest;
    return Decode::Ok;
}

struct SeqReq { std::uint32_t instanceSeq = 0, requestId = 0; };  // 57 / 58
inline Decode DecodeSeqReq(const void* data, std::size_t size, SeqReq& out)
{
    if (size != kSeqReqSize || !data) return Decode::Drop;
    const auto* p = static_cast<const std::uint8_t*>(data);
    if (p[0] != kVersion) return Decode::Drop;
    out.instanceSeq = detail::Get32(p + 4);
    out.requestId = detail::Get32(p + 8);
    if (out.requestId == 0) return Decode::Drop;
    if (p[1] != 0 || p[2] != 0 || p[3] != 0 || out.instanceSeq == 0 || out.instanceSeq > kMaxInstanceSeq)
        return Decode::BadRequest;
    return Decode::Ok;
}

// §4.5 S2C 1063 (24 B).
struct Result {
    std::uint8_t op = 1;
    Status status = Status::Ok;
    std::uint32_t requestId = 0, instanceSeq = 0, templateMap = 0;
    std::uint8_t difficulty = 0, entriesLeft = 0;
    std::uint32_t retryAfterMs = 0;
};
inline Bytes EncodeResult(const Result& r)
{
    Bytes b(kResultSize, 0);
    b[0] = kVersion;
    b[1] = r.op;
    detail::Put16(b, 2, std::uint16_t(r.status));
    detail::Put32(b, 4, r.requestId);
    detail::Put32(b, 8, r.instanceSeq);
    detail::Put32(b, 12, r.templateMap);
    b[16] = r.difficulty;
    b[17] = r.entriesLeft;
    detail::Put32(b, 20, r.retryAfterMs);
    return b;
}

// §4.6 S2C 1064 (32 B).
struct State {
    std::uint8_t state = 0, closeReason = 0, event = 0;
    std::uint32_t instanceSeq = 0, deliverySerial = 0, sourceRevision = 0, templateMap = 0;
    std::uint8_t difficulty = 0, memberCount = 0, cleared = 0;
    std::uint32_t msUntilClose = 0xFFFFFFFFu, msUntilEvict = 0xFFFFFFFFu;
};
inline Bytes EncodeState(const State& s)
{
    Bytes b(kStateSize, 0);
    b[0] = kVersion;
    b[1] = s.state;
    b[2] = s.closeReason;
    b[3] = s.event;
    detail::Put32(b, 4, s.instanceSeq);
    detail::Put32(b, 8, s.deliverySerial);
    detail::Put32(b, 12, s.sourceRevision);
    detail::Put32(b, 16, s.templateMap);
    b[20] = s.difficulty;
    b[21] = s.memberCount;
    b[22] = s.cleared;
    detail::Put32(b, 24, s.msUntilClose);
    detail::Put32(b, 28, s.msUntilEvict);
    return b;
}
// §4.6.2: r < 0 -> 0; r > 0xFFFFFFFE -> 0xFFFFFFFE (0xFFFFFFFF = not scheduled, caller's choice).
inline std::uint32_t Countdown(std::int64_t r)
{
    if (r < 0) return 0;
    if (r > 0xFFFFFFFELL) return 0xFFFFFFFEu;
    return std::uint32_t(r);
}
// Explicit model -> wire maps (no static_cast of enums across layers).
inline std::uint8_t WireState(mmo::world::dungeon::State s)
{
    using M = mmo::world::dungeon::State;
    switch (s) {
    case M::Allocating: return 0;
    case M::Open: return 1;
    case M::Closing: return 2;
    case M::Destroyed: return 3;
    case M::Failed: return 4;
    }
    return 4;
}
inline std::uint8_t WireCloseReason(mmo::world::dungeon::CloseReason c)
{
    using M = mmo::world::dungeon::CloseReason;
    switch (c) {
    case M::None: return 0;
    case M::Reset: return 1;
    case M::Idle: return 2;
    case M::Lifetime: return 3;
    case M::Failed: return 4;
    }
    return 4;
}

// §4.7 S2C 1065 (20 + 12 n).
enum class LockoutKind : std::uint8_t { Push = 0, QueryReply = 1 };
struct LockoutRow { std::uint32_t templateMap = 0; std::uint8_t difficulty = 0, entriesLeft = 0; std::uint32_t boundSeq = 0; };
struct Lockouts {
    LockoutKind kind = LockoutKind::Push;
    std::uint8_t flags = 0;
    Status status = Status::Ok;
    std::uint32_t requestId = 0, snapshotVersion = 0, periodEndsInMs = 0;
    std::vector<LockoutRow> rows;
};
// Empty on an invalid packet (n > 16, error with rows, non-error with version 0).
inline Bytes EncodeLockouts(const Lockouts& l)
{
    if (l.rows.size() > kLockoutsMaxRows) return {};
    if (l.status != Status::Ok && (!l.rows.empty() || l.kind != LockoutKind::QueryReply)) return {};
    if (l.status == Status::Ok && l.snapshotVersion == 0) return {};
    Bytes b(kLockoutsBase + kLockoutsStride * l.rows.size(), 0);
    b[0] = kVersion;
    b[1] = std::uint8_t(l.rows.size());
    b[2] = std::uint8_t(l.kind);
    b[3] = l.status == Status::Ok ? l.flags : 0;
    detail::Put16(b, 4, std::uint16_t(l.status));
    detail::Put32(b, 8, l.requestId);
    detail::Put32(b, 12, l.status == Status::Ok ? l.snapshotVersion : 0);
    detail::Put32(b, 16, l.status == Status::Ok ? l.periodEndsInMs : 0);
    for (std::size_t i = 0; i < l.rows.size(); ++i) {
        const std::size_t at = kLockoutsBase + kLockoutsStride * i;
        detail::Put32(b, at, l.rows[i].templateMap);
        b[at + 4] = l.rows[i].difficulty;
        b[at + 5] = l.rows[i].entriesLeft;
        detail::Put32(b, at + 8, l.rows[i].boundSeq);
    }
    return b;
}
// §4.7 canonical query error: count, flags, snapshotVersion and period all 0.
inline Bytes EncodeLockoutsError(std::uint32_t requestId, Status st)
{
    Lockouts l;
    l.kind = LockoutKind::QueryReply;
    l.status = st;
    l.requestId = requestId;
    return EncodeLockouts(l);
}

}  // namespace DungeonWire
