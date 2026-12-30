// Lane comp 2026-12-31. See Companions.h.
#include "Companions.h"

#include "../Persistence/TownItemStore.h"

#include <algorithm>
#include <fstream>
#include <sstream>

namespace mmo::items::companions {
namespace {

constexpr std::size_t kMaxLineLength = 512;
constexpr std::size_t kMaxNameLength = 32;
constexpr std::size_t kMaxSkus = 16;

struct KindName { ce::EffectKind kind; const char* name; };
constexpr KindName kEffectNames[] = {
    {ce::EffectKind::RunSpeedBonus, "RunSpeedBonus"}, {ce::EffectKind::Defense, "Defense"},
    {ce::EffectKind::BlockChance, "BlockChance"}, {ce::EffectKind::DodgeChance, "DodgeChance"},
    {ce::EffectKind::CriticalChanceBonus, "CriticalChanceBonus"}, {ce::EffectKind::LootBonus, "LootBonus"},
    {ce::EffectKind::HpPerSecond, "HpPerSecond"}, {ce::EffectKind::ComboSkill, "ComboSkill"},
    {ce::EffectKind::AutoLoot, "AutoLoot"}, {ce::EffectKind::ExperienceBonus, "ExperienceBonus"},
    {ce::EffectKind::AssistAttack, "AssistAttack"}, {ce::EffectKind::AssistHeal, "AssistHeal"},
    {ce::EffectKind::ArmorPenetration, "ArmorPenetration"}, {ce::EffectKind::MagicProc, "MagicProc"},
};

// Unsigned decimal, digits only, <= 10 digits, <= UINT32_MAX.
bool ParseU32(const std::string& s, std::uint32_t& out)
{
    if (s.empty() || s.size() > 10) return false;
    std::uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<std::uint64_t>(c - '0');
    }
    if (v > 0xFFFFFFFFull) return false;
    out = static_cast<std::uint32_t>(v);
    return true;
}

bool ParseEffect(const std::string& tok, ce::Effect& e)
{
    const auto eq = tok.find('=');
    if (eq == std::string::npos) return false;
    const std::string name = tok.substr(0, eq);
    bool found = false;
    for (const auto& kn : kEffectNames)
        if (name == kn.name) { e.kind = kn.kind; found = true; }
    if (!found) return false;
    const std::string rest = tok.substr(eq + 1);
    const auto s1 = rest.find('/');
    const auto s2 = s1 == std::string::npos ? std::string::npos : rest.find('/', s1 + 1);
    if (s2 == std::string::npos || rest.find('/', s2 + 1) != std::string::npos) return false;
    std::uint32_t v = 0, ch = 0, sk = 0;
    if (!ParseU32(rest.substr(0, s1), v) || !ParseU32(rest.substr(s1 + 1, s2 - s1 - 1), ch) ||
        !ParseU32(rest.substr(s2 + 1), sk) || ch > ce::kBasisPointsPerWhole)
        return false;
    e.value = v;
    e.chanceBasisPoints = static_cast<std::uint16_t>(ch);
    e.skillId = sk;
    return true;
}

bool ValidName(const std::string& n)
{
    if (n.empty() || n.size() > kMaxNameLength) return false;
    for (char c : n)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return false;
    return true;
}

std::uint32_t PriceFor(const CompanionDef& d, ce::Tenure t)
{
    switch (t) {
    case ce::Tenure::SevenDays: return d.price7;
    case ce::Tenure::ThirtyDays: return d.price30;
    case ce::Tenure::Permanent: return d.pricePerm;
    }
    return 0;
}

}  // namespace

const char* EffectKindName(ce::EffectKind k)
{
    for (const auto& kn : kEffectNames)
        if (kn.kind == k) return kn.name;
    return "?";
}

const CompanionDef* CompanionCatalog::Find(std::uint32_t id) const
{
    auto it = byId_.find(id);
    return it == byId_.end() ? nullptr : &it->second;
}

const CompanionDef* CompanionCatalog::MountSpeciesOfSku(std::uint32_t sku) const
{
    auto it = skuToSpecies_.find(sku);
    return it == skuToSpecies_.end() ? nullptr : Find(it->second);
}

ce::Catalog CompanionCatalog::SharedSnapshot() const
{
    ce::Catalog c;
    c.reserve(byId_.size());
    for (const auto& kv : byId_) c.push_back(kv.second.entry);
    return c;
}

bool ParseCompanionCatalog(const std::string& text, CompanionCatalog& out, std::string& error)
{
    CompanionCatalog cat;
    std::istringstream in(text);
    std::string line;
    std::size_t n = 0;
    auto fail = [&](const char* why) { error = "line " + std::to_string(n) + ": " + why; return false; };
    while (std::getline(in, line)) {
        ++n;
        if (n > 65536) return fail("too many lines");
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > kMaxLineLength) return fail("line too long");
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') continue;
        std::istringstream ls(line);
        std::vector<std::string> t;
        for (std::string tok; ls >> tok;) t.push_back(tok);
        CompanionDef d;
        std::size_t effectsAt = 0;
        if (t[0] == "mount") {
            if (t.size() < 4) return fail("syntax");
            d.entry.kind = ce::CompanionKind::Mount;
            if (t[3].rfind("skus=", 0) != 0) return fail("expected skus=");
            std::string list = t[3].substr(5);
            std::istringstream ss(list);
            for (std::string sku; std::getline(ss, sku, ',');) {
                std::uint32_t v = 0;
                if (!ParseU32(sku, v) || v == 0) return fail("bad sku");
                if (std::find(d.mountSkus.begin(), d.mountSkus.end(), v) != d.mountSkus.end()) return fail("duplicate sku");
                d.mountSkus.push_back(v);
            }
            if (d.mountSkus.empty() || d.mountSkus.size() > kMaxSkus || list.back() == ',') return fail("bad sku list");
            effectsAt = 4;
        } else if (t[0] == "pet") {
            if (t.size() < 7) return fail("syntax");
            d.entry.kind = ce::CompanionKind::Pet;
            if (t[3] == "gold") d.currency = Currency::Gold;
            else if (t[3] == "points") d.currency = Currency::Points;
            else return fail("bad currency");
            if (!ParseU32(t[4], d.price7) || !ParseU32(t[5], d.price30) || !ParseU32(t[6], d.pricePerm))
                return fail("bad price");
            if (!d.price7 && !d.price30 && !d.pricePerm) return fail("no tenure offered");
            effectsAt = 7;
        } else {
            return fail("unknown record");
        }
        if (!ParseU32(t[1], d.entry.id) || d.entry.id == 0) return fail("bad id");
        if (!ValidName(t[2])) return fail("bad name");
        d.name = t[2];
        if (t.size() - effectsAt > ce::kMaximumEffects) return fail("too many effects");
        for (std::size_t i = effectsAt; i < t.size(); ++i) {
            ce::Effect e;
            if (!ParseEffect(t[i], e)) return fail("bad effect token");
            d.entry.effects.push_back(e);
        }
        if (!ce::ValidEntry(d.entry)) return fail("effect invalid for species (CompanionEffects rules)");
        if (cat.byId_.count(d.entry.id)) return fail("duplicate id");
        if (cat.byId_.size() >= ce::kMaximumCatalogEntries) return fail("too many entries");
        for (auto sku : d.mountSkus) {
            if (cat.skuToSpecies_.count(sku)) return fail("sku already used by another species");
            cat.skuToSpecies_[sku] = d.entry.id;
        }
        cat.byId_[d.entry.id] = std::move(d);
    }
    if (!ce::ValidCatalog(cat.SharedSnapshot())) { n = 0; return fail("catalog invalid (CompanionEffects rules)"); }
    out = std::move(cat);
    return true;
}

bool LoadCompanionCatalogFile(const std::string& path, CompanionCatalog& out, std::string& error)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) { error = "line 0: cannot open"; return false; }
    std::ostringstream ss;
    ss << f.rdbuf();
    if (ss.str().size() > (1u << 20)) { error = "line 0: file too large"; return false; }
    return ParseCompanionCatalog(ss.str(), out, error);
}

bool ValidateAgainstMounts(const CompanionCatalog& c, const MountCatalog& mounts, std::string& error)
{
    for (const auto& kv : c.All())
        for (auto sku : kv.second.mountSkus)
            if (!mounts.Find(sku)) {
                error = "species " + std::to_string(kv.first) + ": unknown mount sku " + std::to_string(sku);
                return false;
            }
    return true;
}

// ---------------------------------------------------------------- pet ownership
const char* PetResultText(PetResult r)
{
    switch (r) {
    case PetResult::Ok: return "ok";
    case PetResult::UnknownPet: return "unknown pet";
    case PetResult::NotAPet: return "not a pet";
    case PetResult::TenureNotOffered: return "tenure not offered";
    case PetResult::AlreadyPermanent: return "already permanent";
    case PetResult::BadClock: return "bad clock";
    case PetResult::NotOwned: return "not owned";
    case PetResult::Expired: return "expired";
    case PetResult::Dead: return "dead";
    case PetResult::AlreadySummoned: return "already summoned";
    case PetResult::NotSummoned: return "not summoned";
    case PetResult::TooMany: return "too many pets";
    case PetResult::BadUid: return "bad uid";
    }
    return "?";
}

const ce::OwnedCompanion* PetRoster::Find(std::uint64_t uid) const
{
    for (const auto& o : owned_)
        if (o.instanceUid == uid) return &o;
    return nullptr;
}

const ce::OwnedCompanion* PetRoster::Summoned(std::uint64_t nowMs) const
{
    const auto* o = summoned_ ? Find(summoned_) : nullptr;
    return o && ce::IsActive(*o, nowMs) ? o : nullptr;
}

PurchasePlan PetRoster::PlanPurchase(const CompanionCatalog& cat, std::uint32_t petId, ce::Tenure tenure,
                                     std::uint64_t nowMs, std::uint64_t newUid) const
{
    PurchasePlan p;
    const CompanionDef* d = cat.Find(petId);
    if (!d) return p;
    if (d->entry.kind != ce::CompanionKind::Pet) { p.result = PetResult::NotAPet; return p; }
    if (!ce::Valid(tenure) || PriceFor(*d, tenure) == 0) { p.result = PetResult::TenureNotOffered; return p; }
    if (nowMs > ce::kMaximumEpochMs) { p.result = PetResult::BadClock; return p; }
    const ce::OwnedCompanion* cur = nullptr;
    for (const auto& o : owned_)
        if (o.catalogId == petId) cur = &o;
    p.currency = d->currency;
    p.price = PriceFor(*d, tenure);
    if (cur) {
        if (cur->tenure == ce::Tenure::Permanent) { p.result = PetResult::AlreadyPermanent; return p; }
        p.renewal = true;
        p.record = *cur;
        if (tenure == ce::Tenure::Permanent) {
            p.record.tenure = ce::Tenure::Permanent;
            p.record.expiresAtMs = 0;
        } else {
            std::uint64_t e = 0;
            if (!ce::TryRenewRentalExpiry(tenure, nowMs, cur->expiresAtMs, e)) { p.result = PetResult::BadClock; return p; }
            p.record.expiresAtMs = e;
            p.record.tenure = tenure;  // the record's tenure = the latest purchase
        }
    } else {
        if (owned_.size() >= kMaxOwnedPets) { p.result = PetResult::TooMany; return p; }
        if (!newUid || Find(newUid)) { p.result = PetResult::BadUid; return p; }
        p.record.instanceUid = newUid;
        p.record.catalogId = petId;
        p.record.kind = ce::CompanionKind::Pet;
        p.record.tenure = tenure;
        if (tenure != ce::Tenure::Permanent &&
            !ce::TryCreateRentalExpiry(tenure, nowMs, p.record.expiresAtMs)) {
            p.result = PetResult::BadClock;
            return p;
        }
    }
    if (!ce::ValidOwnership(p.record) || !ce::MatchesCatalog(p.record, d->entry)) { p.result = PetResult::BadUid; return p; }
    p.result = PetResult::Ok;
    return p;
}

PetResult PetRoster::Commit(const PurchasePlan& plan)
{
    if (plan.result != PetResult::Ok || !ce::ValidOwnership(plan.record)) return PetResult::BadUid;
    for (auto& o : owned_)
        if (o.instanceUid == plan.record.instanceUid) { o = plan.record; return PetResult::Ok; }
    if (owned_.size() >= kMaxOwnedPets) return PetResult::TooMany;
    owned_.push_back(plan.record);
    return PetResult::Ok;
}

PetResult PetRoster::Summon(std::uint64_t uid, std::uint64_t nowMs, bool alive)
{
    const auto* o = Find(uid);
    if (!o) return PetResult::NotOwned;
    if (!alive) return PetResult::Dead;
    if (!ce::IsActive(*o, nowMs)) return PetResult::Expired;
    if (summoned_ == uid) return PetResult::AlreadySummoned;
    summoned_ = uid;  // summoning another pet replaces the current one
    return PetResult::Ok;
}

PetResult PetRoster::Dismiss()
{
    if (!summoned_) return PetResult::NotSummoned;
    summoned_ = 0;
    return PetResult::Ok;
}

bool PetRoster::Tick(std::uint64_t nowMs)
{
    if (summoned_ && !Summoned(nowMs)) { summoned_ = 0; return true; }
    return false;
}

bool PetRoster::LoadFrom(const std::vector<persistence::town::OwnedPetRow>& rows)
{
    std::vector<ce::OwnedCompanion> next;
    std::uint64_t summoned = 0;
    if (rows.size() > kMaxOwnedPets) return false;
    for (const auto& r : rows) {
        if (!persistence::town::ValidPetRow(r)) return false;
        ce::OwnedCompanion o;
        o.instanceUid = r.uid;
        o.catalogId = r.catalogId;
        o.kind = ce::CompanionKind::Pet;
        o.tenure = static_cast<ce::Tenure>(r.tenureDays);
        o.expiresAtMs = static_cast<std::uint64_t>(r.expiresAtMs);
        if (!ce::ValidOwnership(o)) return false;
        if (r.summoned) {
            if (summoned) return false;
            summoned = r.uid;
        }
        next.push_back(o);
    }
    owned_.swap(next);
    summoned_ = summoned;
    return true;
}

persistence::town::OwnedPetRow PetRoster::ToRow(const ce::OwnedCompanion& o, bool summoned)
{
    persistence::town::OwnedPetRow r;
    r.uid = o.instanceUid;
    r.catalogId = o.catalogId;
    r.tenureDays = static_cast<std::uint8_t>(o.tenure);
    r.expiresAtMs = static_cast<std::int64_t>(o.expiresAtMs);
    r.summoned = summoned;
    return r;
}

bool BuildPetPurchaseOp(const PurchasePlan& plan, std::uint64_t characterId, const std::string& opId,
                        std::int64_t nowMs, persistence::town::OpRequest& out)
{
    if (plan.result != PetResult::Ok || !ce::ValidOwnership(plan.record) || plan.price == 0) return false;
    persistence::town::OpRequest q;
    q.opId = opId;
    q.characterId = characterId;
    q.kind = kOpKindPetPurchase;
    const auto cost = -static_cast<std::int64_t>(plan.price);
    (plan.currency == Currency::Points ? q.pointsDelta : q.goldDelta) = cost;
    q.petGrants.push_back(PetRoster::ToRow(plan.record, false));
    q.resultCode = 0;
    q.payload = "pet=" + std::to_string(plan.record.catalogId) + " uid=" + std::to_string(plan.record.instanceUid) +
                " exp=" + std::to_string(plan.record.expiresAtMs);
    q.nowMs = nowMs;
    out = std::move(q);
    return true;
}

}  // namespace mmo::items::companions
