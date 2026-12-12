#include "LevelDifferenceExpRules.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>

namespace xp = LevelDifferenceExpRules;
namespace {
int checks = 0, failures = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %d: %s\n",__LINE__,#x); } } while (false)
constexpr auto literal = xp::MinimumPolicy::LiteralFarLowerOnly;
constexpr auto minOne = xp::MinimumPolicy::MinOneForAllPositive;
struct Tier { int32_t low,high; uint32_t percent; bool forced; };
// Independent interval fixture, including every signed tier boundary.
constexpr std::array<Tier,17> tiers{{
    {-65534,-15,0,true}, {-14,-14,10,false}, {-13,-13,20,false},
    {-12,-12,30,false}, {-11,-11,40,false}, {-10,-10,50,false},
    {-9,-9,60,false}, {-8,-8,70,false}, {-7,-7,80,false}, {-6,-6,90,false},
    {-5,0,100,false}, {1,9,105,false}, {10,19,110,false}, {20,29,120,false},
    {30,39,130,false}, {40,49,140,false}, {50,65534,150,false}
}};
Tier OracleTier(int32_t d)
{
    for (const auto& tier : tiers) if (d >= tier.low && d <= tier.high) return tier;
    ++failures;
    return {};
}
xp::Rate AtDifference(int32_t d)
{
    return d >= 0 ? xp::Resolve(1 + int64_t(d),1) : xp::Resolve(1,1 - int64_t(d));
}
void TierBoundaries()
{
    for (const auto& tier : tiers) {
        for (int32_t d : {tier.low,tier.high}) {
            const auto rate = AtDifference(d);
            CHECK(rate);
            CHECK(rate.difference == d);
            CHECK(rate.percent == tier.percent && rate.forcedOne == tier.forced);
        }
    }
    // Exhaust the complete uint16-level difference domain, independently of a
    // live character cap, and confirm a translation leaves its rate unchanged.
    for (int32_t d = -65534; d <= 65534; ++d) {
        const auto rate = AtDifference(d);
        const auto expected = OracleTier(d);
        CHECK(rate && rate.difference == d && rate.percent == expected.percent && rate.forcedOne == expected.forced);
    }
    CHECK(xp::Resolve(360,360).percent == 100);
    CHECK(xp::Resolve(123,100).percent == xp::Resolve(23 + 1,1).percent);
}
void CompositionOracle()
{
    constexpr std::array<int64_t,11> bases{{0,1,2,9,10,19,20,21,99,100,999999}};
    for (int32_t d = -75; d <= 75; ++d) {
        const auto tier = OracleTier(d);
        const int64_t monster = d >= 0 ? 1 + int64_t(d) : 1;
        const int64_t recipient = d >= 0 ? 1 : 1 - int64_t(d);
        for (std::size_t n = 1; n <= 7; ++n) {
            const uint64_t bps = 10000 - uint64_t(n - 1) * 500;
            for (const auto base : bases) for (const auto policy : {literal,minOne}) {
                // Bounded direct multiplication is an independent oracle:
                // unlike production quotient/remainder, this product fits.
                uint64_t expected = tier.forced ? (base > 0 ? 1u : 0u)
                    : uint64_t(base) * bps * tier.percent / 1000000;
                if (base > 0 && policy == minOne && expected == 0) expected = 1;
                const auto got = xp::Compose(base,n,monster,recipient,policy);
                CHECK(got && got.experience == static_cast<int64_t>(expected));
                CHECK(got.partyBasisPoints == bps && got.rate.difference == d);
            }
        }
    }
}
void RoundingAndRecipients()
{
    // 21 *95% *105% =>20.9475=>20; flooring the party share first yields19.
    CHECK(xp::Compose(21,2,11,10,literal).experience == 20);
    CHECK((21 * 9500 / 10000) * 105 / 100 == 19);
    CHECK(xp::Compose(10,7,1,15,literal).experience == 0);
    CHECK(xp::Compose(10,7,1,15,minOne).experience == 1);
    CHECK(xp::Compose(10,7,1,16,literal).experience == 1);
    CHECK(xp::Compose(10,7,1,16,minOne).experience == 1);
    CHECK(xp::Compose(1,7,10,10,literal).experience == 0);
    CHECK(xp::Compose(1,7,10,10,minOne).experience == 1);
    constexpr std::array<int64_t,7> ownLevels{{80,79,70,86,94,95,96}};
    constexpr std::array<int64_t,7> expected{{70,73,77,63,7,1,1}};
    for (std::size_t i = 0; i < ownLevels.size(); ++i)
        CHECK(xp::Compose(100,7,80,ownLevels[i],literal).experience == expected[i]);
    for (std::size_t n = 1; n <= 7; ++n) for (auto policy : {literal,minOne}) {
        CHECK(xp::Compose(0,n,1,65535,policy).experience == 0);
        CHECK(xp::Compose(0,n,65535,1,policy).experience == 0);
    }
}
void InvalidInputsAndWideArithmetic()
{
    const int64_t max = (std::numeric_limits<int64_t>::max)();
    const int64_t min = (std::numeric_limits<int64_t>::min)();
    for (int64_t bad : {min,int64_t(-1),int64_t(0),int64_t(65536),max}) {
        CHECK(!xp::Resolve(bad,1) && xp::Resolve(bad,1).status == xp::Status::InvalidLevel);
        CHECK(!xp::Resolve(1,bad));
        CHECK(xp::Compose(0,1,bad,1,literal).status == xp::Status::InvalidLevel);
        CHECK(xp::Compose(100,1,1,bad,minOne).status == xp::Status::InvalidLevel);
    }
    for (auto policy : {literal,minOne}) {
        CHECK(xp::Compose(-1,1,1,1,policy).status == xp::Status::InvalidBaseExperience);
        CHECK(xp::Compose(min,1,1,1,policy).status == xp::Status::InvalidBaseExperience);
        CHECK(xp::Compose(0,0,1,1,policy).status == xp::Status::InvalidEligibleCount);
        CHECK(xp::Compose(100,8,1,1,policy).status == xp::Status::InvalidEligibleCount);
        CHECK(xp::Compose(100,(std::numeric_limits<std::size_t>::max)(),1,1,policy).status == xp::Status::InvalidEligibleCount);
    }
    const auto unknown = static_cast<xp::MinimumPolicy>(99);
    CHECK(xp::Compose(0,1,1,1,unknown).status == xp::Status::InvalidMinimumPolicy);
    CHECK(xp::Compose(10,1,1,16,unknown).status == xp::Status::InvalidMinimumPolicy);
    CHECK(xp::Compose(max,1,1,1,literal).experience == max);
    CHECK(xp::Compose(max,1,1,16,literal).experience == 1);
    // Fixtures independently calculated with Python integer fractions.
    CHECK(xp::Compose(max,7,41,1,literal).experience == INT64_C(9038904596117680290));
    CHECK(xp::Compose(max,2,2,1,literal).experience == INT64_C(9200313606762638867));
    CHECK(xp::Compose(max,7,1,15,literal).experience == INT64_C(645636042579834306));
    CHECK(xp::Compose(max,7,51,1,literal).status == xp::Status::Overflow);
    CHECK(xp::Compose(max,1,2,1,minOne).status == xp::Status::Overflow);
    constexpr int64_t lastSafe = INT64_C(6148914691236517205);
    const auto edge = xp::Compose(lastSafe,1,51,1,literal);
    CHECK(edge && edge.experience == max);
    const auto refused = xp::Compose(lastSafe + 1,1,51,1,literal);
    CHECK(!refused && refused.status == xp::Status::Overflow && refused.experience == 0);
}

void ApprovedMinimum()
{
    static_assert(xp::kApprovedMinimumPolicy == minOne,"live policy must retain the approved positive-base minimum");
    // The same kill's recipients use their OWN levels; every positive-base
    // eligible award survives party/level rounding, including the d=-14 seam.
    constexpr std::array<int64_t,7> levels{{80,79,70,86,94,95,96}};
    constexpr std::array<int64_t,7> expected{{7,7,7,6,1,1,1}};
    for (std::size_t i = 0; i < levels.size(); ++i) {
        const auto one = xp::ComposeApproved(1,7,80,levels[i]);
        CHECK(one && one.experience == 1);
        const auto ten = xp::ComposeApproved(10,7,80,levels[i]);
        CHECK(ten && ten.experience == expected[i]);
    }
    // Cover every level-rate band and party population through the approved
    // wrapper, not merely the still-available explicitly chosen policy API.
    for (int32_t d = -75; d <= 75; ++d) {
        const int64_t monster = d >= 0 ? 1 + int64_t(d) : 1;
        const int64_t recipient = d >= 0 ? 1 : 1 - int64_t(d);
        for (std::size_t n = 1; n <= 7; ++n) {
            const auto positive = xp::ComposeApproved(1,n,monster,recipient);
            CHECK(positive && positive.experience >= 1);
            const auto noReward = xp::ComposeApproved(0,n,monster,recipient);
            CHECK(noReward && noReward.experience == 0);
        }
    }
    CHECK(xp::ComposeApproved(10,7,1,15).experience == 1);
    CHECK(xp::Compose(10,7,1,15,literal).experience == 0); // reference is not the live default
    CHECK(xp::ComposeApproved(-1,1,1,1).status == xp::Status::InvalidBaseExperience);
    CHECK(xp::ComposeApproved(1,0,1,1).status == xp::Status::InvalidEligibleCount);
    CHECK(xp::ComposeApproved(1,1,0,1).status == xp::Status::InvalidLevel);
    CHECK(xp::ComposeApproved((std::numeric_limits<int64_t>::max)(),1,2,1).status == xp::Status::Overflow);
}
} // namespace

int main()
{
    TierBoundaries();
    CompositionOracle();
    RoundingAndRecipients();
    InvalidInputsAndWideArithmetic();
    ApprovedMinimum();
    std::printf("%s level difference EXP rules: %d checks, %d failures\n",failures ? "FAIL" : "PASS",checks,failures);
    return failures == 0 ? 0 : 1;
}
