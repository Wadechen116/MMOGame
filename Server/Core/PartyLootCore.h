// PartyLootCore: who may pick up a monster drop, and how dropped money is split, when the killer is in a party.
// Pure and deterministic: no I/O, no clock, no globals, no throw. The caller passes `now` (ms). The ENFORCED
// pickup rule of the live server is the world store's LootAllows (WorldStoreCommon.h): same windows as CanPickUp, but
// the party phase checks the kill-time eligible set (snapshot), never the picker's current party; GameServer feeds it
// (GameServer::Options lootOwnerMs = 0 / lootPublicMs = 30000).
//
// Reference: classic Dekaron party loot modes. These are only PARTLY VERIFIED against the original game; the rules
// below are a design choice of this server, not a faithful reproduction.
//
// Rules
//   Eligible   The caller passes the eligible members (same map, within range, alive) in PartyCore Members() order.
//              The module sanitizes the list: ids <= 0 and repeated ids (later occurrences) are dropped. An empty
//              list (after sanitizing) falls back to the killer alone.
//   Windows    Every assignment has an owner and two deadlines, both measured from the drop (saturating add):
//              ownerUntilMs = now + ownerWindowMs, partyUntilMs = now + max(publicAfterMs, ownerWindowMs).
//              now < ownerUntilMs -> only the owner; ownerUntilMs <= now < partyUntilMs -> the owner or any member
//              of the assignment's party (pickerParty == party, party != 0); now >= partyUntilMs -> anyone.
//   Basic      Owner = the KILLER (chosen over the first hitter: GameServer tracks the killer, not the first hit,
//              and the killer is always known). The killer need not be in the eligible list.
//   Sequential Owner = next eligible member in a per-party rotation. Cursor = CharId of the last member served
//              (0 = none). Next = the smallest eligible CharId strictly greater than the cursor, wrapping to the
//              smallest eligible CharId. Keyed by id, not position, so it ignores Members() reordering (Delegate)
//              and stays fair across joins/leaves: a leaver simply leaves the cycle, a joiner is served when the
//              cursor next passes its id. With a fixed eligible set of n, each member is served exactly once per n
//              consecutive drops.
//   Random     Owner = eligible[r % n], r = first output of std::mt19937_64 seeded with a SplitMix64 mix of
//              (Config::seed, party, dropId). mt19937_64 output is fixed by the standard, so it is reproducible
//              across platforms; the modulo bias for n <= 7 over 2^64 is < 2^-60 (negligible).
//   Money      ALWAYS split equally among the eligible members whatever the mode: share = amount / n, the first
//              amount % n members (eligible order) get +1 each. Sum of shares == amount exactly (uint64).
//   Mode       Default Basic. SetMode(party, actor, leaderId, mode): party 0 or ids <= 0 -> InvalidId; actor !=
//              leaderId -> NotLeader; a new state entry at maxParties -> CapReached. Changing mode keeps the cursor.
//   State      Per party {mode, cursor}, created only by SetMode (a party never touched by SetMode is Basic and
//              has no state). OnPartyDeleted frees it. Bounded by Config::maxParties. party == 0 (solo): Basic.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

namespace mmo::core::partyloot {

using CharId = int64_t;
using PartyId = uint32_t;

enum class Mode : uint8_t { Basic, Sequential, Random };
enum class Result : uint8_t { Ok, InvalidId, NotLeader, CapReached };

struct Config {
    uint64_t ownerWindowMs = 30000;   // owner-only until drop + this
    uint64_t publicAfterMs = 60000;   // anyone from drop + this (clamped to >= ownerWindowMs)
    uint64_t seed = 0x5EED5EEDull;    // Random mode
    std::size_t maxParties = 100000;  // bound on per-party state entries
};

struct Assignment {
    PartyId party = 0;
    CharId owner = 0;
    uint64_t ownerUntilMs = 0;
    uint64_t partyUntilMs = 0;
};

struct PartyState {
    Mode mode = Mode::Basic;
    CharId cursor = 0;  // last member served in Sequential (0 = none)
};

class PartyLootCore {
public:
    explicit PartyLootCore(Config cfg = {});

    Result SetMode(PartyId party, CharId actor, CharId leaderId, Mode mode);
    Mode ModeOf(PartyId party) const;
    void OnPartyDeleted(PartyId party);

    Assignment AssignDrop(PartyId party, uint64_t dropId, CharId killer, const std::vector<CharId>& eligibleInOrder,
                          uint64_t nowMs);
    static bool CanPickUp(const Assignment& a, CharId picker, PartyId pickerParty, uint64_t nowMs);
    static std::vector<std::pair<CharId, uint64_t>> SplitMoney(uint64_t amount, CharId killer,
                                                               const std::vector<CharId>& eligibleInOrder);
    static std::vector<CharId> Sanitize(const std::vector<CharId>& eligible, CharId killer);

    const std::map<PartyId, PartyState>& States() const { return states_; }
    const Config& Cfg() const { return cfg_; }

private:
    Config cfg_;
    std::map<PartyId, PartyState> states_;
};

}  // namespace mmo::core::partyloot
