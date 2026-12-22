#include "PartyExperienceRules.h"

#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <random>

namespace {
namespace exp = PartyExperienceRules;
unsigned checks = 0;
void Check(bool ok,int line)
{
    ++checks;
    if (!ok) { std::fprintf(stderr,"FAIL party experience line %d\n",line); std::exit(1); }
}
#define CHECK(value) Check(bool(value),__LINE__)

void EmptyOnError(const exp::Plan& plan,exp::Status expected)
{
    CHECK(!plan && plan.status == expected && plan.memberCount == 0 && plan.perMemberBasisPoints == 0 &&
          plan.perMemberExperience == 0);
    for (const auto& share : plan.shares) CHECK(share.characterId == 0 && share.experience == 0);
}

void KillTimeEligibility()
{
    CHECK(WorldViewRules::kMinimapRadiusTiles == 18.0);
    const exp::KillSnapshot kill{4,10,20};
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const std::vector<exp::MemberSnapshot> roster{
        {90,4,true,true,28,20}, // Exactly on the actual 18-tile minimap circle.
        {10,4,true,true,10,20},
        {50,4,true,false,10,20},
        {70,4,false,true,10,20},
        {30,5,true,true,10,20},
        {20,4,true,true,std::nextafter(28.0,29.0),20},
        {40,4,true,true,nan,20}};
    const auto eligible = exp::FilterEligible(kill,roster);
    CHECK(eligible && eligible.memberCount == 2 && eligible.ids[0] == 10 && eligible.ids[1] == 90);
    CHECK(exp::FilterEligible(kill,{}).status == exp::Status::Ok);
    CHECK(exp::FilterEligible({0,10,20},roster).status == exp::Status::InvalidKillGeometry);
    CHECK(exp::FilterEligible({4,nan,20},roster).status == exp::Status::InvalidKillGeometry);
    CHECK(exp::FilterEligible({4,10,inf},roster).status == exp::Status::InvalidKillGeometry);
    auto duplicate = roster; duplicate[2].characterId = 10;
    const auto bad = exp::FilterEligible(kill,duplicate);
    CHECK(!bad && bad.status == exp::Status::InvalidRoster && bad.memberCount == 0);
    for (int64_t id : bad.ids) CHECK(id == 0);
    auto invalidId = roster; invalidId[0].characterId = 0;
    CHECK(exp::FilterEligible(kill,invalidId).status == exp::Status::InvalidCharacterId);
    auto oversized = roster; oversized.push_back({100,4,true,true,10,20});
    CHECK(exp::FilterEligible(kill,oversized).status == exp::Status::TooManyMembers);
    const double max = (std::numeric_limits<double>::max)();
    CHECK(exp::FilterEligible({1,0,0},{{1,1,true,true,max / 2,max / 2}}).memberCount == 0);
    CHECK(exp::FilterEligible({1,-max,0},{{1,1,true,true,max,0}}).memberCount == 0);
    CHECK(exp::FilterEligible({1,0,0},{{1,1,true,true,inf,0}}).memberCount == 0);
    const double tiny = std::numeric_limits<double>::denorm_min();
    CHECK(exp::FilterEligible({1,0,0},{{1,1,true,true,tiny,tiny}}).memberCount == 1);
    CHECK(exp::FilterEligible({1,0,0},{{1,1,true,true,-18,0}}).memberCount == 1);
    CHECK(exp::FilterEligible({1,0,0},{{1,1,true,true,18,1}}).memberCount == 0);

    // Seven roster entries but TWO qualified recipients: user-approved N is 2,
    // giving each 95 EXP, not the seven-member rate and not half a total pool.
    const std::vector<int64_t> ids(eligible.ids.begin(),eligible.ids.begin() + eligible.memberCount);
    const auto paid = exp::Calculate(100,ids);
    CHECK(paid && paid.memberCount == 2 && paid.perMemberBasisPoints == 9500);
    CHECK(paid.shares[0].experience == 95 && paid.shares[1].experience == 95);
    auto oneEligible = roster; oneEligible[0].online = false;
    const auto soloEligible = exp::FilterEligible(kill,oneEligible);
    CHECK(soloEligible && soloEligible.memberCount == 1);
    const auto soloPaid = exp::Calculate(100,{soloEligible.ids[0]});
    CHECK(soloPaid && soloPaid.memberCount == 1 && soloPaid.perMemberBasisPoints == 10000 &&
          soloPaid.perMemberExperience == 100);
}

void EligibilitySquaredDistanceOracle()
{
    std::mt19937_64 rng(0x454c494749424c45ULL);
    const exp::KillSnapshot kill{3,100,-100};
    for (unsigned round = 0; round < 1000; ++round) {
        std::vector<exp::MemberSnapshot> roster;
        std::vector<int64_t> expected;
        for (int64_t i = 7; i > 0; --i) {
            const int dx = int(rng() % 51) - 25,dy = int(rng() % 51) - 25;
            const bool online = rng() % 2 != 0,alive = rng() % 2 != 0;
            const uint32_t map = rng() % 2 == 0 ? 3 : 4;
            roster.push_back({i,map,online,alive,kill.x + dx,kill.y + dy});
            // Exact integer squared-distance oracle, independent of the
            // production scaled-hypot calculation.
            if (online && alive && map == 3 && dx * dx + dy * dy <= 18 * 18) expected.push_back(i);
        }
        std::sort(expected.begin(),expected.end());
        const auto actual = exp::FilterEligible(kill,roster);
        CHECK(actual && actual.memberCount == expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) CHECK(actual.ids[i] == expected[i]);
    }
}

void ApprovedRatesEveryEligiblePopulation()
{
    const std::array<uint32_t,7> rates{10000,9500,9000,8500,8000,7500,7000};
    exp::Config defaults;
    CHECK(!exp::ApprovedPerMemberRate(0) && !exp::ApprovedPerMemberRate(8));
    CHECK(!defaults.PerMemberBasisPoints(0) && !defaults.PerMemberBasisPoints(8));
    CHECK(!defaults.SetPerMemberBasisPoints(0,0));
    CHECK(!defaults.SetPerMemberBasisPoints(1,0)); // Solo is unconditionally 100%.
    CHECK(!defaults.SetPerMemberBasisPoints(8,0));
    for (std::size_t members = 1; members <= 7; ++members) {
        CHECK(exp::ApprovedPerMemberRate(members) == rates[members - 1]);
        CHECK(defaults.PerMemberBasisPoints(members) == rates[members - 1]);
        std::vector<int64_t> ids(members); std::iota(ids.begin(),ids.end(),101);
        for (const int64_t base : {int64_t(0),int64_t(1),int64_t(3),int64_t(8),int64_t(100),int64_t(101)}) {
            const auto plan = exp::Calculate(base,ids);
            const int64_t expected = base * rates[members - 1] / 10000;
            CHECK(plan && plan.memberCount == members && plan.perMemberBasisPoints == rates[members - 1]);
            CHECK(plan.perMemberExperience == expected);
            for (std::size_t i = 0; i < members; ++i)
                CHECK(plan.shares[i].characterId == ids[i] && plan.shares[i].experience == expected);
        }
    }
    const auto three = exp::Calculate(8,{90,10,50});
    CHECK(three && three.perMemberExperience == 7);
    for (std::size_t i = 0; i < 3; ++i) CHECK(three.shares[i].experience == 7);
    const auto tiny = exp::Calculate(1,{90,10,50});
    CHECK(tiny && tiny.perMemberExperience == 0);
    for (std::size_t i = 0; i < 3; ++i) CHECK(tiny.shares[i].experience == 0); // No remainder/forced minimum.
}

void PerMemberOverrideAndOrder()
{
    // Explicit synthetic per-person rates, not replacements for approved policy.
    exp::Config custom;
    CHECK(custom.SetPerMemberBasisPoints(2,15000));
    const auto each150 = exp::Calculate(100,{20,10},custom);
    CHECK(each150 && each150.perMemberExperience == 150);
    CHECK(each150.shares[0].experience == 150 && each150.shares[1].experience == 150);
    CHECK(exp::Calculate(100,{20,10}).perMemberExperience == 95); // Formal default unaffected.
    CHECK(custom.SetPerMemberBasisPoints(2,3333));
    const auto fractional = exp::Calculate(101,{20,10},custom);
    CHECK(fractional && fractional.perMemberExperience == 33);
    CHECK(fractional.shares[0].experience == 33 && fractional.shares[1].experience == 33);
    CHECK(custom.SetPerMemberBasisPoints(2,0));
    const auto disabled = exp::Calculate(100,{20,10},custom);
    CHECK(disabled && disabled.perMemberExperience == 0 && disabled.memberCount == 2);

    std::vector<int64_t> order{10,50,90};
    do {
        const auto plan = exp::Calculate(8,order);
        CHECK(plan && plan.memberCount == 3 && plan.perMemberExperience == 7);
        for (std::size_t i = 0; i < 3; ++i)
            CHECK(plan.shares[i].characterId == int64_t(10 + i * 40) && plan.shares[i].experience == 7);
    } while (std::next_permutation(order.begin(),order.end()));
}

void InvalidInputsAndOverflow()
{
    EmptyOnError(exp::Calculate(-1,{1}),exp::Status::InvalidBaseExperience);
    EmptyOnError(exp::Calculate(1,{}),exp::Status::NoEligibleCharacters);
    EmptyOnError(exp::Calculate(1,{1,0}),exp::Status::InvalidCharacterId);
    EmptyOnError(exp::Calculate(1,{1,-5}),exp::Status::InvalidCharacterId);
    EmptyOnError(exp::Calculate(8,{90,10,50,10,90}),exp::Status::InvalidRoster);
    EmptyOnError(exp::Calculate(1,{8,7,6,5,4,3,2,1}),exp::Status::TooManyMembers);
    std::vector<int64_t> repeated(100,42);
    EmptyOnError(exp::Calculate(9,repeated),exp::Status::TooManyMembers);
    constexpr int64_t max = (std::numeric_limits<int64_t>::max)();
    // Decimal reference values for floor(INT64_MAX * approvedRate / 10000).
    const std::array<int64_t,7> expected{9223372036854775807LL,8762203435012037016LL,
        8301034833169298226LL,7839866231326559435LL,7378697629483820645LL,
        6917529027641081855LL,6456360425798343064LL};
    for (std::size_t members = 1; members <= 7; ++members) {
        std::vector<int64_t> ids(members); std::iota(ids.begin(),ids.end(),1);
        const auto plan = exp::Calculate(max,ids);
        CHECK(plan && plan.perMemberExperience == expected[members - 1]);
        for (std::size_t i = 0; i < members; ++i) CHECK(plan.shares[i].experience == expected[members - 1]);
    }
    // Multiple individually valid awards may exceed an int64 aggregate. No
    // artificial aggregate overflow is allowed to erase those valid shares.
    exp::Config custom; CHECK(custom.SetPerMemberBasisPoints(2,20000));
    const auto almost = exp::Calculate(max / 2,{1,2},custom);
    CHECK(almost && almost.perMemberExperience == max - 1);
    EmptyOnError(exp::Calculate(max / 2 + 1,{1,2},custom),exp::Status::Overflow);
    CHECK(custom.SetPerMemberBasisPoints(2,10001));
    EmptyOnError(exp::Calculate(max,{1,2},custom),exp::Status::Overflow);
    CHECK(custom.SetPerMemberBasisPoints(2,(std::numeric_limits<uint32_t>::max)()));
    CHECK(exp::Calculate(1,{1,2},custom).perMemberExperience == 429496);
    EmptyOnError(exp::Calculate(max,{1,2},custom),exp::Status::Overflow);
    CHECK(custom.SetPerMemberBasisPoints(2,0));
    CHECK(exp::Calculate(max,{1,2},custom).perMemberExperience == 0);
    struct MissingPolicy {
        std::optional<uint32_t> PerMemberBasisPoints(std::size_t) const { return std::nullopt; }
    };
    EmptyOnError(exp::Calculate(0,{1,2},MissingPolicy{}),exp::Status::Unconfigured);
}

void EveryRosterOrder()
{
    // Exhaust every permutation at the actual fixed capacity, checking both
    // public paths against ascending permanent IDs and untouched empty tails.
    unsigned permutations = 0;
    for (std::size_t count = 1; count <= exp::MaxMembers; ++count) {
        std::vector<int64_t> ids(count);
        std::iota(ids.begin(),ids.end(),1);
        do {
            ++permutations;
            const auto plan = exp::Calculate(10000,ids);
            std::vector<exp::MemberSnapshot> roster;
            for (const int64_t id : ids) roster.push_back({id,1,true,true,0,0});
            const auto eligible = exp::FilterEligible({1,0,0},roster);
            CHECK(plan && eligible && plan.memberCount == count && eligible.memberCount == count);
            for (std::size_t i = 0; i < count; ++i) {
                CHECK(plan.shares[i].characterId == static_cast<int64_t>(i + 1));
                CHECK(eligible.ids[i] == static_cast<int64_t>(i + 1));
                CHECK(plan.shares[i].experience == 10000 - static_cast<int64_t>(500 * (count - 1)));
            }
            for (std::size_t i = count; i < exp::MaxMembers; ++i) {
                CHECK(plan.shares[i].characterId == 0 && plan.shares[i].experience == 0);
                CHECK(eligible.ids[i] == 0);
            }
        } while (std::next_permutation(ids.begin(),ids.end()));
    }
    CHECK(permutations == 5913);
}

void IndependentProductOracle()
{
    std::mt19937_64 rng(0x455850504f4f4cULL);
    exp::Config custom;
    for (unsigned iteration = 0; iteration < 10000; ++iteration) {
        const std::size_t count = 2 + rng() % 6;
        const uint32_t rate = static_cast<uint32_t>(rng() % 100000);
        const uint64_t base = 1 + rng() % 1000000000;
        CHECK(custom.SetPerMemberBasisPoints(count,rate));
        std::vector<int64_t> ids(count); std::iota(ids.begin(),ids.end(),101);
        std::shuffle(ids.begin(),ids.end(),rng);
        const auto plan = exp::Calculate(static_cast<int64_t>(base),ids,custom);
        // Direct multiplication is safe for this bounded oracle. It checks
        // each independent share; it never divides a pool by the population.
        const int64_t each = static_cast<int64_t>(base * rate / 10000);
        CHECK(plan && plan.perMemberExperience == each && plan.memberCount == count);
        for (std::size_t i = 0; i < count; ++i) {
            CHECK(plan.shares[i].characterId == 101 + static_cast<int64_t>(i));
            CHECK(plan.shares[i].experience == each);
        }
        const auto approved = exp::Calculate(static_cast<int64_t>(base),ids);
        const int64_t formal = static_cast<int64_t>(base * (10000 - 500 * (count - 1)) / 10000);
        CHECK(approved && approved.perMemberExperience == formal);
        for (std::size_t i = 0; i < count; ++i) CHECK(approved.shares[i].experience == formal);
    }
}
} // namespace

int main()
{
    KillTimeEligibility(); EligibilitySquaredDistanceOracle(); ApprovedRatesEveryEligiblePopulation();
    PerMemberOverrideAndOrder(); InvalidInputsAndOverflow(); EveryRosterOrder(); IndependentProductOracle();
    std::printf("PASS party experience rules %u checks\n",checks);
}
