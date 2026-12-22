#include "MonsterCatalogRules.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {
using namespace MonsterCatalogRules;
unsigned checks = 0;
void Check(bool condition,int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr,"FAIL monster catalog line %d\n",line); std::exit(1); }
}
#define CHECK(condition) Check(bool(condition),__LINE__)
struct Fixture {
    std::vector<Entry> entries;
    std::vector<MapConfig> maps;
    ExpectedNormalCounts counts{};
    Fixture()
    {
        counts.fill(10); // test-only layout, not a production default
        uint16_t id = 300; // exercise real uint16 type IDs, no u8 narrowing
        for (uint16_t map = 1; map <= MapCount; ++map) {
            MapConfig config; config.mapId = map; config.bossPlacement = BossPlacement::Deep;
            for (uint16_t i = 0; i < 10; ++i) {
                const auto level = static_cast<uint16_t>((map-1)*20+1+i*2);
                entries.push_back({id,Category::Normal,map,level,1.25,"測試","test-only","fixture"});
                config.normalTypes.push_back(id++);
            }
            config.bossType = id;
            entries.push_back({id++,Category::Boss,map,static_cast<uint16_t>(map*20+20),2.5,"測試王","test-boss","fixture-boss"});
            maps.push_back(config);
        }
    }
    Result ValidateAll() const { return Validate(entries,maps,counts); }
};
void CompleteAndBands()
{
    Fixture f;
    CHECK(f.entries.size() == 275 && f.ValidateAll());
    CHECK(f.entries.front().typeId > 255 && f.entries.back().level == 520);
    for (std::size_t m = 0; m < MapCount; ++m) {
        const auto index = m*11;
        f.entries[index].level = static_cast<uint16_t>(m*20+1);
        CHECK(f.ValidateAll());
        f.entries[index].level = static_cast<uint16_t>((m+1)*20);
        CHECK(f.ValidateAll());
        f.entries[index].level = static_cast<uint16_t>(m*20);
        CHECK(f.ValidateAll().error == Error::InvalidLevel);
        f.entries[index].level = static_cast<uint16_t>((m+1)*20+1);
        CHECK(f.ValidateAll().error == Error::InvalidLevel);
        f.entries[index].level = static_cast<uint16_t>(m*20+1);
        const auto boss = index+10;
        --f.entries[boss].level;
        CHECK(f.ValidateAll().error == Error::InvalidLevel);
        ++f.entries[boss].level;
    }
    f.entries.back().level = 1000;
    CHECK(f.ValidateAll().error == Error::InvalidLevel); // future special boss disabled
    f.entries.back().level = 520;
    std::reverse(f.entries.begin(),f.entries.end());
    std::reverse(f.maps.begin(),f.maps.end());
    CHECK(f.ValidateAll()); // no ordering dependency
}
void InvalidCandidates()
{
    const auto expect = [](Error error,const auto& mutate) { Fixture f; mutate(f); CHECK(f.ValidateAll().error == error); };
    expect(Error::WrongMapCount,[](auto& f) { f.maps.pop_back(); });
    expect(Error::WrongMapCount,[](auto& f) { f.maps.push_back(f.maps[0]); });
    expect(Error::InvalidMap,[](auto& f) { f.maps[0].mapId = 0; });
    expect(Error::InvalidMap,[](auto& f) { f.maps[0].mapId = 26; });
    expect(Error::DuplicateMap,[](auto& f) { f.maps[1].mapId = 1; });
    expect(Error::InvalidExpectedCount,[](auto& f) { f.counts[0] = 0; });
    expect(Error::InvalidExpectedCount,[](auto& f) { f.counts[0] = (std::numeric_limits<std::size_t>::max)(); });
    expect(Error::WrongNormalCount,[](auto& f) { f.counts[0] = 9; });
    expect(Error::WrongNormalCount,[](auto& f) { f.maps[0].normalTypes.pop_back(); });
    expect(Error::MissingBoss,[](auto& f) { f.maps[0].bossType.reset(); });
    expect(Error::InvalidBossPlacement,[](auto& f) { f.maps[0].bossPlacement = BossPlacement::Unspecified; });
    expect(Error::InvalidBossPlacement,[](auto& f) { f.maps[0].bossPlacement = static_cast<BossPlacement>(255); });
    expect(Error::DuplicateType,[](auto& f) { f.entries[1].typeId = f.entries[0].typeId; });
    expect(Error::InvalidMap,[](auto& f) { f.entries[0].owningMapId = 0; });
    expect(Error::InvalidMap,[](auto& f) { f.entries[0].owningMapId = 26; });
    expect(Error::InvalidCategory,[](auto& f) { f.entries[0].category = Category::Unspecified; });
    expect(Error::InvalidCategory,[](auto& f) { f.entries[0].category = static_cast<Category>(255); });
    expect(Error::MissingReference,[](auto& f) { f.maps[0].normalTypes[0] = 65535; });
    expect(Error::MissingReference,[](auto& f) { f.maps[0].bossType = static_cast<uint16_t>(65535); });
    expect(Error::WrongOwner,[](auto& f) { f.maps[0].normalTypes[0] = f.maps[1].normalTypes[0]; });
    expect(Error::WrongCategory,[](auto& f) { f.maps[0].normalTypes[0] = *f.maps[0].bossType; });
    expect(Error::WrongCategory,[](auto& f) { f.maps[0].bossType = f.maps[0].normalTypes[0]; });
    expect(Error::DuplicateReference,[](auto& f) { f.maps[0].normalTypes[1] = f.maps[0].normalTypes[0]; });
    expect(Error::MissingReference,[](auto& f) { f.entries.erase(f.entries.begin()); });
    expect(Error::UnreferencedEntry,[](auto& f) { auto extra=f.entries[0]; extra.typeId=65000; f.entries.push_back(extra); });
    for (uint16_t id = 0; id <= 6; ++id) {
        expect(Error::InvalidType,[id](auto& f) { f.entries[0].typeId=id; });
        expect(Error::InvalidType,[id](auto& f) { f.maps[0].normalTypes[0]=id; });
    }
    for (const double body : {0.0,-1.0,(std::numeric_limits<double>::infinity)(),
                             -(std::numeric_limits<double>::infinity)(),(std::numeric_limits<double>::quiet_NaN)()})
        expect(Error::InvalidBodyLength,[body](auto& f) { f.entries[0].bodyLength=body; });
    expect(Error::MissingText,[](auto& f) { f.entries[0].nameZh.clear(); });
    expect(Error::MissingText,[](auto& f) { f.entries[0].nameEn=" \t\n"; });
    expect(Error::MissingText,[](auto& f) { f.entries[0].renderKey.clear(); });
}
void CountsAndBounds()
{
    Fixture f;
    // Explicit alternate approximately-ten layout, never forced to ten.
    auto moved=f.entries[9]; moved.owningMapId=2; moved.level=21;
    f.entries[9]=moved;
    f.maps[1].normalTypes.push_back(f.maps[0].normalTypes.back());
    f.maps[0].normalTypes.pop_back();
    f.counts[0]=9; f.counts[1]=11;
    CHECK(f.ValidateAll());
    // Exactly the engineering bound can be validated, without claiming this
    // extreme test-only population is approved gameplay content.
    uint16_t id=1000;
    while (f.entries.size() < MaxCatalogEntries) {
        f.entries.push_back({id,Category::Normal,1,1,1,"測試","bound-test","fixture"});
        f.maps[0].normalTypes.push_back(id++); ++f.counts[0];
    }
    CHECK(f.ValidateAll());
    f.entries.push_back({65000,Category::Normal,1,1,1,"測試","too-many","fixture"});
    CHECK(f.ValidateAll().error == Error::TooManyEntries);
    f.entries.pop_back(); ++f.counts[0];
    CHECK(f.ValidateAll().error == Error::InvalidExpectedCount);
    Fixture maximumId;
    maximumId.entries[0].typeId=65535; maximumId.maps[0].normalTypes[0]=65535;
    CHECK(maximumId.ValidateAll());
}
void LegacyBridge()
{
    Fixture f;
    std::vector<LegacyPresentation> legacy;
    for (uint16_t id=0; id<LegacyTypeCount; ++id) legacy.push_back({id,1,"舊測試","legacy-test","legacy-fixture"});
    CHECK(Validate(f.entries,f.maps,f.counts,legacy));
    CHECK(ValidateLegacy({}));
    auto bad=legacy; bad.push_back(legacy[0]);
    CHECK(ValidateLegacy(bad).error == Error::TooManyLegacyEntries);
    bad=legacy; bad[1].typeId=0;
    CHECK(ValidateLegacy(bad).error == Error::DuplicateType);
    bad=legacy; bad[0].typeId=7;
    CHECK(ValidateLegacy(bad).error == Error::InvalidType);
    bad=legacy; bad[0].bodyLength=(std::numeric_limits<double>::quiet_NaN)();
    CHECK(ValidateLegacy(bad).error == Error::InvalidBodyLength);
    bad=legacy; bad[0].nameEn.clear();
    CHECK(Validate(f.entries,f.maps,f.counts,bad).error == Error::MissingText);
    CHECK(f.ValidateAll()); // rejected candidates never mutate input/accepted fixture
}
} // namespace
int main()
{
    CompleteAndBands(); InvalidCandidates(); CountsAndBounds(); LegacyBridge();
    std::printf("PASS monster catalog rules: %u checks\n",checks);
}
