// Lane p4mount: mount catalog parser, summon cast/interrupt, dismount triggers, combat block, expiry,
// movement-validation allowance (mounted vs unmounted), chase-speed policy.
#include "Mounts.h"
#include "MovementRules.h"
#include "Constants.h"
#include <cstdio>
#include <cstdlib>
#include <string>

using namespace mmo::items;
static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static const char* kCat =
    "# test\nmount 1 Pony 1.30 7 1500 gold\nmount 2 Pony 1.30 perm 12000 gold\nmount 5 Drake 1.60 30 900 points\n";

static MountCatalog Cat() { MountCatalog c; std::string e; CHECK(ParseMountCatalog(kCat, c, e)); return c; }

// Distance covered in `ms` of 50 ms move packets toward a far target at allowance `speed`.
static float Travel(float speed, uint64_t ms)
{
    MovementRules::Budget b; b.Reset(0);
    float x = 10, y = 10;
    for (uint64_t t = 50; t <= ms; t += 50) MovementRules::Move(b, x, y, 500, 10, t, 100, speed, 0.5f, 0.5f, 999, 999);
    return x - 10;
}

static void Parsing()
{
    MountCatalog c; std::string e;
    CHECK(ParseMountCatalog(kCat, c, e) && c.byId.size() == 3);
    CHECK(c.Find(2)->durationDays == 0 && c.Find(1)->durationDays == 7 && c.Find(5)->price == 900);
    CHECK(c.Find(5)->currency == Currency::Points && c.Find(1)->currency == Currency::Gold);
    const char* bad[] = {"", "mount 1 A 1.3 7 1\n", "mount 0 A 1.3 7 1 gold\n", "mount 1 A 1.0 7 1 gold\n", "mount 1 A 2.5 7 1 gold\n",
                         "mount 1 A 1.3 0 1 gold\n", "mount 1 A 1.3 14 1 gold\n", "mount 1 A 1.3 x 1 gold\n",
                         "mount 1 A-b 1.3 7 1 gold\n", "horse 1 A 1.3 7 1 gold\n", "mount 1 A 1.3 7 1 gems\n",
                         "mount 1 A 1.3 7 1 gold\nmount 1 B 1.3 7 1 gold\n", "mount 1 A 1.3 7 -5 gold\n", "mount 1 A nan 7 1 gold\n"};
    for (const char* b : bad) { MountCatalog o; o.byId[9] = {}; CHECK(!ParseMountCatalog(b, o, e) && !e.empty() && o.byId.count(9)); }
    MountCatalog f;
    CHECK(LoadMountCatalogFile(MMO_MOUNT_CATALOG, f, e));
    for (auto& kv : f.byId) CHECK(kv.second.speedMul > 1.0f && kv.second.speedMul <= 1.6f);
}

static MountState Owner(const MountCatalog& c, uint64_t now) { MountState m; m.Grant(*c.Find(2), now); m.Grant(*c.Find(1), now); return m; }

static void SummonCast()
{
    auto c = Cat(); auto m = Owner(c, 0);
    CHECK(m.BeginSummon(c, 2, 1000, true, false, false, 5, 5) == MountResult::Ok);
    CHECK(m.Phase() == MountPhase::Casting && m.SpeedMul() == 1.0f);
    CHECK(!m.Update(1000 + MOUNT_SUMMON_CAST_MS - 1, 5, 5));
    CHECK(m.Update(1000 + MOUNT_SUMMON_CAST_MS, 5, 5) && m.Mounted() && m.SpeedMul() > 1.29f);
    // interrupt by move
    MountState a = Owner(c, 0);
    a.BeginSummon(c, 2, 0, true, false, false, 5, 5);
    CHECK(a.Update(100, 5.5f, 5) && a.Phase() == MountPhase::None);
    // interrupt by hit
    MountState h = Owner(c, 0);
    h.BeginSummon(c, 2, 0, true, false, false, 5, 5);
    h.OnDamaged(100);
    CHECK(h.Phase() == MountPhase::None && !h.Update(5000, 5, 5) && !h.Mounted());
    // rejections
    MountState r = Owner(c, 0);
    CHECK(r.BeginSummon(c, 77, 0, true, false, false, 0, 0) == MountResult::UnknownMount);
    CHECK(r.BeginSummon(c, 5, 0, true, false, false, 0, 0) == MountResult::NotOwned);
    CHECK(r.BeginSummon(c, 2, 0, false, false, false, 0, 0) == MountResult::Dead);
    CHECK(r.BeginSummon(c, 2, 0, true, true, false, 0, 0) == MountResult::InDungeon);
    CHECK(r.BeginSummon(c, 2, 0, true, false, false, 0, 0, /*zoneAllowsMounts*/ false) == MountResult::NotAllowedHere);
    CHECK(r.BeginSummon(c, 2, 0, true, false, false, 0, 0, /*safe town*/ true) == MountResult::Ok);
}

static MountState Riding(const MountCatalog& c)
{
    MountState m = Owner(c, 0);
    m.BeginSummon(c, 2, 0, true, false, false, 1, 1);
    m.Update(MOUNT_SUMMON_CAST_MS, 1, 1);
    CHECK(m.Mounted());
    return m;
}

static void Dismounts()
{
    auto c = Cat();
    struct { DismountReason r; void (*f)(MountState&); } cases[] = {
        {DismountReason::Manual, [](MountState& m) { m.Dismount(DismountReason::Manual); }},
        {DismountReason::Damaged, [](MountState& m) { m.OnDamaged(9000); }},
        {DismountReason::Attacked, [](MountState& m) { m.OnAttack(9000); }},
        {DismountReason::SkillUsed, [](MountState& m) { m.OnSkillUsed(9000); }},
        {DismountReason::EnteredDungeon, [](MountState& m) { m.OnEnterDungeon(); }},
        {DismountReason::Died, [](MountState& m) { m.OnDied(); }},
        {DismountReason::MapTransfer, [](MountState& m) { m.OnMapTransfer(); }},
    };
    for (auto& k : cases)
    {
        MountState m = Riding(c);
        k.f(m);
        CHECK(!m.Mounted() && m.SpeedMul() == 1.0f && m.LastReason() == k.r && m.DismountCount() == 1);
        CHECK(m.Dismount(DismountReason::Manual) == MountResult::NotMounted);
    }
}

static void CombatBlock()
{
    auto c = Cat();
    MountState m = Owner(c, 0);
    CHECK(m.BeginSummon(c, 2, 0, true, false, /*aggroed*/ true, 0, 0) == MountResult::InCombat);
    m.OnDamaged(10000);
    CHECK(m.BeginSummon(c, 2, 10000 + MOUNT_COMBAT_LOCK_MS - 1, true, false, false, 0, 0) == MountResult::InCombat);
    CHECK(m.BeginSummon(c, 2, 10000 + MOUNT_COMBAT_LOCK_MS, true, false, false, 0, 0) == MountResult::Ok);
    MountState a = Owner(c, 0);
    a.OnAttack(500);
    CHECK(a.BeginSummon(c, 2, 1000, true, false, false, 0, 0) == MountResult::InCombat);
}

static void Expiry()
{
    auto c = Cat();
    const uint64_t day = 86400000ull;
    MountState m; m.Grant(*c.Find(1), 0);
    CHECK(m.BeginSummon(c, 1, 0, true, false, false, 0, 0) == MountResult::Ok);
    m.Update(MOUNT_SUMMON_CAST_MS, 0, 0);
    CHECK(m.Mounted() && !m.Update(7 * day - 1, 0, 0) && m.Mounted());
    CHECK(m.Update(7 * day, 0, 0) && !m.Mounted() && m.LastReason() == DismountReason::Expired);
    CHECK(m.BeginSummon(c, 1, 7 * day, true, false, false, 0, 0) == MountResult::Expired);
    m.Grant(*c.Find(1), 8 * day);  // re-buy extends from now
    CHECK(m.Owns(1, 15 * day - 1) && !m.Owns(1, 15 * day));
    MountState p; p.Grant(*c.Find(2), 0);
    CHECK(p.Owns(2, 3650 * day));
}

static void MoveValidation()
{
    auto c = Cat();
    const float base = PLAYER_MOVE_SPEED;  // gmSpeed 1
    MountState mounted = Riding(c), none = Owner(c, 0);
    const float mountedSpeed = base * 1.30f;
    const float dM = Travel(MountedMoveSpeed(base, mounted), 2000);
    const float dN = Travel(MountedMoveSpeed(base, none), 2000);
    // mounted rider reaching mounted speed is accepted (covers ~speed*t)
    CHECK(dM >= mountedSpeed * 2.0f - 0.2f);
    // the same speed unmounted is clamped to run speed (+ budget tolerance 0.25 s)
    CHECK(dN <= base * 2.0f + base * 0.25f + 0.01f);
    CHECK(dN < mountedSpeed * 2.0f - 0.5f);
    // dismount restores the old limit immediately
    mounted.OnDamaged(9999);
    CHECK(MountedMoveSpeed(base, mounted) == base);
    CHECK(MountedMoveSpeed(base, none) == base);
    // policy: mounted outruns chase 2.0 by a wider margin, but mounting is refused while aggroed
    CHECK(mountedSpeed - 2.0f > base - 2.0f);
    MountState chased = Owner(c, 0);
    CHECK(chased.BeginSummon(c, 2, 0, true, false, true, 0, 0) == MountResult::InCombat);
}

int main()
{
    Parsing(); SummonCast(); Dismounts(); CombatBlock(); Expiry(); MoveValidation();
    std::printf(g_fail ? "mount_tests: %d failure(s)\n" : "mount_tests: OK%.0d\n", g_fail);
    return g_fail ? 1 : 0;
}
