#include "SkillAttackRules.h"
#include <cstdlib>
#include <iostream>
#include <limits>

namespace {
using namespace SkillAttackRules;
int checks = 0;
void Check(bool condition,const char* description)
{
    ++checks;
    if (!condition) { std::cerr << "FAIL " << description << '\n'; std::exit(1); }
}
Definition Table(Mode mode)
{
    // Test fixtures only: no product balance/class/default-level decision.
    return Definition{mode,{
        {{10,1},5.0,10.0,2.0}, {{20,1},6.0,15.0,3.0},
        {{10,2},7.0,20.0,4.0}, {{20,2},8.0,25.0,5.0}}};
}
void Configuration()
{
    Resolved resolved; resolved.damage = 123;
    Check(Resolve(Definition{}, {10,1},resolved) == Error::InvalidMode,"mode must be explicit");
    Check(resolved.damage == 123,"failure leaves resolved output unchanged");
    Check(Validate(Definition{Mode::Area,{}}) == Error::MissingConfiguration,"empty table rejected");
    auto table = Table(Mode::Area);
    Check(Validate(table,Growth::Nondecreasing) == Error::None,"both configured growth axes accepted");
    for (Levels absent : {Levels{11,1},Levels{10,3},Levels{21,2}})
        Check(Resolve(table,absent,resolved) == Error::MissingLevelPair,"no nearest-level/clamp/fallback on either axis");
    for (Levels zero : {Levels{0,1},Levels{10,0},Levels{0,0}}) {
        Check(Resolve(table,zero,resolved) == Error::InvalidLevel,"zero query level refused on either axis");
        auto zeroEntry = table; zeroEntry.entries[0].levels = zero;
        Check(Validate(zeroEntry) == Error::InvalidLevel,"zero configured level refused on either axis");
        const Resolved zeroResolved{Mode::SingleTarget,zero,1,1,std::nullopt};
        Check(Validate(zeroResolved) == Error::InvalidLevel,"zero level in resolved input refused");
    }
    Check(Resolve(table,{20,2},resolved) == Error::None && resolved.damage == 25 && resolved.castRange == 8,
          "exact two-axis query uses configured range and damage");
    table.entries.push_back(table.entries.front());
    Check(Validate(table) == Error::DuplicateLevels,"ambiguous repeated pair refused");
    table = Table(Mode::Area); table.entries[0].castRange.reset();
    Check(Validate(table) == Error::MissingValue,"missing range refused");
    table = Table(Mode::Area); table.entries[0].damage.reset();
    Check(Validate(table) == Error::MissingValue,"missing damage refused");
    table = Table(Mode::Area); table.entries[0].areaRadius.reset();
    Check(Validate(table) == Error::MissingValue,"AoE radius cannot silently default");
    table = Table(Mode::SingleTarget); for (auto& entry : table.entries) entry.areaRadius.reset();
    Check(Validate(table) == Error::None,"single-target table does not require unused radius");
    for (double invalid : {-1.0,std::numeric_limits<double>::infinity(),std::numeric_limits<double>::quiet_NaN()}) {
        for (int field = 0; field < 3; ++field) {
            table = Table(Mode::Area);
            auto& entry = table.entries[0];
            (field == 0 ? entry.castRange : field == 1 ? entry.damage : entry.areaRadius) = invalid;
            Check(Validate(table) == (invalid < 0 ? Error::NegativeValue : Error::NonFinite),
                  "negative/nonfinite range, damage and radius refused");
        }
    }
    table = Table(Mode::Area); table.entries[1].damage = 9;
    Check(Validate(table,Growth::Nondecreasing) == Error::NonMonotonic,"character growth decrease detected");
    Check(Validate(table) == Error::None,"growth policy is explicit, not invented");
    table = Table(Mode::Area); table.entries[2].castRange = 4;
    Check(Validate(table,Growth::Nondecreasing) == Error::NonMonotonic,"skill growth decrease detected");
    table = Table(Mode::Area); table.entries[1] = {{20,1},5.0,10.0,2.0};
    Check(Validate(table,Growth::Nondecreasing) == Error::None,"equal staircase levels accepted");
    Check(Validate(table,static_cast<Growth>(255)) == Error::InvalidGrowth,"invalid policy rejected");
    table.mode = static_cast<Mode>(255);
    Check(Validate(table) == Error::InvalidMode,"invalid mode rejected");
}
void GeometryAndSelection()
{
    const Point caster{0,0}; const Target primary{1,{3,4}};
    const std::vector<Target> targets{{1,{3,4}},{2,{5,4}},{3,{3,6}},{4,{0,0}},{5,{5.01,4}}};
    Selection output; output.targets = {999};
    auto single = Table(Mode::SingleTarget);
    Check(SelectTargets(single,{10,1},caster,primary,targets,output) == Error::None && output.targets == std::vector<uint64_t>{1},
          "single target selects only designated identity, including nearby actors");
    auto area = Table(Mode::Area);
    Check(SelectTargets(area,{10,1},caster,primary,targets,output) == Error::None && output.targets == std::vector<uint64_t>({1,2,3}),
          "AoE circle is centred on cast target, inclusive at radius; caster is outside");
    Check(output.rules.damage == 10,"configured damage is not scaled or rounded");
    Check(SelectTargets(area,{20,1},caster,primary,targets,output) == Error::None && output.targets == std::vector<uint64_t>({1,2,3,5}) && output.rules.damage == 15,
          "character level changes configured radius/range/damage");
    Check(SelectTargets(area,{10,2},caster,primary,targets,output) == Error::None && output.rules.damage == 20 && *output.rules.areaRadius == 4,
          "skill level independently changes configured radius/damage");
    const auto prior = output.targets;
    Check(SelectTargets(area,{10,1},Point{-0.001,0},primary,targets,output) == Error::OutOfRange && output.targets == prior,
          "cast out of range fails atomically");
    auto duplicate = targets; duplicate.push_back(targets.front());
    Check(SelectTargets(area,{10,1},caster,primary,duplicate,output) == Error::DuplicateTarget && output.targets == prior,
          "same candidate cannot receive damage twice");
    auto mismatch = targets; mismatch[0].position.x = 4;
    Check(SelectTargets(area,{10,1},caster,primary,mismatch,output) == Error::TargetMismatch,"inconsistent cast-centre snapshot refused");
    Check(SelectTargets(area,{10,1},caster,primary,{},output) == Error::InvalidTarget,"missing designated target rejected");
    auto invalid = targets; invalid[1].position.y = std::numeric_limits<double>::infinity();
    Check(SelectTargets(area,{10,1},caster,primary,invalid,output) == Error::NonFinite && output.targets == prior,
          "nonfinite candidate rejects whole selection");
    Resolved resolved;
    Check(Resolve(area,{10,1},resolved) == Error::None,"resolve reusable AoE rules");
    Check(Affects(resolved,1,Point{0,0},Target{2,{2,0}}).matches,"explicit alternate centre is parameterized");
    Check(!Affects(resolved,1,Point{0,0},Target{2,{2.001,0}}).matches,"beyond radius refused");
    Check(Affects(resolved,0,Point{0,0},targets[0]).error == Error::InvalidTarget,"zero designated id refused");
    resolved.damage = -1;
    Check(WithinCastRange(resolved,caster,primary.position).error == Error::NegativeValue,"forged invalid resolved rule rejected");
}
void ExtremeGeometry()
{
    const double maximum = std::numeric_limits<double>::max();
    const double tiny = std::numeric_limits<double>::denorm_min();
    Check(WithinCircle({0,0},{3,4},5).matches,"3-4-5 exact radial boundary is inclusive");
    Check(!WithinCircle({0,0},{3,4},std::nextafter(5.0,0.0)).matches,"just below boundary radius excludes target");
    Check(WithinCircle({1,1},{1,1},0).matches,"explicit zero radius includes centre");
    Check(!WithinCircle({1,1},{1,std::nextafter(1.0,2.0)},0).matches,"zero radius excludes distinct point");
    Check(WithinCircle({0,0},{tiny,0},tiny).matches,"subnormal boundary does not overflow division");
    Check(!WithinCircle({maximum,0},{-maximum,0},maximum).matches,"opposite huge coordinates do not overflow difference");
    Check(WithinCircle({maximum,maximum},{maximum,maximum},maximum).matches,"large equal coordinates remain valid");
    Check(!WithinCircle({0,0},{maximum,maximum},maximum).matches,"huge diagonal uses bounded geometry, not overflowing squares");
    Check(WithinCircle({0,0},{maximum,0},maximum).matches,"huge finite axial boundary accepted");
    Check(WithinCircle({0,0},{1,0},-1).error == Error::NegativeValue,"negative radius rejected");
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    Check(WithinCircle({nan,0},{0,0},1).error == Error::NonFinite,"NaN centre rejected");
    Check(WithinCircle({0,0},{inf,0},1).error == Error::NonFinite,"infinite target rejected");
    Check(WithinCircle({0,0},{0,0},inf).error == Error::NonFinite,"infinite radius rejected");
}
}

int main()
{
    Configuration(); GeometryAndSelection(); ExtremeGeometry();
    std::cout << "PASS SkillAttackRules " << checks << " checks\n";
}
