#pragma once

#include "Constants.h"
#include "GameplayV2Wire.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

// Server-side frame preparation for the unpublished Exp16 profile. This does
// not start a server, authorize a character, commit rewards, or queue any bytes.
namespace Exp16WireDispatch {
enum class Profile { Legacy, Exp16 };

// Read these facts from the current connection on the game thread immediately
// before preparation/queueing. In particular, currentSession means the supplied
// session instance is still the network manager's current session, and
// acceptedBuild comes from that connection's accepted Hello state, never a
// claimed build, configured required build, or binary profile. These public
// values are caller assertions, not an authentication or startup capability.
// profile must reflect the store's immutable, successfully validated profile.
struct SendContext {
    Profile profile = Profile::Legacy;
    bool currentSession = false;
    bool live = false;
    bool entered = false;
    bool helloAccepted = false;
    uint32_t acceptedBuild = 0;
};

inline bool CanPrepare(const SendContext& context)
{
    return context.profile == Profile::Exp16 && context.currentSession && context.live && context.entered &&
           context.helloAccepted && GameplayV2Wire::Supports(context.acceptedBuild);
}

using ExpFrame = GameplayV2Wire::EncodedFrame<GameplayV2Wire::ExpUpdate>;
using DeathFrame = GameplayV2Wire::EncodedFrame<GameplayV2Wire::MonsterDeath>;

inline bool PrepareExp(const SendContext& context, const GameplayV2Wire::ExpUpdate& value, ExpFrame& out)
{
    out = {};
    return CanPrepare(context) && GameplayV2Wire::EncodeFrame(context.acceptedBuild, value, out);
}

// A death frame is presentation only. The caller must already have confirmed
// the committed result and must not use a replay/unknown result to re-award it.
inline bool PrepareDeath(const SendContext& context, const GameplayV2Wire::MonsterDeath& value, DeathFrame& out)
{
    out = {};
    return CanPrepare(context) && GameplayV2Wire::EncodeFrame(context.acceptedBuild, value, out);
}

inline constexpr std::size_t RankingLimit = static_cast<std::size_t>(LEADERBOARD_MAX_ENTRIES);
static_assert(LEADERBOARD_MAX_ENTRIES > 0, "Ranking limit must be positive");
static_assert(sizeof(S2C_LeaderboardData) == 4, "The existing ranking count body must remain four bytes");

struct RankingBatch {
    // One ordered stream buffer: a complete legacy count frame, then exactly
    // entryCount complete 1052 frames. Queue it once; do not add another header.
    // Queue failure/disconnect still follows the transport's normal policy;
    // preparation does not promise atomic socket delivery.
    std::vector<uint8_t> bytes;
    uint32_t entryCount = 0;
};

namespace detail {
// Validate only the text before its first NUL. The existing codec clears the
// tail, so stale application padding neither leaks nor affects UTF-8 validity.
// Reject overlong forms, surrogate code points, values above U+10FFFF and
// incomplete sequences. Game-specific name/content policy remains the caller's.
inline bool Utf8(const std::array<char,32>& text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const uint8_t first = static_cast<uint8_t>(text[i++]);
        if (first == 0) return true;
        if (first < 0x80u) continue;
        uint32_t point = 0, minimum = 0;
        unsigned remaining = 0;
        if (first >= 0xc2u && first <= 0xdfu) { point = first & 0x1fu; minimum = 0x80u; remaining = 1; }
        else if (first >= 0xe0u && first <= 0xefu) { point = first & 0x0fu; minimum = 0x800u; remaining = 2; }
        else if (first >= 0xf0u && first <= 0xf4u) { point = first & 0x07u; minimum = 0x10000u; remaining = 3; }
        else return false;
        for (unsigned n = 0; n < remaining; ++n) {
            if (i == text.size()) return false;
            const uint8_t next = static_cast<uint8_t>(text[i++]);
            if ((next & 0xc0u) != 0x80u) return false;
            point = point * 64u + (next & 0x3fu);
        }
        if (point < minimum || point > 0x10ffffu || (point >= 0xd800u && point <= 0xdfffu)) return false;
    }
    return false; // no terminator
}
} // namespace detail

// The caller supplies its already sorted, visible/authorized roster; this
// helper neither changes ordering nor implements AOI, GM hiding or privacy.
// All rows are encoded before any bytes become visible to the caller. Failure
// clears even a previously successful batch. No legacy entry fallback exists.
inline bool PrepareRankings(const SendContext& context, const std::vector<GameplayV2Wire::RankingEntry>& rows,
                            RankingBatch& out)
{
    out.bytes.clear();
    out.entryCount = 0;
    if (!CanPrepare(context) || rows.size() > RankingLimit) return false;

    constexpr std::size_t CountFrameSize = GameplayV2Wire::HeaderBytes + sizeof(S2C_LeaderboardData);
    using EntryFrame = GameplayV2Wire::EncodedFrame<GameplayV2Wire::RankingEntry>;
    std::vector<uint8_t> prepared(CountFrameSize, 0);
    prepared.reserve(CountFrameSize + rows.size() * EntryFrame{}.bytes.size());
    for (const auto& row : rows) {
        EntryFrame frame{};
        if (!detail::Utf8(row.name) || !detail::Utf8(row.guild) ||
            !GameplayV2Wire::EncodeFrame(context.acceptedBuild, row, frame)) return false;
        prepared.insert(prepared.end(), frame.bytes.begin(), frame.bytes.end());
    }

    const uint16_t type = static_cast<uint16_t>(PacketType::S2C_LeaderboardData);
    prepared[0] = static_cast<uint8_t>(type & 255u);
    prepared[1] = static_cast<uint8_t>(type >> 8u);
    prepared[2] = static_cast<uint8_t>(sizeof(S2C_LeaderboardData));
    const uint32_t count = static_cast<uint32_t>(rows.size()); // bounded by the positive int constant above
    for (unsigned i = 0; i < 4; ++i) prepared[GameplayV2Wire::HeaderBytes + i] = static_cast<uint8_t>((count >> (8u * i)) & 255u);
    out.bytes.swap(prepared);
    out.entryCount = count;
    return true;
}
} // namespace Exp16WireDispatch
