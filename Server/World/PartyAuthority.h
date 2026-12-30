// R57 slice S1: server-side party authority state (pure, deterministic, no I/O) + per-viewer content projector.
// docs/design/r57-roster-projector.md rev3 §3 (data sources), §4 (API), §5 (serial/invariant rules).
// NOT wired into GameServer; no opcodes. Fed only by explicit events. Bounded memory: MaxParties x MaxMembers.
#pragma once
#include <array>
#include <cstdint>

namespace mmo::server::partyauth {

constexpr int      MaxMembers   = 7;
constexpr int      MaxParties   = 64;
constexpr int      MaxNameBytes = 31;
constexpr uint32_t MaxGraceMs   = 300000;

enum class StoredPresence : uint8_t { Online = 0, Offline = 1, Unbound = 2 };
enum class LocationState  : uint8_t { OnlineLocal = 0, OfflineGrace = 1, Unrepresentable = 2 };

struct PartyMemberFacts {
    int64_t  charRef = 0;
    uint64_t memberEpoch = 0;
    uint64_t presenceSeq = 0;
    uint8_t  storedPresence = 0;    // OfflineGrace rows: Offline with the last known nonzero nodeRef
    uint8_t  locationState = 0;
    uint8_t  eligible = 0;
    uint32_t localAlias = 0;
    uint32_t graceRemainingMs = 0;
    uint64_t nodeRef = 0;
    char     name[32] = {};
};

struct PartyAuthoritySnapshot {
    uint64_t partyRef = 0;          // 0 => NoParty
    uint64_t generation = 0;
    int64_t  storedLeaderRef = 0;
    uint8_t  pendingElection = 0;   // Phase 0: always 0
    uint8_t  count = 0;
    std::array<PartyMemberFacts, MaxMembers> members{};  // roster order, [0] = leader
    uint8_t  lootMode = 0;
};

// ---- explicit-event authority model ----
class PartyAuthority {
public:
    explicit PartyAuthority(int64_t graceMs = MaxGraceMs) : graceMs_(graceMs) {}

    // All events return false (and change nothing) when rejected. localWorld of every Online event = nodeRef.
    uint64_t Create(int64_t leader, uint32_t alias, uint64_t world, const char* name);  // returns partyRef, 0 = rejected
    bool Join(uint64_t pid, int64_t c, uint32_t alias, uint64_t world, const char* name);
    bool Leave(int64_t c);
    bool Kick(int64_t leader, int64_t target);
    bool Transfer(int64_t c, uint32_t newAlias, uint64_t newWorld);  // map/world transfer of an online member
    bool GoOffline(int64_t c, int64_t nowMs);
    bool Return(int64_t c, uint32_t alias, uint64_t world, const char* name, int64_t nowMs);  // within grace only
    bool GraceExpire(int64_t c, int64_t nowMs);
    bool Disband(int64_t leader);
    bool Rename(int64_t c, const char* name);
    bool Delegate(int64_t leader, int64_t heir);  // leadership change

    uint64_t PartyOf(int64_t c) const;
    // One authoritative snapshot. localWorld: world of the capturing server (other-world online => Unrepresentable).
    PartyAuthoritySnapshot Capture(uint64_t pid, int64_t nowMs, uint64_t localWorld) const;

private:
    struct Member {
        int64_t  c = 0;
        uint64_t epoch = 0;
        uint64_t seq = 0;
        bool     online = false;
        uint32_t alias = 0;
        uint64_t world = 0;
        int64_t  graceUntil = 0;
        char     name[32] = {};
    };
    struct Party {
        uint64_t pid = 0;  // 0 = free slot
        uint64_t gen = 0;
        int64_t  leader = 0;
        uint8_t  count = 0;
        std::array<Member, MaxMembers> m{};
    };
    Party* Find(uint64_t pid);
    const Party* Find(uint64_t pid) const;
    Party* PartyOfChar(int64_t c, int* idx);
    void BumpGen(Party& p);
    void Remove(Party& p, int idx);
    void HandOff(Party& p, int64_t nowMs);
    uint64_t NewEpoch(int64_t c);

    std::array<Party, MaxParties> parties_{};
    uint64_t nextPid_ = 1;
    uint64_t nextEpoch_ = 1;
    int64_t  graceMs_;
};

// ---- pure projector (§4) ----
enum class Status : uint8_t { NoParty = 0, Available = 1, Unavailable = 2 };
enum class ProjectError : uint8_t { None, ViewerNotMember, Unrepresentable, InvariantFailed, TooLarge };

struct ViewerContext {
    int64_t  viewerRef = 0;
    uint64_t episode = 0;
    uint64_t worldRef = 0;
};
struct RosterRowV2 {
    int64_t  charRef = 0;
    uint64_t memberEpoch = 0;
    uint64_t presenceSeq = 0;
    uint8_t  locationState = 0;
    uint8_t  eligible = 0;
    uint32_t localAlias = 0;
    uint32_t graceRemainingMs = 0;
    uint64_t nodeRef = 0;
    char     name[32] = {};
};
struct RosterContentV2 {
    Status   status = Status::NoParty;
    int64_t  viewerRef = 0;
    uint64_t partyRef = 0, generation = 0;
    uint8_t  pendingElection = 0;
    int64_t  storedLeaderRef = 0;
    uint8_t  viewerManagement = 0;
    uint8_t  count = 0;
    std::array<RosterRowV2, MaxMembers> rows{};
};
constexpr uint8_t MgmtInvite = 1, MgmtKick = 2, MgmtDelegate = 4, MgmtLootMode = 8, MgmtAll = 0x0F;

ProjectError ProjectContent(const PartyAuthoritySnapshot& s, const ViewerContext& v, RosterContentV2& out) noexcept;
// First-slice vitals: the replacement batch carries only OnlineLocal + eligible rows; HP of every other row is unknown.
int VitalsBatchRows(const RosterContentV2& c, std::array<int64_t, MaxMembers>& out) noexcept;
bool ContentEqual(const RosterContentV2& a, const RosterContentV2& b) noexcept;

}  // namespace mmo::server::partyauth
