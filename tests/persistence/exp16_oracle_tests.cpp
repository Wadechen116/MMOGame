// Schema16 step A: pure Exp16Migration tests with an INDEPENDENT 128-bit oracle.
// The oracle does not use UnsignedRatioRules: it multiplies with native
// unsigned __int128 (GCC/Clang) or _umul128 (MSVC), and cross-checks every
// product against a portable 32x32-limb multiply written here.
#include "Exp16Migration.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#pragma intrinsic(_umul128)
#endif

namespace {
using namespace Exp16Migration;
namespace EPR = ExperienceProgressionRules;

unsigned long long g_checks = 0, g_failures = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

struct U128 { uint64_t hi = 0, lo = 0; };
bool operator==(U128 a, U128 b) { return a.hi == b.hi && a.lo == b.lo; }

U128 MulPortable(uint64_t a, uint64_t b)
{
    const uint64_t m = 0xFFFFFFFFull;
    const uint64_t a0 = a & m, a1 = a >> 32, b0 = b & m, b1 = b >> 32;
    const uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    const uint64_t mid = (p00 >> 32) + (p01 & m) + (p10 & m);  // < 3*2^32, no overflow
    U128 r;
    r.lo = (p00 & m) | (mid << 32);
    r.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return r;
}

U128 MulNative(uint64_t a, uint64_t b)
{
    U128 r;
#if defined(__SIZEOF_INT128__)
    const unsigned __int128 p = static_cast<unsigned __int128>(a) * b;
    r.lo = static_cast<uint64_t>(p);
    r.hi = static_cast<uint64_t>(p >> 64);
#elif defined(_MSC_VER) && defined(_M_X64)
    unsigned __int64 hi = 0;
    r.lo = _umul128(a, b, &hi);
    r.hi = hi;
#else
    r = MulPortable(a, b);
#endif
    return r;
}

U128 Mul(uint64_t a, uint64_t b)
{
    const U128 n = MulNative(a, b), p = MulPortable(a, b);
    if (!(n == p)) { ++g_failures; std::printf("FAIL oracle native/portable mismatch\n"); }
    return n;
}

U128 Add(U128 a, uint64_t b)
{
    U128 r = a;
    r.lo = a.lo + b;
    if (r.lo < a.lo) ++r.hi;
    return r;
}

// exp*newT == newExp*oldT + rem, 0 <= rem < oldT, plus migration invariants.
bool Oracle(const RowPlan& p)
{
    if (p.oldT == 0 || p.remainder >= p.oldT) return false;
    if (p.oldExp > p.oldT || p.newExp > p.newT) return false;
    if (!(Mul(p.oldExp, p.newT) == Add(Mul(p.newExp, p.oldT), p.remainder))) return false;
    if (p.atFull != (p.oldExp == p.oldT)) return false;
    if (p.atFull && (p.newExp != p.newT || p.remainder != 0)) return false;
    return true;
}

uint64_t SplitMix(uint64_t& s)
{
    uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// Independent legacy threshold: floor(100*1.5^(L-1)) = floor(100*3^(L-1)/2^(L-1)),
// replaced by UINT32_MAX from the first level whose uncapped value exceeds it (L45) onward.
std::vector<uint64_t> IndependentLegacyThresholds()
{
    std::vector<uint64_t> t;
    bool capped = false;
    for (unsigned L = 1; L <= 100; ++L) {
        if (capped) { t.push_back(0xFFFFFFFFull); continue; }
        // value = 100*3^(L-1) >> (L-1), computed with U128 for L<=45.
        U128 v{0, 100};
        for (unsigned i = 1; i < L; ++i) {
            const U128 lo3 = Mul(v.lo, 3);
            v.hi = v.hi * 3 + lo3.hi;
            v.lo = lo3.lo;
        }
        const unsigned sh = L - 1;
        const uint64_t q = sh == 0 ? v.lo : sh >= 64 ? (v.hi >> (sh - 64)) : ((v.lo >> sh) | (v.hi << (64 - sh)));
        if (q > 0xFFFFFFFFull) { capped = true; t.push_back(0xFFFFFFFFull); }
        else t.push_back(q);
    }
    return t;
}

void TestCurves(const EPR::Curve& oldC, const EPR::Curve& newC)
{
    CHECK(static_cast<bool>(oldC));
    CHECK(static_cast<bool>(newC));
    CHECK(oldC.MaxLevel() == 100);
    CHECK(newC.MaxLevel() == 1000);
    const auto legacy = IndependentLegacyThresholds();
    for (unsigned L = 1; L <= 100; ++L) {
        CHECK(*oldC.ThresholdFor(L) == legacy[L - 1]);
        CHECK(*newC.ThresholdFor(L) == 10ull * L * L * L);
        if (L >= 45) CHECK(*oldC.ThresholdFor(L) == 0xFFFFFFFFull);
        else CHECK(*oldC.ThresholdFor(L) < 0xFFFFFFFFull);
    }
}

void TestGrid(const EPR::Curve& oldC, const EPR::Curve& newC)
{
    unsigned cappedRows = 0;
    for (int64_t L = 1; L <= 100; ++L) {
        const uint64_t T = *oldC.ThresholdFor(static_cast<std::size_t>(L));
        const uint64_t NT = *newC.ThresholdFor(static_cast<std::size_t>(L));
        const uint64_t exps[] = {0, 1, T / 2, T - 1, T};
        for (const uint64_t e : exps) {
            const RowResult r = PlanRow({L * 7, L, static_cast<int64_t>(e)}, oldC, newC);
            CHECK(r.status == Status::Ok);
            if (!r) continue;
            CHECK(r.plan.id == L * 7);
            CHECK(r.plan.level == L);
            CHECK(r.plan.oldExp == e);
            CHECK(r.plan.oldT == T);
            CHECK(r.plan.newT == NT);
            CHECK(Oracle(r.plan));
            CHECK(r.plan.atFull == (e == T));
            if (e == T) { CHECK(r.plan.newExp == NT); CHECK(r.plan.remainder == 0); }
            if (e == 0) { CHECK(r.plan.newExp == 0); CHECK(r.plan.remainder == 0); }
            if (T == 0xFFFFFFFFull) ++cappedRows;
        }
        // T+1 refused.
        CHECK(PlanRow({1, L, static_cast<int64_t>(T + 1)}, oldC, newC).status == Status::InvalidLegacyProgress);
        CHECK(PlanRow({1, L, (std::numeric_limits<int64_t>::max)()}, oldC, newC).status == Status::InvalidLegacyProgress);
        // Negative refused.
        CHECK(PlanRow({1, L, -1}, oldC, newC).status == Status::InvalidStoredExperience);
        CHECK(PlanRow({1, L, (std::numeric_limits<int64_t>::min)()}, oldC, newC).status == Status::InvalidStoredExperience);
    }
    CHECK(cappedRows == 56u * 5u);  // L45..L100 covered
    const int64_t badLevels[] = {0, 101, -1, 1000, (std::numeric_limits<int64_t>::min)(), (std::numeric_limits<int64_t>::max)()};
    for (const int64_t L : badLevels) {
        CHECK(PlanRow({1, L, 0}, oldC, newC).status == Status::InvalidLevel);
        CHECK(PlanRow({1, L, -5}, oldC, newC).status == Status::InvalidLevel);  // level checked first
    }
    // Invalid curves.
    const EPR::Curve bad = EPR::Curve::FromThresholds({});
    CHECK(PlanRow({1, 1, 0}, bad, newC).status == Status::InvalidOldCurve);
    CHECK(PlanRow({1, 1, 0}, oldC, bad).status == Status::InvalidNewCurve);
    // ArithmeticOverflow path: newT near cap with a ratio that cannot overflow
    // Scale, but a curve whose newExp would exceed ExperienceCap cannot exist
    // (newExp <= newT <= cap). Exercise the largest legal product instead.
    const EPR::Curve bigNew = EPR::Curve::FromUnsignedThresholds({EPR::ExperienceCap});
    const EPR::Curve bigOld = EPR::Curve::FromUnsignedThresholds({EPR::ExperienceCap});
    const RowResult big = PlanRow({9, 1, (std::numeric_limits<int64_t>::max)() - 1}, bigOld, bigNew);
    CHECK(big.status == Status::Ok);
    if (big) { CHECK(Oracle(big.plan)); CHECK(big.plan.newExp == EPR::ExperienceCap - 1); }
    // Mapping of the overflow status is total.
    CHECK(MapStatus(EPR::ProgressRatioStatus::ArithmeticOverflow) == Status::ArithmeticOverflow);
}

Status ExpectedStatus(int64_t L, int64_t e, const EPR::Curve& oldC)
{
    if (L < 1 || L > 100) return Status::InvalidLevel;
    if (e < 0) return Status::InvalidStoredExperience;
    if (static_cast<uint64_t>(e) > *oldC.ThresholdFor(static_cast<std::size_t>(L))) return Status::InvalidLegacyProgress;
    return Status::Ok;
}

void TestRandom(const EPR::Curve& oldC, const EPR::Curve& newC)
{
    uint64_t seed = 0x5EED16E1F00Dull;  // fixed
    const unsigned long long N = 1000000;
    unsigned long long okRows = 0, badRows = 0, oracleOk = 0;
    for (unsigned long long i = 0; i < N; ++i) {
        const uint64_t pick = SplitMix(seed);
        int64_t L;
        int64_t e;
        if ((pick & 15) == 0) {  // ~1/16 adversarial rows
            L = static_cast<int64_t>(SplitMix(seed) % 112) - 5;
            e = static_cast<int64_t>(SplitMix(seed));  // any signed64
        } else {
            L = static_cast<int64_t>(SplitMix(seed) % 100) + 1;
            const uint64_t T = *oldC.ThresholdFor(static_cast<std::size_t>(L));
            e = static_cast<int64_t>(SplitMix(seed) % (T + 1));
        }
        const RowResult r = PlanRow({static_cast<int64_t>(i), L, e}, oldC, newC);
        const Status want = ExpectedStatus(L, e, oldC);
        if (r.status != want) {
            ++g_failures;
            if (g_failures < 20) std::printf("FAIL random L=%lld e=%lld got %s want %s\n",
                static_cast<long long>(L), static_cast<long long>(e), StatusName(r.status), StatusName(want));
        }
        ++g_checks;
        if (r) {
            ++okRows;
            ++g_checks;
            if (Oracle(r.plan) && r.plan.level == L) ++oracleOk;
            else { ++g_failures; if (g_failures < 20) std::printf("FAIL oracle L=%lld e=%lld\n",
                static_cast<long long>(L), static_cast<long long>(e)); }
        } else ++badRows;
    }
    std::printf("random: rows=%llu ok=%llu refused=%llu oracleOk=%llu\n", N, okRows, badRows, oracleOk);
    CHECK(okRows >= 900000);
    CHECK(oracleOk == okRows);
}

void TestPlanAll(const EPR::Curve& oldC, const EPR::Curve& newC)
{
    std::vector<Row> rows;
    for (int64_t L = 1; L <= 100; ++L)
        rows.push_back({L, L, static_cast<int64_t>(*oldC.ThresholdFor(static_cast<std::size_t>(L)) / 3)});
    const PlanAllResult good = PlanAll(rows, oldC, newC);
    CHECK(static_cast<bool>(good));
    CHECK(good.plans.size() == rows.size());
    CHECK(good.errors.empty());
    for (std::size_t i = 0; i < good.plans.size(); ++i) {
        CHECK(good.plans[i].id == rows[i].id);
        CHECK(Oracle(good.plans[i]));
    }
    CHECK(static_cast<bool>(PlanAll({}, oldC, newC)));

    for (const Row badRow : {Row{555, 101, 0}, Row{556, 0, 0}, Row{557, 10, -1}, Row{558, 1, 101}}) {
        std::vector<Row> one = rows;
        one.insert(one.begin() + 50, badRow);
        const PlanAllResult r = PlanAll(one, oldC, newC);
        CHECK(!r);
        CHECK(r.plans.empty());
        CHECK(r.errors.size() == 1);
        if (r.errors.size() == 1) { CHECK(r.errors[0].index == 50); CHECK(r.errors[0].id == badRow.id); }
    }
    // Full error list, input order.
    std::vector<Row> many = rows;
    many.push_back({900, 0, 0});
    many.insert(many.begin(), Row{901, 5, -7});
    many.push_back({902, 1, 101});
    const PlanAllResult m = PlanAll(many, oldC, newC);
    CHECK(!m);
    CHECK(m.plans.empty());
    CHECK(m.errors.size() == 3);
    if (m.errors.size() == 3) {
        CHECK(m.errors[0].id == 901 && m.errors[0].status == Status::InvalidStoredExperience);
        CHECK(m.errors[1].id == 900 && m.errors[1].status == Status::InvalidLevel);
        CHECK(m.errors[2].id == 902 && m.errors[2].status == Status::InvalidLegacyProgress);
    }
    const EPR::Curve bad = EPR::Curve::FromThresholds({});
    const PlanAllResult bc = PlanAll(rows, bad, newC);
    CHECK(!bc && bc.plans.empty() && bc.errors.size() == rows.size());
}
} // namespace

int main()
{
    const EPR::Curve oldC = BuildOldCurve();
    const EPR::Curve newC = BuildNewCurve();
    // Oracle self-test on known products.
    CHECK(MulPortable(~0ull, ~0ull) == (U128{~0ull - 1, 1}));
    CHECK(MulNative(~0ull, 2) == (U128{1, ~0ull - 1}));
    TestCurves(oldC, newC);
    TestGrid(oldC, newC);
    TestPlanAll(oldC, newC);
    TestRandom(oldC, newC);
    std::printf("exp16_oracle_tests: checks=%llu failures=%llu %s\n", g_checks, g_failures, g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
