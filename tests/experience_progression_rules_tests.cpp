#include "ExperienceProgressionRules.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <random>

namespace {
namespace xp = ExperienceProgressionRules;
unsigned checks = 0;
void Check(bool condition,int line)
{
    ++checks;
    if (!condition) { std::fprintf(stderr,"FAIL EXP progression line %d\n",line); std::exit(1); }
}
#define CHECK(condition) Check(bool(condition),__LINE__)
void Refused(const xp::Result& result,xp::Status status)
{
    CHECK(!result && result.status == status);
    CHECK(result.newLevel == 0 && result.newExp == 0 && result.levelsGained == 0);
    CHECK(result.intendedAward == 0 && result.appliedAward == 0 && !result.capped);
}
void RefusedRatio(const xp::ProgressRatioResult& result,xp::ProgressRatioStatus status)
{
    CHECK(!result && result.status == status);
    CHECK(result.newLevel == 0 && result.oldExp == 0 && result.newExp == 0);
    CHECK(result.oldThreshold == 0 && result.newThreshold == 0 && result.scaledRemainder == 0 && !result.atFullProgress);
}

void CurveValidationAnd64Storage()
{
    CHECK(xp::ExperienceCap == uint64_t(INT64_MAX));
    CHECK(xp::LegacyExperienceCap == 4294967295ULL);
    const xp::Curve absent;
    CHECK(!absent && absent.Error() == xp::CurveError::Empty && absent.MaxLevel() == 0);
    CHECK(!absent.ThresholdFor(1));
    for (const auto& invalid : {std::vector<int64_t>{0},std::vector<int64_t>{-1},
                                std::vector<int64_t>{10,0,30},std::vector<int64_t>{INT64_MAX,-1}}) {
        const auto curve = xp::Curve::FromThresholds(invalid);
        CHECK(!curve && curve.Error() == xp::CurveError::InvalidThreshold && curve.MaxLevel() == 0);
    }
    CHECK(!xp::Curve::FromThresholds({}));
    CHECK(!xp::Curve::FromUnsignedThresholds({}));
    CHECK(!xp::Curve::FromThresholds(std::vector<int64_t>(65536,1)));
    const auto above = xp::Curve::FromUnsignedThresholds({xp::ExperienceCap + 1});
    CHECK(!above && above.Error() == xp::CurveError::ThresholdAboveStorageCap);
    CHECK(!xp::Curve::FromUnsignedThresholds({UINT64_MAX}));
    const auto wide = xp::Curve::FromThresholds({4294967296LL,10000000000LL,INT64_MAX});
    CHECK(wide && wide.ThresholdFor(1) == 4294967296ULL && wide.ThresholdFor(2) == 10000000000ULL);
    CHECK(wide.ThresholdFor(3) == xp::ExperienceCap && !wide.HasCappedThresholds());
    CHECK(!wide.ThresholdFor(0) && !wide.ThresholdFor(4));
    CHECK(!xp::Curve::FromFunction(0,[](uint16_t) { return std::optional<int64_t>(1); }));
    CHECK(!xp::Curve::FromUnsignedFunction(65536,[](uint16_t) { return std::optional<uint64_t>(1); }));
    CHECK(!xp::Curve::FromFunction(3,{}));
    CHECK(!xp::Curve::FromUnsignedFunction(3,{}));
    const auto missing = xp::Curve::FromFunction(3,[](uint16_t level) -> std::optional<int64_t> {
        return level == 2 ? std::nullopt : std::optional<int64_t>(100);
    });
    CHECK(!missing && missing.Error() == xp::CurveError::MissingThreshold);
    const auto negative = xp::Curve::FromFunction(3,[](uint16_t level) {
        return std::optional<int64_t>(level == 2 ? -3 : 100);
    });
    CHECK(!negative && negative.Error() == xp::CurveError::InvalidThreshold);
    const auto unsignedTooHigh = xp::Curve::FromUnsignedFunction(1,[](uint16_t) {
        return std::optional<uint64_t>(UINT64_MAX);
    });
    CHECK(!unsignedTooHigh && unsignedTooHigh.Error() == xp::CurveError::ThresholdAboveStorageCap);
    std::vector<int64_t> data{100,10,500};
    const auto copied = xp::Curve::FromThresholds(data); data[0] = 999;
    CHECK(copied && copied.ThresholdFor(1) == 100 && copied.ThresholdFor(2) == 10); // No monotonicity demand.
    std::vector<uint16_t> calls;
    uint64_t value = 10000000000ULL;
    const auto materialized = xp::Curve::FromUnsignedFunction(3,[&](uint16_t level) {
        calls.push_back(level); return std::optional<uint64_t>(value + level);
    });
    value = 1;
    CHECK(materialized && calls == std::vector<uint16_t>({1,2,3}));
    CHECK(materialized.ThresholdFor(1) == 10000000001ULL && materialized.ThresholdFor(3) == 10000000003ULL);
}

void BasicNormalizationAndSignedWrappers()
{
    const auto curve = xp::Curve::FromThresholds({10,20,40,100});
    const auto zero = xp::Normalize(curve,1,0,0);
    CHECK(zero && zero.newLevel == 1 && zero.newExp == 0 && zero.appliedAward == 0 && !zero.capped);
    const auto boundary = xp::Normalize(curve,1,9,1);
    CHECK(boundary && boundary.newLevel == 2 && boundary.newExp == 0 && boundary.levelsGained == 1);
    CHECK(boundary.intendedAward == 1 && boundary.appliedAward == 1 && !boundary.capped);
    const auto multiple = xp::Normalize(curve,1,8,42);
    CHECK(multiple && multiple.newLevel == 3 && multiple.newExp == 20 && multiple.levelsGained == 2);
    CHECK(multiple.appliedAward == 42);
    const auto oldRaw = xp::Normalize(curve,1,35,0);
    CHECK(oldRaw && oldRaw.newLevel == 3 && oldRaw.newExp == 5 && oldRaw.appliedAward == 0);
    const auto gentle = xp::Normalize(xp::Curve::FromThresholds({10,5,40,100}),2,8,0);
    CHECK(gentle && gentle.newLevel == 3 && gentle.newExp == 3 && gentle.appliedAward == 0);
    const auto decreasing = xp::Normalize(xp::Curve::FromThresholds({100,10,500}),1,120,0);
    CHECK(decreasing && decreasing.newLevel == 3 && decreasing.newExp == 10);
    Refused(xp::Normalize({},1,0,0),xp::Status::InvalidCurve);
    for (int64_t level : {int64_t(-1),int64_t(0),int64_t(5),INT64_MAX})
        Refused(xp::Normalize(curve,level,0,0),xp::Status::InvalidLevel);
    Refused(xp::Normalize(curve,1,-1,0),xp::Status::InvalidStoredExperience);
    Refused(xp::Normalize(curve,1,0,-1),xp::Status::InvalidAward);
    Refused(xp::NormalizeUnsigned(curve,1,xp::ExperienceCap + 1,0),xp::Status::InvalidStoredExperience);
    Refused(xp::NormalizeUnsigned(curve,1,0,xp::ExperienceCap + 1),xp::Status::InvalidAward);
    Refused(xp::NormalizeUnsigned(curve,UINT64_MAX,0,0),xp::Status::InvalidLevel);
    Refused(xp::Normalize(curve,44,10,0),xp::Status::InvalidLevel); // Never silently downgrade to this smaller table.
}

void WideSumAndTerminalAccounting()
{
    const auto curve = xp::Curve::FromThresholds({10,20,30});
    const auto huge = xp::Normalize(curve,1,7,INT64_MAX);
    CHECK(huge && huge.newLevel == 3 && huge.newExp == xp::ExperienceCap - 23 && huge.levelsGained == 2);
    CHECK(huge.intendedAward == xp::ExperienceCap && huge.appliedAward == xp::ExperienceCap && !huge.capped);
    const auto clipped = xp::Normalize(curve,1,100,INT64_MAX);
    CHECK(clipped && clipped.newExp == xp::ExperienceCap && clipped.appliedAward == xp::ExperienceCap - 70 && clipped.capped);
    const auto twoSignedMax = xp::NormalizeUnsigned(curve,1,xp::ExperienceCap,xp::ExperienceCap);
    CHECK(twoSignedMax && twoSignedMax.newLevel == 3 && twoSignedMax.newExp == xp::ExperienceCap);
    CHECK(twoSignedMax.appliedAward == 30 && twoSignedMax.capped); // Sum=UINT64_MAX-1, not signed64 overflow.
    const auto terminal = xp::NormalizeUnsigned(curve,3,xp::ExperienceCap - 5,10);
    CHECK(terminal && terminal.newExp == xp::ExperienceCap && terminal.appliedAward == 5 && terminal.capped);
    const auto full = xp::NormalizeUnsigned(curve,3,xp::ExperienceCap,xp::ExperienceCap);
    CHECK(full && full.newExp == xp::ExperienceCap && full.appliedAward == 0 && full.capped);
    const auto fullZero = xp::NormalizeUnsigned(curve,3,xp::ExperienceCap,0);
    CHECK(fullZero && fullZero.appliedAward == 0 && !fullZero.capped);
    const auto small = xp::Normalize(curve,3,11,0);
    CHECK(small && small.newExp == 11 && small.levelsGained == 0); // Not forced to a full terminal bar.
    const auto bigThreshold = xp::Curve::FromUnsignedThresholds({xp::ExperienceCap,xp::ExperienceCap});
    const auto exact = xp::NormalizeUnsigned(bigThreshold,1,xp::ExperienceCap - 1,1);
    CHECK(exact && exact.newLevel == 2 && exact.newExp == 0 && exact.appliedAward == 1);
    const auto exactWide = xp::NormalizeUnsigned(bigThreshold,1,xp::ExperienceCap,xp::ExperienceCap);
    CHECK(exactWide && exactWide.newLevel == 2 && exactWide.newExp == xp::ExperienceCap && !exactWide.capped);
    const auto wideRemainder = xp::NormalizeUnsigned(xp::Curve::FromThresholds({1}),1,10000000000ULL,1);
    CHECK(wideRemainder && wideRemainder.newExp == 10000000001ULL && wideRemainder.appliedAward == 1);
}

void LegacyReferenceIsIndependently32Bit()
{
    // Fixed Python Fraction oracle, not iterative flooring of the previous integer.
    const std::array<uint64_t,44> known{
        100,150,225,337,506,759,1139,1708,2562,3844,5766,8649,12974,19461,29192,
        43789,65684,98526,147789,221683,332525,498788,748182,1122274,1683411,
        2525116,3787675,5681512,8522269,12783403,19175105,28762658,43143988,
        64715982,97073973,145610960,218416440,327624661,491436992,737155488,
        1105733232,1658599848,2487899772,3731849658};
    CHECK(!xp::BuildLegacyReferenceCappedCurve(0));
    CHECK(!xp::BuildLegacyReferenceCappedCurve(65536));
    const auto beforeCap = xp::BuildLegacyReferenceCappedCurve(44);
    CHECK(beforeCap && !beforeCap.HasCappedThresholds());
    const auto reference = xp::BuildLegacyReferenceCappedCurve(100);
    CHECK(reference && reference.MaxLevel() == 100 && reference.HasCappedThresholds());
    for (std::size_t level = 1; level <= known.size(); ++level) CHECK(reference.ThresholdFor(level) == known[level - 1]);
    for (std::size_t level = 45; level <= 100; ++level) CHECK(reference.ThresholdFor(level) == xp::LegacyExperienceCap);
    CHECK(reference.ThresholdFor(45) != xp::ExperienceCap);
    const auto regression = xp::Normalize(reference,44,3000000000LL,2000000000LL);
    CHECK(regression && regression.newLevel == 45 && regression.newExp == 1268150342ULL);
    CHECK(regression.appliedAward == 2000000000ULL && !regression.capped);
    const auto atTerminal = xp::Normalize(reference,100,0,INT64_MAX);
    CHECK(atTerminal && atTerminal.newExp == xp::ExperienceCap && atTerminal.appliedAward == xp::ExperienceCap && !atTerminal.capped);
}

void ApprovedCubic1000()
{
    CHECK(xp::ApprovedCubicMaxLevel == 1000);
    CHECK(!xp::BuildCubicThresholdCurve(0) && !xp::BuildCubicThresholdCurve(65536));
    const auto cubic = xp::BuildCubicThresholdCurve(xp::ApprovedCubicMaxLevel);
    CHECK(cubic && cubic.MaxLevel() == 1000 && !cubic.HasCappedThresholds());
    CHECK(cubic.ThresholdFor(1) == 10 && cubic.ThresholdFor(100) == 10000000);
    CHECK(cubic.ThresholdFor(754) == 4286610640ULL);
    CHECK(cubic.ThresholdFor(755) == 4303688750ULL && *cubic.ThresholdFor(755) > xp::LegacyExperienceCap);
    CHECK(cubic.ThresholdFor(1000) == 10000000000ULL);
    uint64_t expected = 10,firstDifference = 70,secondDifference = 120;
    for (std::size_t level = 1; level <= 1000; ++level) {
        CHECK(cubic.ThresholdFor(level) == expected); // Independent finite-difference oracle, no cubes.
        expected += firstDifference; firstDifference += secondDifference; secondDifference += 60;
    }
    // Closed-form sum(10*L^3,L=1..999)=10*(999*1000/2)^2, exceeds uint32.
    constexpr uint64_t allCosts = 2495002500000ULL;
    const auto all = xp::NormalizeUnsigned(cubic,1,0,allCosts);
    CHECK(all && all.newLevel == 1000 && all.newExp == 0 && all.levelsGained == 999);
    CHECK(all.appliedAward == allCosts && !all.capped);
    const auto finalStep = xp::NormalizeUnsigned(cubic,999,*cubic.ThresholdFor(999) - 1,1);
    CHECK(finalStep && finalStep.newLevel == 1000 && finalStep.newExp == 0 && finalStep.appliedAward == 1);
    const auto huge = xp::NormalizeUnsigned(cubic,1,0,xp::ExperienceCap);
    CHECK(huge && huge.newLevel == 1000 && huge.newExp == xp::ExperienceCap - allCosts && !huge.capped);
    CHECK(huge.appliedAward == xp::ExperienceCap);
    const auto terminal = xp::NormalizeUnsigned(cubic,1000,10000000000ULL,1);
    CHECK(terminal && terminal.newExp == 10000000001ULL && terminal.newLevel == 1000 && !terminal.capped);
}

struct Oracle { uint16_t level; uint64_t exp; uint16_t gained; uint64_t applied; bool capped; };
Oracle SmallTableOracle(const std::vector<uint64_t>& table,uint16_t start,uint64_t stored,uint64_t award)
{
    const uint64_t total = stored + award; // Inputs <=INT64_MAX: total<=UINT64_MAX-1.
    uint16_t best = start; uint64_t bestCost = 0;
    for (std::size_t candidate = start; candidate <= table.size(); ++candidate) {
        uint64_t cost = 0;
        for (std::size_t level = start; level < candidate; ++level) cost += table[level - 1];
        if (cost <= total) { best = static_cast<uint16_t>(candidate); bestCost = cost; }
    }
    const uint64_t remainder = total - bestCost;
    const uint64_t finalExp = remainder > xp::ExperienceCap ? xp::ExperienceCap : remainder;
    const uint64_t retained = bestCost + finalExp;
    return {best,finalExp,static_cast<uint16_t>(best - start),retained - stored,retained < total};
}
void TableOracleAndMaximumLength()
{
    std::mt19937_64 rng(0x58505441424c45ULL);
    for (unsigned round = 0; round < 10000; ++round) {
        const std::size_t count = 1 + rng() % 8;
        std::vector<uint64_t> table(count);
        for (auto& threshold : table) threshold = 1 + rng() % 1000;
        const auto level = static_cast<uint16_t>(1 + rng() % count);
        const uint64_t stored = round % 3 == 0 ? rng() % (xp::ExperienceCap + 1) : rng() % 5000;
        const uint64_t award = round % 11 == 0 ? xp::ExperienceCap : rng() % 100000;
        const auto expected = SmallTableOracle(table,level,stored,award);
        const auto result = xp::NormalizeUnsigned(xp::Curve::FromUnsignedThresholds(table),level,stored,award);
        CHECK(result && result.newLevel == expected.level && result.newExp == expected.exp);
        CHECK(result.levelsGained == expected.gained && result.newLevel >= level);
        CHECK(result.intendedAward == award && result.appliedAward == expected.applied && result.capped == expected.capped);
        CHECK(result.appliedAward <= award && result.newExp <= xp::ExperienceCap);
    }
    const auto maximum = xp::Curve::FromFunction(65535,[](uint16_t) { return std::optional<int64_t>(1); });
    const auto all = xp::Normalize(maximum,1,0,65534);
    CHECK(maximum && all && all.newLevel == 65535 && all.newExp == 0 && all.levelsGained == 65534);
    const auto referenceMax = xp::BuildLegacyReferenceCappedCurve(65535);
    CHECK(referenceMax && referenceMax.ThresholdFor(65535) == xp::LegacyExperienceCap);
    const auto cubicMax = xp::BuildCubicThresholdCurve(65535);
    CHECK(cubicMax && !cubicMax.HasCappedThresholds() && *cubicMax.ThresholdFor(65535) > xp::LegacyExperienceCap);
}

void KeepLevelRatioAndWideProduct()
{
    const auto oldCurve = xp::Curve::FromThresholds({100,100});
    const auto newCurve = xp::Curve::FromThresholds({10,20});
    const auto zero = xp::KeepLevelProgressRatio(oldCurve,newCurve,1,0);
    const auto half = xp::KeepLevelProgressRatio(oldCurve,newCurve,1,50);
    const auto full = xp::KeepLevelProgressRatio(oldCurve,newCurve,1,100);
    CHECK(zero && zero.newExp == 0 && !zero.atFullProgress && zero.scaledRemainder == 0);
    CHECK(half && half.newLevel == 1 && half.newExp == 5 && !half.atFullProgress && half.oldThreshold == 100);
    CHECK(full && full.newLevel == 1 && full.newExp == 10 && full.atFullProgress && full.scaledRemainder == 0);
    const auto wouldAdvance = xp::Normalize(newCurve,full.newLevel,int64_t(full.newExp),0);
    CHECK(wouldAdvance && wouldAdvance.newLevel == 2 && full.newLevel == 1); // Migration never calls Normalize.
    const auto legacy = xp::BuildLegacyReferenceCappedCurve(100);
    const auto cubic = xp::BuildCubicThresholdCurve(1000);
    const auto oldTerminal = xp::KeepLevelProgressRatioUnsigned(legacy,cubic,100,xp::LegacyExperienceCap);
    CHECK(oldTerminal && oldTerminal.newLevel == 100 && oldTerminal.newExp == 10000000ULL && oldTerminal.atFullProgress);
    const auto oldFortyFive = xp::KeepLevelProgressRatioUnsigned(legacy,cubic,45,xp::LegacyExperienceCap);
    CHECK(oldFortyFive && oldFortyFive.newLevel == 45 && oldFortyFive.newExp == 911250 && oldFortyFive.atFullProgress);
    const auto biggest = xp::Curve::FromUnsignedThresholds({xp::ExperienceCap});
    const auto huge = xp::KeepLevelProgressRatioUnsigned(biggest,biggest,1,xp::ExperienceCap);
    CHECK(huge && huge.newLevel == 1 && huge.newExp == xp::ExperienceCap && huge.atFullProgress && huge.scaledRemainder == 0);
    // Conceptual numerator here is INT64_MAX^2, much larger than UINT64_MAX.
    const auto almost = xp::KeepLevelProgressRatioUnsigned(biggest,biggest,1,xp::ExperienceCap - 1);
    CHECK(almost && almost.newExp == xp::ExperienceCap - 1 && almost.scaledRemainder == 0 && !almost.atFullProgress);
    const auto slightlySmaller = xp::Curve::FromUnsignedThresholds({xp::ExperienceCap - 1});
    const auto nonzeroRemainder = xp::KeepLevelProgressRatioUnsigned(biggest,slightlySmaller,1,xp::ExperienceCap - 1);
    CHECK(nonzeroRemainder && nonzeroRemainder.newExp == xp::ExperienceCap - 2 && nonzeroRemainder.scaledRemainder == 1);
}

void MigrationFractionFixturesAndRefusals()
{
    struct Fixture { uint64_t oldThreshold,newThreshold,oldExp,expected,remainder; };
    // Independent Python bigint/Fraction fixtures, including products >UINT64.
    const Fixture fixtures[] = {
        {4294967295ULL,10000000000ULL,2147483647ULL,4999999998ULL,3589934590ULL},
        {9223372036854775807ULL,9223372036854775807ULL,9223372036854775806ULL,9223372036854775806ULL,0},
        {9223372036854775807ULL,9223372036854775806ULL,9223372036854775806ULL,9223372036854775805ULL,1},
        {3,10,1,3,1},
        {100,101,50,50,50}
    };
    for (const auto& fixture : fixtures) {
        const auto result = xp::KeepLevelProgressRatioUnsigned(xp::Curve::FromUnsignedThresholds({fixture.oldThreshold}),
            xp::Curve::FromUnsignedThresholds({fixture.newThreshold}),1,fixture.oldExp);
        CHECK(result && result.newLevel == 1 && result.newExp == fixture.expected && result.scaledRemainder == fixture.remainder);
        CHECK(result.oldExp == fixture.oldExp && result.oldThreshold == fixture.oldThreshold && result.newThreshold == fixture.newThreshold);
    }
    const auto oldCurve = xp::Curve::FromThresholds({100,100});
    const auto newCurve = xp::Curve::FromThresholds({10,20});
    RefusedRatio(xp::KeepLevelProgressRatio({},newCurve,1,0),xp::ProgressRatioStatus::InvalidOldCurve);
    RefusedRatio(xp::KeepLevelProgressRatio(oldCurve,{},1,0),xp::ProgressRatioStatus::InvalidNewCurve);
    RefusedRatio(xp::KeepLevelProgressRatio(oldCurve,newCurve,0,0),xp::ProgressRatioStatus::InvalidLevel);
    RefusedRatio(xp::KeepLevelProgressRatio(oldCurve,newCurve,1,-1),xp::ProgressRatioStatus::InvalidStoredExperience);
    RefusedRatio(xp::KeepLevelProgressRatioUnsigned(oldCurve,newCurve,1,xp::ExperienceCap + 1),xp::ProgressRatioStatus::InvalidStoredExperience);
    RefusedRatio(xp::KeepLevelProgressRatioUnsigned(oldCurve,newCurve,1,101),xp::ProgressRatioStatus::InvalidLegacyProgress);
    RefusedRatio(xp::KeepLevelProgressRatioUnsigned(oldCurve,xp::Curve::FromThresholds({10}),2,0),xp::ProgressRatioStatus::InvalidLevel);
    const auto legacy = xp::BuildLegacyReferenceCappedCurve(100);
    const auto cubic = xp::BuildCubicThresholdCurve(1000);
    RefusedRatio(xp::KeepLevelProgressRatio(legacy,cubic,44,4000000000LL),xp::ProgressRatioStatus::InvalidLegacyProgress);
    RefusedRatio(xp::KeepLevelProgressRatio(legacy,cubic,101,0),xp::ProgressRatioStatus::InvalidLevel);
    RefusedRatio(xp::KeepLevelProgressRatio(cubic,legacy,1000,0),xp::ProgressRatioStatus::InvalidLevel);
}
}
int main()
{
    CurveValidationAnd64Storage(); BasicNormalizationAndSignedWrappers(); WideSumAndTerminalAccounting();
    LegacyReferenceIsIndependently32Bit(); ApprovedCubic1000(); TableOracleAndMaximumLength();
    KeepLevelRatioAndWideProduct(); MigrationFractionFixturesAndRefusals();
    std::printf("PASS EXP progression rules %u checks\n",checks);
    return 0;
}
