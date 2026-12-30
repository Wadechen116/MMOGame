#include "Mounts.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>

namespace mmo::items
{
namespace
{
bool ParseU32(const std::string& s, uint32_t& v)
{
    if (s.empty() || s.size() > 10) return false;
    uint64_t r = 0;
    for (char c : s) { if (c < '0' || c > '9') return false; r = r * 10 + uint64_t(c - '0'); }
    if (r > 0xFFFFFFFFull) return false;
    v = uint32_t(r);
    return true;
}
bool ParseF(const std::string& s, float& v)
{
    if (s.empty()) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || c == '.')) return false;
    char* end = nullptr;
    const double d = std::strtod(s.c_str(), &end);
    if (!end || *end != '\0' || !std::isfinite(d)) return false;
    v = float(d);
    return true;
}
}  // namespace

bool ParseMountCatalog(const std::string& text, MountCatalog& out, std::string& error)
{
    MountCatalog cat;
    std::istringstream in(text);
    std::string line;
    int n = 0;
    auto fail = [&](const std::string& why) { error = "line " + std::to_string(n) + ": " + why; return false; };
    while (std::getline(in, line))
    {
        ++n;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        std::istringstream ls(line);
        std::vector<std::string> tok;
        for (std::string t; ls >> t;) tok.push_back(t);
        if (tok.empty()) continue;
        if (tok[0] != "mount") return fail("unknown keyword '" + tok[0] + "'");
        if (tok.size() != 7) return fail("expected 7 fields");
        MountDef d;
        if (!ParseU32(tok[1], d.id) || d.id == 0) return fail("bad id");
        d.name = tok[2];
        if (d.name.size() > 32) return fail("name too long");
        for (char c : d.name)
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
                return fail("bad name char");
        if (!ParseF(tok[3], d.speedMul) || d.speedMul <= 1.0f || d.speedMul > 2.0f) return fail("speed must be in (1,2]");
        if (tok[4] == "perm") d.durationDays = 0;
        else if (!ParseU32(tok[4], d.durationDays) || (d.durationDays != 7 && d.durationDays != 30))
            return fail("days must be perm, 7 or 30");
        if (!ParseU32(tok[5], d.price)) return fail("bad price");
        if (tok[6] == "gold") d.currency = Currency::Gold;
        else if (tok[6] == "points") d.currency = Currency::Points;
        else return fail("currency must be gold or points");
        if (!cat.byId.emplace(d.id, d).second) return fail("duplicate id");
    }
    if (cat.byId.empty()) { n = 0; return fail("empty catalog"); }
    out = std::move(cat);
    error.clear();
    return true;
}

bool LoadMountCatalogFile(const std::string& path, MountCatalog& out, std::string& error)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) { error = "cannot open " + path; return false; }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ParseMountCatalog(ss.str(), out, error);
}

void MountState::Grant(const MountDef& def, uint64_t nowMs)
{
    ownedMul_[def.id] = def.speedMul;
    for (auto& o : owned_)
    {
        if (o.mountId != def.id) continue;
        if (o.expiresAtMs == 0) return;              // already permanent
        if (def.durationDays == 0) { o.expiresAtMs = 0; return; }
        o.expiresAtMs = std::max(o.expiresAtMs, nowMs) + uint64_t(def.durationDays) * 86400000ull;
        return;
    }
    owned_.push_back({def.id, def.durationDays == 0 ? 0 : nowMs + uint64_t(def.durationDays) * 86400000ull});
}

bool MountState::Owns(uint32_t id, uint64_t nowMs) const
{
    for (const auto& o : owned_)
        if (o.mountId == id) return o.expiresAtMs == 0 || nowMs < o.expiresAtMs;
    return false;
}

MountResult MountState::BeginSummon(const MountCatalog& cat, uint32_t id, uint64_t nowMs, bool alive, bool inDungeon,
                                    bool aggroed, float x, float y, bool zoneAllowsMounts)
{
    const MountDef* def = cat.Find(id);
    if (!def) return MountResult::UnknownMount;
    if (!alive) return MountResult::Dead;
    if (phase_ != MountPhase::None) return MountResult::AlreadyBusy;
    if (inDungeon) return MountResult::InDungeon;
    if (!zoneAllowsMounts) return MountResult::NotAllowedHere;
    bool known = false;
    for (const auto& o : owned_) known |= o.mountId == id;
    if (!known) return MountResult::NotOwned;
    if (!Owns(id, nowMs)) return MountResult::Expired;
    if (aggroed || (hadCombat_ && nowMs < lastCombatMs_ + MOUNT_COMBAT_LOCK_MS)) return MountResult::InCombat;
    phase_ = MountPhase::Casting;
    mountId_ = id;
    speedMul_ = def->speedMul;
    castEndMs_ = nowMs + MOUNT_SUMMON_CAST_MS;
    castX_ = x; castY_ = y;
    return MountResult::Ok;
}

bool MountState::Update(uint64_t nowMs, float x, float y)
{
    if (phase_ == MountPhase::Casting)
    {
        if (std::hypot(double(x) - castX_, double(y) - castY_) > MOUNT_CAST_MOVE_EPSILON)
        {
            phase_ = MountPhase::None; mountId_ = 0; speedMul_ = 1.0f;
            return true;
        }
        if (nowMs >= castEndMs_) { phase_ = MountPhase::Mounted; return true; }
        return false;
    }
    if (phase_ == MountPhase::Mounted && !Owns(mountId_, nowMs))
    {
        Dismount(DismountReason::Expired);
        return true;
    }
    return false;
}

MountResult MountState::Dismount(DismountReason why)
{
    if (phase_ == MountPhase::Casting) { phase_ = MountPhase::None; mountId_ = 0; speedMul_ = 1.0f; return MountResult::NotMounted; }
    if (phase_ != MountPhase::Mounted) return MountResult::NotMounted;
    phase_ = MountPhase::None;
    mountId_ = 0;
    speedMul_ = 1.0f;
    lastReason_ = why;
    ++dismounts_;
    return MountResult::Ok;
}

void MountState::Combat(uint64_t nowMs, DismountReason why)
{
    hadCombat_ = true;
    lastCombatMs_ = std::max(lastCombatMs_, nowMs);
    Dismount(why);
}
void MountState::OnDamaged(uint64_t nowMs) { Combat(nowMs, DismountReason::Damaged); }
void MountState::OnAttack(uint64_t nowMs) { Combat(nowMs, DismountReason::Attacked); }
void MountState::OnSkillUsed(uint64_t nowMs) { Combat(nowMs, DismountReason::SkillUsed); }
}  // namespace mmo::items
