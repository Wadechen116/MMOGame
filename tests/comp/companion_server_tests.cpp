// Lane comp 2026-12-31: Goddess service, companion catalog / pet lifecycle, effect snapshot ordering, caps, tick hooks,
// TownItemStore v2 pets persistence + v1 -> v2 upgrade.
// argv[1] = scratch dir (created, removed at the end); COMP_SRC_ROOT = source root (data files).
// Must-fail mutants: COMP_MUTANT_BONUS_AFTER_DISMOUNT, COMP_MUTANT_NO_CAP.
#include "Combat/CompanionEffectResolver.h"
#include "Items/Companions.h"
#include "Items/Mounts.h"
#include "Persistence/TownItemStore.h"
#include "Town/GoddessService.h"
#include "World/NpcRegistry.h"

#include "sqlite3.h"

#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace cx = mmo::items::companions;
namespace cr = mmo::combat::companion;
namespace tw = mmo::persistence::town;
namespace ce = ::CompanionEffects;
using mmo::town::GoddessResult;

static int g_fail = 0, g_pass = 0;
#define CHECK(c) do { if (c) ++g_pass; else { ++g_fail; std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
#define EQ(a, b) CHECK((a) == (b))

static const std::string kRoot = COMP_SRC_ROOT;
static fs::path g_dir;

// Scripted RNG: returns queued values, then 9999 (never hits anything below 100 %).
struct ScriptRng final : cr::ChanceRng {
    std::deque<std::uint32_t> q;
    int draws = 0;
    std::uint32_t NextBp() override { ++draws; if (q.empty()) return 9999; auto v = q.front(); q.pop_front(); return v; }
};

static cx::CompanionCatalog LoadCatalog()
{
    cx::CompanionCatalog c;
    std::string err;
    const bool ok = cx::LoadCompanionCatalogFile(kRoot + "/Server/Data/companion_catalog.txt", c, err);
    if (!ok) std::printf("catalog: %s\n", err.c_str());
    CHECK(ok);
    return c;
}
static mmo::items::MountCatalog LoadMounts()
{
    mmo::items::MountCatalog m;
    std::string err;
    CHECK(mmo::items::LoadMountCatalogFile(kRoot + "/Server/Data/mount_catalog.txt", m, err));
    return m;
}

// ---------------------------------------------------------------- goddess
static void TestGoddess()
{
    mmo::world::NpcRegistry npcs;
    mmo::world::NpcRegistry::Config cfg;
    cfg.mapSizes[3] = {200.f, 200.f};
    // town_npcs.txt now carries the Goddess line (lane catinfo merged the staged file).
    std::string text;
    for (const char* f : {"/Server/Data/town_npcs.txt"}) {
        std::ifstream in(kRoot + f, std::ios::binary);
        CHECK(static_cast<bool>(in));
        text.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        text += "\n";
    }
    auto r = npcs.LoadText(text, cfg);
    if (!r.ok()) std::printf("npcs: %s\n", r.Describe().c_str());
    CHECK(r.ok());
    const auto* g = npcs.ById(1011);
    CHECK(g && g->kind == mmo::world::NpcKind::Goddess && g->map == 3);
    CHECK(std::string(mmo::world::NpcKindName(mmo::world::NpcKind::Goddess)) == "Goddess");
    EQ(static_cast<int>(mmo::world::NpcKind::Goddess), 10);
    EQ(static_cast<int>(mmo::world::NpcKind::Storage), 9);  // no renumbering

    mmo::town::GoddessService svc;
    mmo::town::GoddessSubject s;
    s.characterId = 7; s.map = 3; s.x = 50; s.y = 45; s.alive = true;
    s.hp = 10; s.hpMax = 100; s.mp = 5; s.mpMax = 50;
    s.ailments = mmo::town::kAilmentPoison | mmo::town::kAilmentStun | mmo::town::kAilmentCurse;
    const std::uint64_t t0 = 1000000;
    auto o = svc.Bless(npcs, 1011, s, t0);
    EQ(o.result, GoddessResult::Ok);
    EQ(o.hp, 100); EQ(o.mp, 50);
    EQ(o.ailments, static_cast<std::uint32_t>(mmo::town::kAilmentCurse));  // non-cleansable kept
    EQ(o.cleared, static_cast<std::uint32_t>(mmo::town::kAilmentPoison | mmo::town::kAilmentStun));
    EQ(o.goldCost, mmo::town::kGoddessGoldCost);
    // cooldown
    o = svc.Bless(npcs, 1011, s, t0 + 1000);
    EQ(o.result, GoddessResult::OnCooldown);
    EQ(o.retryAtMs, t0 + mmo::town::kGoddessCooldownMs);
    EQ(o.hp, 10);  // unchanged on refusal
    EQ(svc.Bless(npcs, 1011, s, t0 + mmo::town::kGoddessCooldownMs).result, GoddessResult::Ok);
    // refusals (fresh character, no cooldown)
    s.characterId = 8;
    auto dead = s; dead.alive = false; dead.hp = 0;
    EQ(svc.Bless(npcs, 1011, dead, t0).result, GoddessResult::Dead);
    auto agg = s; agg.aggroed = true;
    EQ(svc.Bless(npcs, 1011, agg, t0).result, GoddessResult::InCombat);
    auto fought = s; fought.hadCombat = true; fought.lastCombatMs = t0 - 1000;
    o = svc.Bless(npcs, 1011, fought, t0);
    EQ(o.result, GoddessResult::InCombat);
    EQ(o.retryAtMs, t0 - 1000 + mmo::town::kGoddessCombatLockMs);
    fought.lastCombatMs = t0 - mmo::town::kGoddessCombatLockMs;  // exactly at the boundary: allowed
    auto far = s; far.x = 60; far.y = 60;
    EQ(svc.Bless(npcs, 1011, far, t0).result, GoddessResult::OutOfRange);
    auto wrong = s; wrong.map = 1;
    EQ(svc.Bless(npcs, 1011, wrong, t0).result, GoddessResult::WrongMap);
    EQ(svc.Bless(npcs, 1006, s, t0).result, GoddessResult::NotGoddess);  // potion NPC
    EQ(svc.Bless(npcs, 4242, s, t0).result, GoddessResult::UnknownNpc);
    auto full = s; full.hp = 100; full.mp = 50; full.ailments = mmo::town::kAilmentCurse;
    EQ(svc.Bless(npcs, 1011, full, t0).result, GoddessResult::NothingToRestore);
    auto bad = s; bad.hp = 101;
    EQ(svc.Bless(npcs, 1011, bad, t0).result, GoddessResult::BadState);
    EQ(svc.Tracked(), 1u);  // refusals never start a cooldown
    EQ(svc.Bless(npcs, 1011, fought, t0).result, GoddessResult::Ok);
}

// ---------------------------------------------------------------- catalog
static void TestCatalog()
{
    auto cat = LoadCatalog();
    EQ(cat.All().size(), 8u);
    CHECK(ce::ValidCatalog(cat.SharedSnapshot()));
    std::string err;
    CHECK(cx::ValidateAgainstMounts(cat, LoadMounts(), err));
    CHECK(cat.MountSpeciesOfSku(5) && cat.MountSpeciesOfSku(5)->entry.id == 102);
    CHECK(!cat.MountSpeciesOfSku(99));
    const auto* fox = cat.Find(201);
    CHECK(fox && fox->entry.kind == ce::CompanionKind::Pet && fox->price7 == 2000);

    const char* bad[] = {
        "pet 1 A gold 1 1 1 Defense=5/0/0",                  // mount effect on a pet
        "mount 1 A skus=1 AutoLoot=100/0/0",                 // pet effect on a mount
        "mount 1 A skus=1 BlockChance=5/600/0",              // chance effect with value
        "mount 1 A skus=1 BlockChance=0/0/0",                // zero chance
        "mount 1 A skus=1 BlockChance=0/10001/0",            // > 100 %
        "mount 1 A skus=1 ComboSkill=0/0/0",                 // combo without skill
        "pet 1 A gold 1 1 1 MagicProc=0/500/0",              // proc without skill
        "pet 1 A gold 1 1 1 AutoLoot=0/0/0",                 // zero amount
        "pet 1 A gold 1 1 1 AutoLoot=5/0/0 AutoLoot=6/0/0",  // duplicate kind
        "pet 1 A gold 0 0 0",                                // no tenure offered
        "pet 1 A silver 1 1 1",                              // bad currency
        "pet 0 A gold 1 1 1",                                // id 0
        "mount 1 A skus=1\npet 1 B gold 1 1 1",              // id not unique across species
        "mount 1 A skus=1\nmount 2 B skus=1",                // sku reused
        "mount 1 A skus=",                                   // empty sku list
        "mount 1 A sku=1",                                   // syntax
        "pet 1 A gold 1 1 1 Bogus=1/0/0",                    // unknown effect
        "pet 1 A gold 1 1 1 AutoLoot=1/0",                   // malformed token
        "pet 1 A gold 1 1 1 AutoLoot=4294967296/0/0",        // > uint32
        "pet 1 A_name_that_is_far_too_long_to_be_valid gold 1 1 1",
        "dragon 1 A",
    };
    for (const char* t : bad) {
        cx::CompanionCatalog c;
        std::string e;
        const bool ok = cx::ParseCompanionCatalog(t, c, e);
        if (ok) std::printf("accepted bad catalog: %s\n", t);
        CHECK(!ok && !e.empty());
    }
    cx::CompanionCatalog c;
    CHECK(cx::ParseCompanionCatalog("# empty\n\n", c, err) && c.All().empty());
    mmo::items::MountCatalog none;
    CHECK(!cx::ValidateAgainstMounts(cat, none, err));
}

// ---------------------------------------------------------------- pets / rentals
static void TestPets()
{
    auto cat = LoadCatalog();
    cx::PetRoster r;
    const std::uint64_t t0 = 1700000000000ull;
    auto p = r.PlanPurchase(cat, 201, ce::Tenure::SevenDays, t0, 11);
    EQ(p.result, cx::PetResult::Ok);
    EQ(p.price, 2000u);
    EQ(p.record.expiresAtMs, t0 + 7 * ce::kDayMs);
    EQ(r.Commit(p), cx::PetResult::Ok);
    EQ(r.PlanPurchase(cat, 101, ce::Tenure::SevenDays, t0, 12).result, cx::PetResult::NotAPet);
    EQ(r.PlanPurchase(cat, 999, ce::Tenure::SevenDays, t0, 12).result, cx::PetResult::UnknownPet);
    EQ(r.PlanPurchase(cat, 202, ce::Tenure::SevenDays, t0, 11).result, cx::PetResult::BadUid);  // uid in use
    // renewal extends from the current expiry (same uid)
    auto rn = r.PlanPurchase(cat, 201, ce::Tenure::ThirtyDays, t0 + ce::kDayMs, 99);
    EQ(rn.result, cx::PetResult::Ok);
    CHECK(rn.renewal && rn.record.instanceUid == 11);
    EQ(rn.record.expiresAtMs, t0 + 37 * ce::kDayMs);
    EQ(r.Commit(rn), cx::PetResult::Ok);
    // summon / expiry
    EQ(r.Summon(11, t0, false), cx::PetResult::Dead);
    EQ(r.Summon(11, t0, true), cx::PetResult::Ok);
    EQ(r.Summon(11, t0, true), cx::PetResult::AlreadySummoned);
    const std::uint64_t exp = t0 + 37 * ce::kDayMs;
    CHECK(r.Summoned(exp - 1) != nullptr);
    CHECK(!r.Tick(exp - 1));
    CHECK(r.Summoned(exp) == nullptr);  // expires exactly at expiresAtMs
    CHECK(r.Tick(exp));
    EQ(r.SummonedUid(), 0u);
    EQ(r.Summon(11, exp, true), cx::PetResult::Expired);
    EQ(r.Dismiss(), cx::PetResult::NotSummoned);
    // expired rental renews from now; permanent upgrade keeps uid; permanent cannot be re-bought
    auto again = r.PlanPurchase(cat, 201, ce::Tenure::SevenDays, exp + 5, 0);
    EQ(again.record.expiresAtMs, exp + 5 + 7 * ce::kDayMs);
    auto perm = r.PlanPurchase(cat, 201, ce::Tenure::Permanent, exp + 5, 0);
    EQ(perm.result, cx::PetResult::Ok);
    CHECK(perm.record.tenure == ce::Tenure::Permanent && perm.record.expiresAtMs == 0 && perm.record.instanceUid == 11);
    EQ(r.Commit(perm), cx::PetResult::Ok);
    EQ(r.PlanPurchase(cat, 201, ce::Tenure::SevenDays, exp + 6, 0).result, cx::PetResult::AlreadyPermanent);
    EQ(r.PlanPurchase(cat, 202, ce::Tenure::SevenDays, ce::kMaximumEpochMs, 12).result, cx::PetResult::BadClock);
    // op builder charges the right currency
    auto owl = r.PlanPurchase(cat, 202, ce::Tenure::SevenDays, t0, 12);
    tw::OpRequest q;
    CHECK(cx::BuildPetPurchaseOp(owl, 5, "op-owl", 1, q));
    CHECK(q.pointsDelta == -200 && q.goldDelta == 0 && q.petGrants.size() == 1 && q.petGrants[0].uid == 12);
}

// ---------------------------------------------------------------- snapshot ordering + caps
static mmo::items::MountState MountedOn(const mmo::items::MountCatalog& mc, std::uint32_t sku, std::uint64_t now)
{
    mmo::items::MountState m;
    m.Grant(*mc.Find(sku), now);
    CHECK(m.BeginSummon(mc, sku, now, true, false, false, 0, 0) == mmo::items::MountResult::Ok);
    m.Update(now + mmo::items::MOUNT_SUMMON_CAST_MS, 0, 0);
    CHECK(m.Mounted());
    return m;
}

static void TestOrdering()
{
    auto cat = LoadCatalog();
    auto mc = LoadMounts();
    const std::uint64_t t = 1000;
    // Attacker on a Gloamwing Drake (crit +500 bp), base crit 0. Roll 300 < 500 -> crit only with the mount bonus.
    auto am = MountedOn(mc, 9, t);
    mmo::items::MountState dm;  // defender on foot
    cr::Combatant a, d;
    a.mount = &am; d.mount = &dm;
    ScriptRng rng;
    rng.q = {300};  // dodge 0 / block 0 -> no draw; crit draws 300
    auto o1 = cr::ResolveAttackAction(cat, a, d, rng, t + 2000);
    EQ(o1.mods.critBp, 500u);
    CHECK(o1.crit);                 // the dismounting attack still crits
    CHECK(!am.Mounted());           // dismount applied after resolution
    EQ(am.LastReason(), mmo::items::DismountReason::Attacked);
    rng.q = {300};
    auto o2 = cr::ResolveAttackAction(cat, a, d, rng, t + 3000);
    EQ(o2.mods.critBp, 0u);         // next attack: no mount bonus
    CHECK(!o2.crit);

    // Defender on an Ashhorn Stag (block +600 bp, dodge +400, defense +40). Roll: dodge 9999 (miss), block 100 (hit).
    auto dm2 = MountedOn(mc, 6, t);
    mmo::items::MountState onFoot;
    cr::Combatant a2, d2;
    a2.mount = &onFoot; d2.mount = &dm2;
    d2.defend.defense = 10;
    rng.q = {9999, 100};
    auto h1 = cr::ResolveAttackAction(cat, a2, d2, rng, t + 2000);
    EQ(h1.mods.blockBp, 600u);
    EQ(h1.mods.dodgeBp, 400u);
    EQ(h1.mods.defense, 50u);
    CHECK(!h1.dodged && h1.blocked); // block applies on the hit that dismounts
    CHECK(!dm2.Mounted());
    EQ(dm2.LastReason(), mmo::items::DismountReason::Damaged);
    rng.q = {9999, 100};
    auto h2 = cr::ResolveAttackAction(cat, a2, d2, rng, t + 3000);
    EQ(h2.mods.blockBp, 0u);
    CHECK(!h2.blocked);
    EQ(h2.mods.defense, 10u);
    // A dodged hit does not dismount the defender.
    auto dm3 = MountedOn(mc, 6, t);
    cr::Combatant d3;
    d3.mount = &dm3;
    rng.q = {10};
    auto h3 = cr::ResolveAttackAction(cat, a2, d3, rng, t + 2000);
    CHECK(h3.dodged && dm3.Mounted());

    // Pet effects do not depend on mounting.
    cx::PetRoster pets;
    auto pp = pets.PlanPurchase(cat, 203, ce::Tenure::Permanent, t, 77);
    EQ(pets.Commit(pp), cx::PetResult::Ok);
    EQ(pets.Summon(77, t, true), cx::PetResult::Ok);
    mmo::items::MountState none;
    auto s = cr::TakeSnapshot(cat, none, &pets, t);
    CHECK(!s.mounted && s.armorPenetration == 15 && s.assistAttack == 25);
    cr::DefenderBase db; db.defense = 100;
    EQ(cr::ComputeModifiers({}, s, db, {}).defense, 85u);
}

static void TestCaps()
{
    cr::EffectSnapshot huge;
    huge.mounted = true;
    huge.critBp = 9000; huge.blockBp = 9000; huge.dodgeBp = 9000; huge.defense = 900000; huge.runSpeedBp = 50000;
    huge.lootBp = 90000; huge.hpPerSecond = 100000; huge.petCatalogId = 1; huge.experienceBp = 90000;
    huge.armorPenetration = 900000; huge.magicProcBp = 9000; huge.magicProcSkillId = 3; huge.autoLootRadiusMilli = 90000;
    cr::AttackerBase ab; ab.critBp = 2000;
    cr::DefenderBase db; db.blockBp = 1000; db.dodgeBp = 1000; db.defense = 100;
    auto m = cr::ComputeModifiers(ab, huge, db, huge);
    EQ(m.critBp, cr::kCapCritBp);
    EQ(m.blockBp, cr::kCapBlockBp);
    EQ(m.dodgeBp, cr::kCapDodgeBp);
    EQ(m.magicProcBp, cr::kCapMagicProcBp);
    EQ(m.defense, 100u);  // defense bonus 5000 cap - pen 5000 cap
    EQ(cr::ApplyExperienceBonus(1000, huge), 2000u);
    EQ(cr::ApplyLootBonus(3000, huge), 6000u);
    EQ(cr::ApplyLootBonus(8000, huge), 10000u);
    CHECK(cr::CompanionMoveSpeed(5.0f, 1.6f, huge) <= 5.0f * cr::kMaxTotalMoveMul + 1e-4f);
    std::uint64_t carry = 0;
    EQ(cr::RegenTick(huge, true, 1, 100000, 1000, carry), static_cast<std::int32_t>(1 + cr::kCapHpPerSecond));
    std::vector<cr::DropView> drops{{1, 9.0f, 0.0f, true}};
    CHECK(cr::SelectAutoLoot(huge, 0, 0, drops).empty());  // 9 tiles > 8-tile cap
    EQ(cr::ApplyExperienceBonus(~0ull, huge), ~0ull);       // saturates
}

static void TestTicks()
{
    auto cat = LoadCatalog();
    auto mc = LoadMounts();
    auto pony = MountedOn(mc, 3, 0);  // Dustmane Pony: HpPerSecond 5, loot +500 bp, run +500 bp
    auto s = cr::TakeSnapshot(cat, pony, nullptr, 2000);
    EQ(s.hpPerSecond, 5u);
    std::uint64_t carry = 0;
    EQ(cr::RegenTick(s, true, 50, 100, 400, carry), 50);   // < 1 s accumulated
    EQ(carry, 400u);
    EQ(cr::RegenTick(s, true, 50, 100, 700, carry), 55);   // 1.1 s -> +5
    EQ(carry, 100u);
    EQ(cr::RegenTick(s, true, 98, 100, 1000, carry), 100); // clamps at max
    EQ(cr::RegenTick(s, false, 50, 100, 5000, carry), 50); // dead: none
    carry = 0;
    EQ(cr::RegenTick(s, true, 1, 1000, 60000, carry), 1 + 5 * 5);  // a stalled tick grants at most 5 s
    mmo::items::MountState foot;
    auto sf = cr::TakeSnapshot(cat, foot, nullptr, 2000);
    carry = 0;
    EQ(cr::RegenTick(sf, true, 50, 100, 5000, carry), 50); // unmounted: none
    EQ(cr::ApplyLootBonus(1000, s), 1050u);
    EQ(cr::ApplyLootBonus(1000, sf), 1000u);

    // auto-loot filter
    cx::PetRoster pets;
    EQ(pets.Commit(pets.PlanPurchase(cat, 201, ce::Tenure::Permanent, 0, 5)), cx::PetResult::Ok);
    auto noPet = cr::TakeSnapshot(cat, foot, &pets, 0);
    std::vector<cr::DropView> drops{
        {1, 1.0f, 0.0f, true}, {2, 0.5f, 0.0f, false}, {3, 2.9f, 0.0f, true}, {4, 3.5f, 0.0f, true},
        {5, 0.2f, 0.2f, true}, {6, 1.0f, 1.0f, true}, {7, 0.1f, 0.0f, true}};
    CHECK(cr::SelectAutoLoot(noPet, 0, 0, drops).empty());  // not summoned
    EQ(pets.Summon(5, 0, true), cx::PetResult::Ok);
    auto ps = cr::TakeSnapshot(cat, foot, &pets, 0);
    auto ids = cr::SelectAutoLoot(ps, 0, 0, drops);
    EQ(ids, (std::vector<std::uint64_t>{7, 5, 1, 6}));      // nearest first, ineligible 2 and far 4 skipped, max 4
    // XP bonus and pet assist
    cx::PetRoster owl;
    EQ(owl.Commit(owl.PlanPurchase(cat, 202, ce::Tenure::Permanent, 0, 6)), cx::PetResult::Ok);
    EQ(owl.Summon(6, 0, true), cx::PetResult::Ok);
    EQ(cr::ApplyExperienceBonus(1234, cr::TakeSnapshot(cat, foot, &owl, 0)), 1357u);
    cx::PetRoster sprite;
    EQ(sprite.Commit(sprite.PlanPurchase(cat, 204, ce::Tenure::Permanent, 0, 8)), cx::PetResult::Ok);
    EQ(sprite.Summon(8, 0, true), cx::PetResult::Ok);
    auto hs = cr::TakeSnapshot(cat, foot, &sprite, 0);
    std::uint64_t next = 0;
    EQ(cr::PetAssistTick(hs, 100, next, true, false, 80, 100).heal, 0u);  // >= 50 %: no heal
    EQ(cr::PetAssistTick(hs, 100, next, true, false, 40, 100).heal, 40u);
    EQ(next, 100 + cr::kPetAssistIntervalMs);
    EQ(cr::PetAssistTick(hs, 101, next, true, false, 40, 100).heal, 0u);  // interval
    // magic proc rolls only with a summoned proc pet
    cx::PetRoster wisp;
    EQ(wisp.Commit(wisp.PlanPurchase(cat, 205, ce::Tenure::Permanent, 0, 9)), cx::PetResult::Ok);
    EQ(wisp.Summon(9, 0, true), cx::PetResult::Ok);
    auto ws = cr::TakeSnapshot(cat, foot, &wisp, 0);
    ScriptRng rng;
    rng.q = {9999};  // dodge / block / crit are 0 (no draw): the only draw is the proc roll
    auto h = cr::ResolveHit(cr::ComputeModifiers({}, ws, {}, {}), rng);
    EQ(rng.draws, 1);
    EQ(h.magicProcSkillId, 0u);
    rng.q = {10};
    h = cr::ResolveHit(cr::ComputeModifiers({}, ws, {}, {}), rng);
    EQ(h.magicProcSkillId, 3u);
}

// ---------------------------------------------------------------- persistence
static std::string Fresh(const char* name)
{
    fs::path p = g_dir / name;
    std::error_code ec;
    for (const char* suf : {"", "-wal", "-shm", "-journal"}) fs::remove(fs::path(p.string() + suf), ec);
    return p.string();
}
static long long RawInt(sqlite3* db, const char* sql)
{
    sqlite3_stmt* s = nullptr; long long v = -999;
    if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
        v = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return v;
}

static void TestPersistence()
{
    auto cat = LoadCatalog();
    {
        std::string p = Fresh("pets.db");
        sqlite3* db = nullptr;
        CHECK(sqlite3_open(p.c_str(), &db) == SQLITE_OK);
        tw::TownItemStore st;
        EQ(st.Attach(db), tw::TwStatus::Ok);
        EQ(st.SchemaVersion(), tw::kTownItemsSchemaVersion);  // v3 since lane outbox
        EQ(st.SaveWallet(5, tw::Wallet{10000, 1000}), tw::TwStatus::Ok);
        std::uint64_t uid = 0;
        EQ(st.AllocateUid(uid), tw::TwStatus::Ok);
        cx::PetRoster r;
        auto plan = r.PlanPurchase(cat, 202, ce::Tenure::SevenDays, 1000, uid);
        tw::OpRequest q;
        CHECK(cx::BuildPetPurchaseOp(plan, 5, "pet-buy-1", 1000, q));
        tw::OpResult res;
        bool replayed = true;
        EQ(st.ApplyOp(q, res, replayed), tw::TwStatus::Ok);
        CHECK(!replayed && res.walletAfter.points == 800);
        EQ(st.ApplyOp(q, res, replayed), tw::TwStatus::Ok);  // idempotent replay: no second charge
        CHECK(replayed && res.walletAfter.points == 800);
        EQ(r.Commit(plan), cx::PetResult::Ok);
        EQ(st.SetSummonedPet(5, uid), tw::TwStatus::Ok);
        EQ(st.SetSummonedPet(5, uid + 100), tw::TwStatus::NotFound);
        EQ(st.SetSummonedPet(6, uid), tw::TwStatus::NotFound);  // someone else's pet
        std::vector<tw::OwnedPetRow> rows;
        EQ(st.LoadPets(5, rows), tw::TwStatus::Ok);
        EQ(rows.size(), 1u);
        CHECK(rows[0].uid == uid && rows[0].catalogId == 202 && rows[0].tenureDays == 7 &&
              rows[0].expiresAtMs == static_cast<std::int64_t>(1000 + 7 * ce::kDayMs) && rows[0].summoned);
        cx::PetRoster back;
        CHECK(back.LoadFrom(rows));
        EQ(back.SummonedUid(), uid);
        CHECK(back.Find(uid) && back.Find(uid)->expiresAtMs == plan.record.expiresAtMs);
        // owner change refused; unallocated uid refused
        tw::OpRequest steal = q;
        steal.opId = "steal"; steal.characterId = 6; steal.pointsDelta = 0;
        EQ(st.ApplyOp(steal, res, replayed), tw::TwStatus::Conflict);
        tw::OpRequest ghost = q;
        ghost.opId = "ghost"; ghost.pointsDelta = 0; ghost.petGrants[0].uid = 999999;
        EQ(st.ApplyOp(ghost, res, replayed), tw::TwStatus::InvalidInput);
        tw::OpRequest badRow = q;
        badRow.opId = "badrow"; badRow.petGrants[0].tenureDays = 0;  // permanent with expiry
        EQ(st.ApplyOp(badRow, res, replayed), tw::TwStatus::InvalidInput);
        st.Detach();
        // corrupt row (two summoned) refused on attach
        CHECK(sqlite3_exec(db, "PRAGMA ignore_check_constraints = ON; DROP INDEX town_pets_one_summoned;"
                               "INSERT INTO town_pets VALUES (50, 5, 201, 0, 0, 1);"
                               "UPDATE town_uid_counter SET next_uid = 100;", nullptr, nullptr, nullptr) == SQLITE_OK);
        tw::TownItemStore st2;
        EQ(st2.Attach(db), tw::TwStatus::Corrupt);
        sqlite3_close(db);
    }
    {
        // v1 -> v2 upgrade: build a v1 database (v2 schema minus town_pets, marker 1) and attach.
        std::string p = Fresh("v1.db");
        sqlite3* db = nullptr;
        CHECK(sqlite3_open(p.c_str(), &db) == SQLITE_OK);
        { tw::TownItemStore s; EQ(s.Attach(db), tw::TwStatus::Ok); EQ(s.SaveWallet(3, tw::Wallet{7, 8}), tw::TwStatus::Ok); }
        CHECK(sqlite3_exec(db, "DROP TABLE town_outbox; DROP TABLE town_pets; UPDATE mmo_town_items_meta SET version = 1;", nullptr, nullptr,
                           nullptr) == SQLITE_OK);
        CHECK(sqlite3_exec(db, "PRAGMA user_version = 16;", nullptr, nullptr, nullptr) == SQLITE_OK);
        tw::TownItemStore s;
        EQ(s.Attach(db), tw::TwStatus::Ok);
        EQ(s.SchemaVersion(), tw::kTownItemsSchemaVersion);  // v1 -> v3 (lane outbox)
        EQ(RawInt(db, "SELECT count(*) FROM sqlite_master WHERE name = 'town_pets'"), 1);
        EQ(RawInt(db, "PRAGMA user_version"), 16);  // main schema pin untouched
        tw::Wallet w;
        EQ(s.LoadWallet(3, w), tw::TwStatus::Ok);
        CHECK(w.gold == 7 && w.points == 8);        // v1 data preserved
        std::vector<tw::OwnedPetRow> rows;
        EQ(s.LoadPets(3, rows), tw::TwStatus::Ok);
        CHECK(rows.empty());
        s.Detach();
        // v1 marker with a v2 table present -> Corrupt
        CHECK(sqlite3_exec(db, "UPDATE mmo_town_items_meta SET version = 1;", nullptr, nullptr, nullptr) == SQLITE_OK);
        tw::TownItemStore s2;
        EQ(s2.Attach(db), tw::TwStatus::Corrupt);
        sqlite3_close(db);
    }
}

int main(int argc, char** argv)
{
    g_dir = argc > 1 ? fs::path(argv[1]) : fs::path("companion_server_tests_db");
    std::error_code ec;
    fs::create_directories(g_dir, ec);
    TestGoddess();
    TestCatalog();
    TestPets();
    TestOrdering();
    TestCaps();
    TestTicks();
    TestPersistence();
    std::printf("companion_server_tests: %d passed, %d failed\n", g_pass, g_fail);
    fs::remove_all(g_dir, ec);
    return g_fail == 0 ? 0 : 1;
}
