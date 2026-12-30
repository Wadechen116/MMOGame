// R57 slice S1 - see PartyAuthority.h. Mutant switches (PARTYAUTH_MUTANT_*) exist only for WILL_FAIL test targets.
#include "PartyAuthority.h"

#include <cstring>

namespace mmo::server::partyauth {
namespace {

// 1..31 bytes, well-formed UTF-8 (no overlongs, no surrogates, <= U+10FFFF), no C0 controls / DEL.
bool ValidName(const char* s)
{
    if (!s) return false;
    size_t n = 0;
    while (n <= (size_t)MaxNameBytes && s[n]) n++;
    if (n == 0 || n > (size_t)MaxNameBytes) return false;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
    for (size_t i = 0; i < n;)
    {
        const unsigned char b = p[i];
        if (b < 0x80) { if (b < 0x20 || b == 0x7F) return false; i++; continue; }
        int len = 0; uint32_t cp = 0, min = 0;
        if ((b & 0xE0) == 0xC0) { len = 2; cp = b & 0x1Fu; min = 0x80; }
        else if ((b & 0xF0) == 0xE0) { len = 3; cp = b & 0x0Fu; min = 0x800; }
        else if ((b & 0xF8) == 0xF0) { len = 4; cp = b & 0x07u; min = 0x10000; }
        else return false;
        if (i + (size_t)len > n) return false;
        for (int k = 1; k < len; k++)
        {
            const unsigned char cb = p[i + (size_t)k];
            if ((cb & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cb & 0x3Fu);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += (size_t)len;
    }
    return true;
}
void CopyName(char (&dst)[32], const char* src)
{
    std::memset(dst, 0, sizeof(dst));
    std::memcpy(dst, src, std::strlen(src));  // caller validated <= 31
}

}  // namespace

PartyAuthority::Party* PartyAuthority::Find(uint64_t pid)
{
    if (pid == 0) return nullptr;
    for (auto& p : parties_) if (p.pid == pid) return &p;
    return nullptr;
}
const PartyAuthority::Party* PartyAuthority::Find(uint64_t pid) const
{
    if (pid == 0) return nullptr;
    for (const auto& p : parties_) if (p.pid == pid) return &p;
    return nullptr;
}
PartyAuthority::Party* PartyAuthority::PartyOfChar(int64_t c, int* idx)
{
    if (c <= 0) return nullptr;
    for (auto& p : parties_)
    {
        if (p.pid == 0) continue;
        for (int i = 0; i < p.count; i++)
            if (p.m[(size_t)i].c == c) { if (idx) *idx = i; return &p; }
    }
    return nullptr;
}
uint64_t PartyAuthority::PartyOf(int64_t c) const
{
    if (c <= 0) return 0;
    for (const auto& p : parties_)
    {
        if (p.pid == 0) continue;
        for (int i = 0; i < p.count; i++) if (p.m[(size_t)i].c == c) return p.pid;
    }
    return 0;
}
void PartyAuthority::BumpGen(Party& p)
{
    p.gen++;
#ifdef PARTYAUTH_MUTANT_SEQ_RESET_ON_GEN
    for (int i = 0; i < p.count; i++) p.m[(size_t)i].seq = 1;
#endif
}
uint64_t PartyAuthority::NewEpoch(int64_t c)
{
#ifdef PARTYAUTH_MUTANT_EPOCH_REUSE
    return (uint64_t)c;  // same epoch every time this character joins
#else
    (void)c;
    return nextEpoch_++;
#endif
}
void PartyAuthority::Remove(Party& p, int idx)
{
    for (int i = idx; i + 1 < p.count; i++) p.m[(size_t)i] = p.m[(size_t)i + 1];
    p.m[(size_t)p.count - 1] = Member{};  // name cache cleared with the member
    p.count--;
}
// Leader leaving with others left: first online member in roster order; else the earliest-joined (smallest epoch)
// member whose grace has not ended at nowMs; else Members[1]. The heir moves to [0].
void PartyAuthority::HandOff(Party& p, int64_t nowMs)
{
    int heir = -1;
    for (int i = 1; i < p.count && heir < 0; i++) if (p.m[(size_t)i].online) heir = i;
    if (heir < 0)
    {
        uint64_t best = UINT64_MAX;
        for (int i = 1; i < p.count; i++)
        {
            const Member& m = p.m[(size_t)i];
            if (nowMs >= m.graceUntil) continue;
            if (m.epoch < best) { best = m.epoch; heir = i; }
        }
    }
    if (heir < 0) heir = 1;
    const Member h = p.m[(size_t)heir];
    for (int i = heir; i > 0; i--) p.m[(size_t)i] = p.m[(size_t)i - 1];
    p.m[0] = h;
    p.leader = h.c;
}

uint64_t PartyAuthority::Create(int64_t leader, uint32_t alias, uint64_t world, const char* name)
{
    if (leader <= 0 || alias == 0 || world == 0 || !ValidName(name) || PartyOf(leader) != 0) return 0;
    Party* slot = nullptr;
    for (auto& p : parties_) if (p.pid == 0) { slot = &p; break; }
    if (!slot) return 0;
    *slot = Party{};
    slot->pid = nextPid_++;
    slot->gen = 1;
    slot->leader = leader;
    slot->count = 1;
    Member& m = slot->m[0];
    m.c = leader; m.epoch = NewEpoch(leader); m.seq = 1; m.online = true; m.alias = alias; m.world = world;
    CopyName(m.name, name);
    return slot->pid;
}
bool PartyAuthority::Join(uint64_t pid, int64_t c, uint32_t alias, uint64_t world, const char* name)
{
    Party* p = Find(pid);
    if (!p || c <= 0 || alias == 0 || world == 0 || !ValidName(name) || PartyOf(c) != 0 || p->count >= MaxMembers)
        return false;
    Member& m = p->m[(size_t)p->count];
    m = Member{};
    m.c = c; m.epoch = NewEpoch(c); m.seq = 1; m.online = true; m.alias = alias; m.world = world;
    CopyName(m.name, name);
    p->count++;
    BumpGen(*p);
    return true;
}
bool PartyAuthority::Leave(int64_t c)
{
    int idx = -1;
    Party* p = PartyOfChar(c, &idx);
    if (!p) return false;
    if (p->count == 1) { *p = Party{}; return true; }
    if (idx == 0) { HandOff(*p, INT64_MIN); idx = -1; for (int i = 0; i < p->count; i++) if (p->m[(size_t)i].c == c) idx = i; }
    Remove(*p, idx);
    BumpGen(*p);
    return true;
}
bool PartyAuthority::Kick(int64_t leader, int64_t target)
{
    int li = -1, ti = -1;
    Party* p = PartyOfChar(leader, &li);
    if (!p || p->leader != leader || target == leader || PartyOfChar(target, &ti) != p) return false;
    if (!p->m[(size_t)li].online) return false;  // management requires an online leader
    Remove(*p, ti);
    BumpGen(*p);
    return true;
}
bool PartyAuthority::Delegate(int64_t leader, int64_t heir)
{
    int li = -1, hi = -1;
    Party* p = PartyOfChar(leader, &li);
    if (!p || p->leader != leader || heir == leader || PartyOfChar(heir, &hi) != p) return false;
    if (!p->m[(size_t)li].online || !p->m[(size_t)hi].online) return false;
    const Member h = p->m[(size_t)hi];
    for (int i = hi; i > 0; i--) p->m[(size_t)i] = p->m[(size_t)i - 1];
    p->m[0] = h;
    p->leader = heir;
    BumpGen(*p);
    return true;
}
bool PartyAuthority::Transfer(int64_t c, uint32_t newAlias, uint64_t newWorld)
{
    int i = -1;
    Party* p = PartyOfChar(c, &i);
    if (!p || newAlias == 0 || newWorld == 0) return false;
    Member& m = p->m[(size_t)i];
    if (!m.online) return false;
    m.alias = newAlias; m.world = newWorld; m.seq++;
    return true;
}
bool PartyAuthority::GoOffline(int64_t c, int64_t nowMs)
{
    int i = -1;
    Party* p = PartyOfChar(c, &i);
    if (!p) return false;
    Member& m = p->m[(size_t)i];
    if (!m.online) return false;
    m.online = false; m.alias = 0;  // world kept: last known nodeRef (codec2 Offline needs nodeRef != 0)
    m.graceUntil = nowMs + graceMs_; m.seq++;
    return true;  // name cache retained
}
bool PartyAuthority::Return(int64_t c, uint32_t alias, uint64_t world, const char* name, int64_t nowMs)
{
    int i = -1;
    Party* p = PartyOfChar(c, &i);
    if (!p || alias == 0 || world == 0 || !ValidName(name)) return false;
    Member& m = p->m[(size_t)i];
    if (m.online || nowMs >= m.graceUntil) return false;  // late return: caller must GraceExpire first
    m.online = true; m.alias = alias; m.world = world; m.graceUntil = 0; m.seq++;
    CopyName(m.name, name);  // refreshed on every return
    return true;
}
bool PartyAuthority::GraceExpire(int64_t c, int64_t nowMs)
{
    int i = -1;
    Party* p = PartyOfChar(c, &i);
    if (!p) return false;
    const Member& m = p->m[(size_t)i];
    if (m.online || nowMs < m.graceUntil) return false;
    if (p->count == 1) { *p = Party{}; return true; }
    if (i == 0) { HandOff(*p, nowMs); for (int k = 0; k < p->count; k++) if (p->m[(size_t)k].c == c) i = k; }
    Remove(*p, i);
    BumpGen(*p);
    return true;
}
bool PartyAuthority::Disband(int64_t leader)
{
    Party* p = PartyOfChar(leader, nullptr);
    if (!p || p->leader != leader) return false;
    *p = Party{};
    return true;
}
bool PartyAuthority::Rename(int64_t c, const char* name)
{
    int i = -1;
    Party* p = PartyOfChar(c, &i);
    if (!p || !ValidName(name)) return false;
    CopyName(p->m[(size_t)i].name, name);
    return true;
}

PartyAuthoritySnapshot PartyAuthority::Capture(uint64_t pid, int64_t nowMs, uint64_t localWorld) const
{
    PartyAuthoritySnapshot s;
    const Party* p = Find(pid);
    if (!p) return s;
    s.partyRef = p->pid;
    s.generation = p->gen;
    s.storedLeaderRef = p->leader;
    s.count = p->count;
    for (int i = 0; i < p->count; i++)
    {
        const Member& m = p->m[(size_t)i];
        PartyMemberFacts& f = s.members[(size_t)i];
        f.charRef = m.c; f.memberEpoch = m.epoch; f.presenceSeq = m.seq;
        std::memcpy(f.name, m.name, sizeof(f.name));
        if (m.online)
        {
            f.storedPresence = (uint8_t)StoredPresence::Online;
            const bool local = localWorld != 0 && m.world == localWorld;
            f.locationState = (uint8_t)(local ? LocationState::OnlineLocal : LocationState::Unrepresentable);
            f.eligible = local ? 1 : 0;
            f.localAlias = local ? m.alias : 0;
            f.nodeRef = local ? m.world : 0;
        }
        else if (nowMs < m.graceUntil)
        {
            f.storedPresence = (uint8_t)StoredPresence::Offline;
            f.locationState = (uint8_t)LocationState::OfflineGrace;
            const int64_t rem = m.graceUntil - nowMs;
            f.graceRemainingMs = (uint32_t)(rem > (int64_t)MaxGraceMs ? MaxGraceMs : rem);
#ifdef PARTYAUTH_MUTANT_OFFLINE_NODEREF_ZERO
            f.nodeRef = 0;
#else
            f.nodeRef = m.world;  // last known node; Root codec2 accepts Offline only with nodeRef != 0
#endif
        }
        else
        {
            f.storedPresence = (uint8_t)StoredPresence::Unbound;  // grace over, not yet swept
            f.locationState = (uint8_t)LocationState::Unrepresentable;
        }
    }
#ifdef PARTYAUTH_MUTANT_LEADER_FIRST_ONLINE
    for (int i = 0; i < p->count; i++)
        if (p->m[(size_t)i].online) { s.storedLeaderRef = p->m[(size_t)i].c; break; }
#endif
    return s;
}

// ---------------- projector ----------------
namespace {
void ExactEmpty(RosterContentV2& out, int64_t viewerRef, Status st)
{
    out = RosterContentV2{};
    out.status = st;
#ifdef PARTYAUTH_MUTANT_UNAVAIL_ZERO_VIEWER
    (void)viewerRef;
#else
    out.viewerRef = viewerRef;
#endif
}
}  // namespace

ProjectError ProjectContent(const PartyAuthoritySnapshot& s, const ViewerContext& v, RosterContentV2& out) noexcept
{
    if (s.partyRef == 0) { ExactEmpty(out, v.viewerRef, Status::NoParty); return ProjectError::None; }
    auto fail = [&](ProjectError e) { ExactEmpty(out, v.viewerRef, Status::Unavailable); return e; };
    if (v.viewerRef <= 0) return fail(ProjectError::ViewerNotMember);
    if (s.count < 1 || s.count > MaxMembers || s.generation == 0 || s.pendingElection != 0)
        return fail(ProjectError::InvariantFailed);
    int viewerIdx = -1;
    bool leaderIn = false;
    for (int i = 0; i < s.count; i++)
    {
        const PartyMemberFacts& f = s.members[(size_t)i];
        if (f.charRef <= 0 || f.memberEpoch == 0 || f.presenceSeq == 0) return fail(ProjectError::InvariantFailed);
        for (int j = 0; j < i; j++)
        {
            const PartyMemberFacts& g = s.members[(size_t)j];
            if (g.charRef == f.charRef) return fail(ProjectError::InvariantFailed);
            if (f.localAlias != 0 && g.localAlias == f.localAlias) return fail(ProjectError::InvariantFailed);
        }
        if (f.locationState == (uint8_t)LocationState::OnlineLocal)
        {
            if (f.localAlias == 0 || f.storedPresence != (uint8_t)StoredPresence::Online) return fail(ProjectError::InvariantFailed);
        }
        else if (f.locationState == (uint8_t)LocationState::OfflineGrace)
        {
            if (f.storedPresence != (uint8_t)StoredPresence::Offline || f.localAlias != 0 || f.nodeRef == 0 ||
                f.eligible != 0 || f.graceRemainingMs > MaxGraceMs)
                return fail(ProjectError::InvariantFailed);
        }
        else return fail(ProjectError::Unrepresentable);
        if (!ValidName(f.name)) return fail(ProjectError::InvariantFailed);
        if (f.charRef == v.viewerRef) viewerIdx = i;
        if (f.charRef == s.storedLeaderRef) leaderIn = true;
    }
    if (viewerIdx < 0) return fail(ProjectError::ViewerNotMember);
    if (!leaderIn) return fail(ProjectError::InvariantFailed);

    out = RosterContentV2{};
    out.status = Status::Available;
    out.viewerRef = v.viewerRef;
    out.partyRef = s.partyRef;
    out.generation = s.generation;
    out.pendingElection = 0;
    out.storedLeaderRef = s.storedLeaderRef;
    out.count = s.count;
    const PartyMemberFacts& vf = s.members[(size_t)viewerIdx];
    out.viewerManagement = (v.viewerRef == s.storedLeaderRef && vf.eligible) ? MgmtAll : 0;
    for (int i = 0; i < s.count; i++)
    {
        const PartyMemberFacts& f = s.members[(size_t)i];
        RosterRowV2& r = out.rows[(size_t)i];
        r.charRef = f.charRef; r.memberEpoch = f.memberEpoch; r.presenceSeq = f.presenceSeq;
        r.locationState = f.locationState; r.eligible = f.eligible; r.localAlias = f.localAlias;
        r.graceRemainingMs = f.graceRemainingMs; r.nodeRef = f.nodeRef;
        std::memcpy(r.name, f.name, sizeof(r.name));
    }
    return ProjectError::None;
}

int VitalsBatchRows(const RosterContentV2& c, std::array<int64_t, MaxMembers>& out) noexcept
{
    out.fill(0);
    if (c.status != Status::Available) return 0;
    int n = 0;
    for (int i = 0; i < c.count && i < MaxMembers; i++)
    {
        const RosterRowV2& r = c.rows[(size_t)i];
        if (r.locationState == (uint8_t)LocationState::OnlineLocal && r.eligible) out[(size_t)n++] = r.charRef;
    }
    return n;
}

bool ContentEqual(const RosterContentV2& a, const RosterContentV2& b) noexcept
{
    if (a.status != b.status || a.viewerRef != b.viewerRef || a.partyRef != b.partyRef || a.generation != b.generation ||
        a.pendingElection != b.pendingElection || a.storedLeaderRef != b.storedLeaderRef ||
        a.viewerManagement != b.viewerManagement || a.count != b.count)
        return false;
    for (size_t i = 0; i < a.rows.size(); i++)
    {
        const RosterRowV2 &x = a.rows[i], &y = b.rows[i];
        if (x.charRef != y.charRef || x.memberEpoch != y.memberEpoch || x.presenceSeq != y.presenceSeq ||
            x.locationState != y.locationState || x.eligible != y.eligible || x.localAlias != y.localAlias ||
            x.graceRemainingMs != y.graceRemainingMs || x.nodeRef != y.nodeRef || std::memcmp(x.name, y.name, 32) != 0)
            return false;
    }
    return true;
}

}  // namespace mmo::server::partyauth
