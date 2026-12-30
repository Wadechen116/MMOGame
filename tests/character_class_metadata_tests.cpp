#include "CharacterClassMetadata.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <set>

namespace {
unsigned checks = 0;
void Check(bool value, int line)
{
    ++checks;
    if (!value) { std::fprintf(stderr, "FAIL character class metadata line %d\n", line); std::exit(1); }
}
#define CHECK(value) Check(bool(value), __LINE__)
namespace M = CharacterClassMetadata;

void IdentitiesAndProfiles()
{
    CHECK(M::Count == 5 && M::LegacyCount == 4 && M::SkillsPerClass == 4);
    CHECK(static_cast<int>(CharacterClass::Warrior) == 0);
    CHECK(static_cast<int>(CharacterClass::Mage) == 1);
    CHECK(static_cast<int>(CharacterClass::Archer) == 2);
    CHECK(static_cast<int>(CharacterClass::Assassin) == 3);
    CHECK(static_cast<int>(CharacterClass::Sniper) == 4);
    constexpr std::array<const char*, 5> names{{"Warrior", "Mage", "Archer", "Assassin", "Sniper"}};
    for (std::uint32_t raw = 0; raw < 512; ++raw) {
        CHECK(M::Valid(raw) == (raw < 5));
        CHECK(M::IsLegacy(raw) == (raw < 4));
        CHECK(M::SupportsClass(raw, false) == (raw < 4));
        CHECK(M::SupportsClass(raw, true) == (raw < 5));
        if (raw < 5) CHECK(std::strcmp(M::Name(raw), names[raw]) == 0);
        else CHECK(M::Name(raw) == nullptr);
    }
    for (auto raw : {std::numeric_limits<std::uint32_t>::max(), std::uint32_t{65536}, std::uint32_t{1} << 31}) {
        CHECK(!M::Valid(raw) && !M::IsLegacy(raw));
        CHECK(!M::SupportsClass(raw, false) && !M::SupportsClass(raw, true));
        CHECK(M::Name(raw) == nullptr);
        CHECK(M::Category(raw) == M::AttackCategory::Unknown);
    }
}

void CategoriesAndMasks()
{
    CHECK(M::KnownClassMask == 0x1f);
    CHECK(M::Category(0) == M::AttackCategory::Melee);
    CHECK(M::Category(3) == M::AttackCategory::Melee);
    CHECK(M::Category(1) == M::AttackCategory::Ranged);
    CHECK(M::Category(2) == M::AttackCategory::Ranged);
    CHECK(M::Category(4) == M::AttackCategory::Ranged);
    for (std::uint32_t raw = 0; raw < 256; ++raw) {
        const auto expected = raw < 5 ? (std::uint32_t{1} << raw) : 0;
        CHECK(M::Mask(raw) == expected);
        if (raw >= 5) CHECK(M::Category(raw) == M::AttackCategory::Unknown);
        for (std::uint32_t mask = 0; mask < 256; ++mask) {
            CHECK(M::ValidClassMask(mask) == (mask <= 0x1f));
            CHECK(M::MaskAllows(mask, raw) ==
                  (mask <= 0x1f && raw < 5 && (mask & expected) != 0));
        }
    }
    CHECK(M::Mask(std::numeric_limits<std::uint32_t>::max()) == 0);
    CHECK(!M::ValidClassMask(std::numeric_limits<std::uint32_t>::max()));
    for (unsigned bit = 5; bit < 32; ++bit) {
        const auto unknown = std::uint32_t{1} << bit;
        CHECK(!M::ValidClassMask(unknown));
        CHECK(!M::MaskAllows(unknown | M::Mask(4), 4));
    }
}

void Skills()
{
    std::set<std::uint32_t> unique;
    for (std::uint32_t raw = 0; raw < 5; ++raw) {
        for (std::uint32_t slot = 0; slot < 4; ++slot) {
            const auto id = M::SkillId(raw, slot);
            CHECK(id == raw * 4 + slot + 1);
            CHECK(unique.insert(id).second);
            CHECK(M::SkillName(raw, slot) != nullptr && std::strlen(M::SkillName(raw, slot)) > 0);
            if (raw < 4) CHECK(id <= 16);
            else CHECK(id >= 17 && id <= 20);
        }
        for (auto slot : {std::uint32_t{4}, std::uint32_t{255}, std::numeric_limits<std::uint32_t>::max()}) {
            CHECK(M::SkillId(raw, slot) == 0);
            CHECK(M::SkillName(raw, slot) == nullptr);
        }
    }
    CHECK(unique.size() == 20);
    constexpr std::array<const char*, 4> sniper{{"Precision Shot", "Burst Fire", "Steady Aim", "Piercing Barrage"}};
    for (std::uint32_t slot = 0; slot < 4; ++slot) CHECK(std::strcmp(M::SkillName(4, slot), sniper[slot]) == 0);
    for (auto raw : {std::uint32_t{5}, std::uint32_t{255}, std::numeric_limits<std::uint32_t>::max()}) {
        for (std::uint32_t slot = 0; slot < 5; ++slot) {
            CHECK(M::SkillId(raw, slot) == 0);
            CHECK(M::SkillName(raw, slot) == nullptr);
        }
    }
}

void BaseStatsFailClosed()
{
    for (std::uint32_t raw = 0; raw < 5; ++raw) {
        M::BaseStats out{};
        CHECK(M::TryGetBaseStats(raw, out));
        CHECK(out.maxHp == 100 && out.maxMp == 50 && out.attack == 10 && out.defense == 5);
        CHECK(out.critChance == 0.05f && out.critDamage == 2.0f);
    }
    for (auto raw : {std::uint32_t{5}, std::uint32_t{255}, std::numeric_limits<std::uint32_t>::max()}) {
        M::BaseStats out{11, 22, 33, 44, 0.75f, 3.0f};
        CHECK(!M::TryGetBaseStats(raw, out));
        CHECK(out.maxHp == 11 && out.maxMp == 22 && out.attack == 33 && out.defense == 44);
        CHECK(out.critChance == 0.75f && out.critDamage == 3.0f);
    }
}
} // namespace

int main()
{
    IdentitiesAndProfiles(); CategoriesAndMasks(); Skills(); BaseStatsFailClosed();
    std::printf("PASS character class metadata: %u checks\n", checks);
}
