// Shared must remain usable after Qt defines its keyword macros.
#define slots
#define signals public
#define emit
#include "CompanionEffects.h"
#include <array>
#include <cstdio>
#include <cstdlib>

namespace C = CompanionEffects;
namespace {
unsigned checks = 0;
#define CHECK(expression) do { ++checks; if (!(expression)) { std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#expression); std::exit(1); } } while(false)
C::Effect Example(C::EffectKind kind)
{
    C::Effect result{kind,1,0,0};
    switch(kind) {
    case C::EffectKind::BlockChance: case C::EffectKind::DodgeChance: case C::EffectKind::CriticalChanceBonus: result.value=0;result.chanceBasisPoints=1;break;
    case C::EffectKind::ComboSkill: result.value=0;result.skillId=0x80000001u;break;
    case C::EffectKind::MagicProc: result.value=0;result.chanceBasisPoints=1;result.skillId=0xffffffffu;break;
    default:break;
    }
    return result;
}
C::CatalogEntry Entry(std::uint32_t id,C::CompanionKind kind)
{
    C::CatalogEntry entry{id,kind,{}};
    for(unsigned effect=1;effect<=14;++effect)
        if(C::Applicable(kind,static_cast<C::EffectKind>(effect)))entry.effects.push_back(Example(static_cast<C::EffectKind>(effect)));
    return entry;
}
void EnumerationsAndEffectShapes()
{
    for(unsigned raw=0;raw<256;++raw) {
        const auto companion=static_cast<C::CompanionKind>(raw);
        CHECK(C::Valid(companion)==(raw==1||raw==2));
        const auto tenure=static_cast<C::Tenure>(raw);
        CHECK(C::Valid(tenure)==(raw==0||raw==7||raw==30));
        const auto effect=static_cast<C::EffectKind>(raw);
        CHECK(C::Valid(effect)==(raw>=1&&raw<=14));
        for(unsigned species=0;species<256;++species) {
            const auto kind=static_cast<C::CompanionKind>(species);
            const bool applicable=(species==1&&raw>=1&&raw<=8)||(species==2&&raw>=9&&raw<=14);
            CHECK(C::Applicable(kind,effect)==applicable);
            CHECK(C::ValidEffect(kind,Example(effect))==applicable);
        }
    }
    for(unsigned raw=1;raw<=14;++raw) {
        const auto effectKind=static_cast<C::EffectKind>(raw);
        const auto kind=raw<=8?C::CompanionKind::Mount:C::CompanionKind::Pet;
        auto effect=Example(effectKind);CHECK(C::ValidEffect(kind,effect));
        const bool amount=effect.value!=0,probability=effect.chanceBasisPoints!=0,skill=effect.skillId!=0;
        effect.value=C::kMaximumValue;CHECK(C::ValidEffect(kind,effect)==amount);
        effect.value=C::kMaximumValue+1;CHECK(!C::ValidEffect(kind,effect));
        effect=Example(effectKind);effect.value=0;CHECK(C::ValidEffect(kind,effect)==!amount);
        for(const auto chance:std::array<std::uint16_t,5>{{0,1,10000,10001,65535}}) {
            effect=Example(effectKind);effect.chanceBasisPoints=chance;
            CHECK(C::ValidEffect(kind,effect)==(probability?(chance>0&&chance<=10000):chance==0));
        }
        effect=Example(effectKind);effect.skillId=0;CHECK(C::ValidEffect(kind,effect)==!skill);
        effect=Example(effectKind);effect.skillId=1;CHECK(C::ValidEffect(kind,effect)==skill);
    }
    // Critical chance is the clarified user requirement; no extra damage proc.
    C::Effect critical{C::EffectKind::CriticalChanceBonus,0,1000,0};
    CHECK(C::ValidEffect(C::CompanionKind::Mount,critical));
    critical.value=2500;CHECK(!C::ValidEffect(C::CompanionKind::Mount,critical));
    critical.skillId=1;CHECK(!C::ValidEffect(C::CompanionKind::Mount,critical));
}
void CatalogSnapshots()
{
    CHECK(C::ValidCatalog({}));
    C::Catalog catalog{Entry(1,C::CompanionKind::Mount),Entry(2,C::CompanionKind::Pet)};
    CHECK(catalog[0].effects.size()==8);CHECK(catalog[1].effects.size()==6);CHECK(C::ValidCatalog(catalog));
    const auto valid=catalog;
    catalog[1].id=1;CHECK(!C::ValidCatalog(catalog)); // IDs share one namespace across species.
    catalog=valid;catalog[0].id=0;CHECK(!C::ValidCatalog(catalog));
    catalog=valid;catalog[0].kind=static_cast<C::CompanionKind>(255);CHECK(!C::ValidCatalog(catalog));
    catalog=valid;catalog[0].effects.push_back(catalog[0].effects.front());CHECK(!C::ValidCatalog(catalog));
    catalog=valid;catalog[0].effects.push_back(catalog[1].effects.front());CHECK(!C::ValidCatalog(catalog));
    catalog=valid;catalog[1].effects[0].skillId=9;CHECK(!C::ValidCatalog(catalog));
    catalog=valid;catalog[1].effects.assign(C::kMaximumEffects+1,Example(C::EffectKind::AutoLoot));CHECK(!C::ValidCatalog(catalog));
    catalog=valid;catalog[0].effects.clear();CHECK(C::ValidCatalog(catalog)); // Cosmetic species need no invented buffs.
    catalog.clear();
    for(std::uint32_t i=1;i<=C::kMaximumCatalogEntries;++i)catalog.push_back({i,C::CompanionKind::Mount,{}});
    CHECK(C::ValidCatalog(catalog));catalog.back().id=1;CHECK(!C::ValidCatalog(catalog));
    catalog.back().id=static_cast<std::uint32_t>(C::kMaximumCatalogEntries);
    catalog.push_back({0xffffffffu,C::CompanionKind::Pet,{}});CHECK(!C::ValidCatalog(catalog));
}
void OwnershipAndClocks()
{
    C::OwnedCompanion owned{0xffffffffffffffffULL,0xffffffffu,C::CompanionKind::Mount,C::Tenure::Permanent,0};
    CHECK(C::ValidOwnership(owned));CHECK(C::IsActive(owned,0));CHECK(C::IsActive(owned,C::kMaximumEpochMs));
    CHECK(!C::IsActive(owned,C::kMaximumEpochMs+1));CHECK(!C::IsActive(owned,0xffffffffffffffffULL));
    auto invalid=owned;invalid.instanceUid=0;CHECK(!C::ValidOwnership(invalid));
    invalid=owned;invalid.catalogId=0;CHECK(!C::ValidOwnership(invalid));
    invalid=owned;invalid.expiresAtMs=1;CHECK(!C::ValidOwnership(invalid));
    for(unsigned raw=0;raw<256;++raw) {
        invalid=owned;invalid.kind=static_cast<C::CompanionKind>(raw);CHECK(C::ValidOwnership(invalid)==(raw==1||raw==2));
        invalid=owned;invalid.tenure=static_cast<C::Tenure>(raw);invalid.expiresAtMs=raw?10:0;
        CHECK(C::ValidOwnership(invalid)==(raw==0||raw==7||raw==30));
    }
    for(const auto tenure:std::array<C::Tenure,2>{{C::Tenure::SevenDays,C::Tenure::ThirtyDays}}) {
        owned.tenure=tenure;owned.expiresAtMs=100;
        CHECK(C::ValidOwnership(owned));CHECK(C::IsActive(owned,99));CHECK(!C::IsActive(owned,100));CHECK(!C::IsActive(owned,101));
        owned.expiresAtMs=0;CHECK(!C::ValidOwnership(owned));
        owned.expiresAtMs=C::kMaximumEpochMs;CHECK(C::ValidOwnership(owned));
        owned.expiresAtMs=C::kMaximumEpochMs+1;CHECK(!C::ValidOwnership(owned));
    }
    owned={12,77,C::CompanionKind::Pet,C::Tenure::Permanent,0};
    auto entry=Entry(77,C::CompanionKind::Pet);CHECK(C::MatchesCatalog(owned,entry));
    entry.id=78;CHECK(!C::MatchesCatalog(owned,entry));entry.id=77;
    entry.kind=C::CompanionKind::Mount;CHECK(!C::MatchesCatalog(owned,entry));
    entry=Entry(77,C::CompanionKind::Pet);entry.effects[0].skillId=1;CHECK(!C::MatchesCatalog(owned,entry));
}
void CheckedRentalArithmetic()
{
    constexpr std::uint64_t sentinel=0xfedcba9876543210ULL;
    for(unsigned raw=0;raw<256;++raw) {
        const auto tenure=static_cast<C::Tenure>(raw);std::uint64_t out=sentinel;
        const bool valid=raw==7||raw==30;CHECK(C::TryCreateRentalExpiry(tenure,0,out)==valid);
        CHECK(out==(valid?std::uint64_t(raw)*C::kDayMs:sentinel));
        out=sentinel;CHECK(!C::TryCreateRentalExpiry(tenure,C::kMaximumEpochMs+1,out));CHECK(out==sentinel);
        out=sentinel;CHECK(!C::TryRenewRentalExpiry(tenure,1,0,out));CHECK(out==sentinel);
    }
    for(const auto tenure:std::array<C::Tenure,2>{{C::Tenure::SevenDays,C::Tenure::ThirtyDays}}) {
        const auto duration=std::uint64_t(tenure)*C::kDayMs;
        std::uint64_t out=sentinel;
        CHECK(C::TryCreateRentalExpiry(tenure,C::kMaximumEpochMs-duration,out));CHECK(out==C::kMaximumEpochMs);
        out=sentinel;CHECK(!C::TryCreateRentalExpiry(tenure,C::kMaximumEpochMs-duration+1,out));CHECK(out==sentinel);
        CHECK(C::TryRenewRentalExpiry(tenure,20,30,out));CHECK(out==30+duration);
        CHECK(C::TryRenewRentalExpiry(tenure,30,20,out));CHECK(out==30+duration);
        CHECK(C::TryRenewRentalExpiry(tenure,30,30,out));CHECK(out==30+duration);
        out=sentinel;CHECK(!C::TryRenewRentalExpiry(tenure,0,C::kMaximumEpochMs+1,out));CHECK(out==sentinel);
        out=sentinel;CHECK(!C::TryRenewRentalExpiry(tenure,C::kMaximumEpochMs+1,1,out));CHECK(out==sentinel);
        out=sentinel;CHECK(!C::TryRenewRentalExpiry(tenure,0,C::kMaximumEpochMs,out));CHECK(out==sentinel);
        // Checked output aliasing: read the old timestamp before committing.
        out=30;CHECK(C::TryRenewRentalExpiry(tenure,20,out,out));CHECK(out==30+duration);
    }
}
}
int main()
{
    EnumerationsAndEffectShapes();CatalogSnapshots();OwnershipAndClocks();CheckedRentalArithmetic();
    std::printf("PASS companion_effects_tests: %u checks\n",checks);
}
