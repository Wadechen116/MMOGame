// Schema16 step B: pure parts of offline::MigrateV15ToV16 (no database file, no lock): the independent approved-curve
// check and PlanUpgrade (scan validation: integer types, duplicate ids, data_version range, Exp16Migration refusals).
// Runs on WSL (ASan+UBSan) and Windows. Prints "PASS: <id>" / "FAIL: <id>" and a summary line.
#include "CappedOpen.h"
#include "Exp16Migration.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace mmo::persist;
namespace EPR = ExperienceProgressionRules;
namespace X = offline::exp16;

static int g_pass = 0, g_fail = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = "")
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
}

static constexpr int64_t kMax = (std::numeric_limits<int64_t>::max)();

static X::ScannedRow R(int64_t id, int64_t level, int64_t exp, int64_t dv = 0, bool allInt = true)
{
    X::ScannedRow r;
    r.id = id; r.level = level; r.exp = exp; r.dataVersion = dv; r.allInteger = allInt;
    return r;
}

static void TestCurves()
{
    const auto oldC = Exp16Migration::BuildOldCurve();
    const auto newC = Exp16Migration::BuildNewCurve();
    std::string why;
    Check(X::ApprovedCurves(oldC, newC, why), "P-curve-approved", why);
    Check(!X::ApprovedCurves(newC, oldC, why), "P-curve-swapped-refused");
    Check(!X::ApprovedCurves(EPR::BuildLegacyReferenceCappedCurve(99), newC, why), "P-curve-legacy99-refused");
    Check(!X::ApprovedCurves(oldC, EPR::BuildCubicThresholdCurve(999), why), "P-curve-cubic999-refused");
    Check(!X::ApprovedCurves(EPR::Curve{}, newC, why), "P-curve-invalid-refused");
    // Same shape, one threshold changed: digest / formula check must refuse.
    std::vector<uint64_t> t;
    for (uint64_t l = 1; l <= 1000; ++l) t.push_back(10 * l * l * l);
    t[499] += 1;
    Check(!X::ApprovedCurves(oldC, EPR::Curve::FromUnsignedThresholds(t), why), "P-curve-cubic-tampered-refused", why);
    // An uncapped legacy-shaped curve (exact values, not the capped builder) must be refused.
    std::vector<uint64_t> lt;
    for (std::size_t l = 1; l <= 100; ++l) lt.push_back(*oldC.ThresholdFor(l));
    Check(!X::ApprovedCurves(EPR::Curve::FromUnsignedThresholds(lt), newC, why), "P-curve-legacy-not-capped-builder-refused");
}

static void TestPlan()
{
    const auto oldC = Exp16Migration::BuildOldCurve();
    const auto newC = Exp16Migration::BuildNewCurve();
    {
        auto p = X::PlanUpgrade({}, oldC, newC);
        Check(p.ok && p.plans.empty() && p.changed == 0, "P-empty-ok-after-curve-check");
        auto bad = X::PlanUpgrade({}, newC, newC);
        Check(!bad.ok, "P-empty-bad-curve-refused");
    }
    {
        // L1: T 100 -> 10. exp 0 unchanged; 50 -> 5; 100 -> 10 (full). L45: T UINT32_MAX -> 911250, full stays full.
        auto p = X::PlanUpgrade({R(1, 1, 0, 7), R(2, 1, 50, 3), R(3, 1, 100), R(4, 45, 4294967295LL), R(5, 100, 0)}, oldC, newC);
        bool ok = p.ok && p.plans.size() == 5 && p.oldDataVersion.size() == 5 && p.changed == 3;
        ok = ok && p.plans[0].newExp == 0 && p.plans[1].newExp == 5 && p.plans[2].newExp == 10 && p.plans[2].atFull;
        ok = ok && p.plans[3].newExp == 911250 && p.plans[3].atFull && p.plans[3].level == 45 && p.plans[4].newExp == 0;
        ok = ok && p.oldDataVersion[0] == 7 && p.oldDataVersion[1] == 3;
        Check(ok, "P-plan-values", p.detail);
    }
    {
        auto p = X::PlanUpgrade({R(1, 1, 0), R(2, 2, 10), R(1, 3, 0)}, oldC, newC);
        Check(!p.ok && p.plans.empty() && p.detail.find("duplicate") != std::string::npos, "P-duplicate-id-refused", p.detail);
    }
    {
        auto p = X::PlanUpgrade({R(1, 1, 0), R(2, 1, 0, 0, false)}, oldC, newC);
        Check(!p.ok && p.plans.empty() && p.detail.find("non-integer") != std::string::npos, "P-non-integer-refused", p.detail);
    }
    {
        auto p = X::PlanUpgrade({R(1, 1, 0, -1)}, oldC, newC);
        Check(!p.ok && p.detail.find("negative data_version") != std::string::npos, "P-negative-dv-refused", p.detail);
    }
    {
        auto changedMax = X::PlanUpgrade({R(1, 1, 50, kMax)}, oldC, newC);
        Check(!changedMax.ok && changedMax.detail.find("overflow") != std::string::npos, "P-dv-overflow-changed-refused");
        auto unchangedMax = X::PlanUpgrade({R(1, 1, 0, kMax)}, oldC, newC);
        Check(!unchangedMax.ok && unchangedMax.detail.find("overflow") != std::string::npos, "P-dv-max-unchanged-row-refused");
        auto below = X::PlanUpgrade({R(1, 1, 50, kMax - 1)}, oldC, newC);
        Check(below.ok && below.changed == 1, "P-dv-max-minus-1-changed-ok");
    }
    {
        // Exp16Migration refusals: all-or-nothing, every refused row reported.
        auto p = X::PlanUpgrade({R(1, 1, 0), R(2, 101, 0), R(3, 1, 101), R(4, 0, 0), R(5, 2, -1)}, oldC, newC);
        bool ok = !p.ok && p.plans.empty() && p.planErrors.size() == 4;
        ok = ok && p.planErrors[0].id == 2 && p.planErrors[0].status == Exp16Migration::Status::InvalidLevel;
        ok = ok && p.planErrors[1].id == 3 && p.planErrors[1].status == Exp16Migration::Status::InvalidLegacyProgress;
        ok = ok && p.planErrors[2].id == 4 && p.planErrors[2].status == Exp16Migration::Status::InvalidLevel;
        ok = ok && p.planErrors[3].id == 5 && p.planErrors[3].status == Exp16Migration::Status::InvalidStoredExperience;
        Check(ok, "P-planner-refusals-all-or-nothing", p.detail);
    }
}

int main()
{
    TestCurves();
    TestPlan();
    std::printf("exp16_sqlite_pure_tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
