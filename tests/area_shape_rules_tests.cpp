#include "AreaShapeRules.h"
#include <cstdlib>
#include <iostream>
#include <limits>

using namespace AreaShapeRules;
static unsigned checks = 0;
static void Check(bool value) { ++checks; if (!value) { std::cerr << "failed check " << checks << '\n'; std::exit(1); } }
static bool SameFrame(const Frame& a, const Frame& b)
{
    return a.origin.x == b.origin.x && a.origin.y == b.origin.y &&
           a.facing.x == b.facing.x && a.facing.y == b.facing.y && a.axes == b.axes;
}
static void AnchorAndFiniteControls()
{
    const Frame sentinel{{91, 92}, {3, -4}, Axes::Map};
    Frame out = sentinel;
    Anchors anchors;
    for (Anchor anchor : {Anchor::Caster, Anchor::Target, Anchor::Ground}) {
        Check(ResolveFrame(anchor, anchors, out) == Error::MissingAnchor);
        Check(SameFrame(out, sentinel));
    }
    Check(ResolveFrame(static_cast<Anchor>(255), anchors, out) == Error::InvalidAnchor);
    Check(SameFrame(out, sentinel));
    const double nan = (std::numeric_limits<double>::quiet_NaN)();
    const double inf = (std::numeric_limits<double>::infinity)();
    for (const Frame& invalid : {Frame{{nan, 0}, {1, 0}, Axes::Facing},
                                Frame{{1, 2}, {0, 0}, Axes::Map},
                                Frame{{1, 2}, {1, 0}, static_cast<Axes>(255)}}) {
        anchors.ground = invalid;
        Check(ResolveFrame(Anchor::Ground, anchors, out) == Error::InvalidFrame);
        Check(SameFrame(out, sentinel));
    }
    const Frame valid{{21, 32}, {4, -5}, Axes::Map};
    anchors.caster = anchors.target = anchors.ground = valid;
    for (Anchor anchor : {Anchor::Caster, Anchor::Target, Anchor::Ground}) {
        Check(ResolveFrame(anchor, anchors, out) == Error::None);
        Check(SameFrame(out, valid));
    }
    anchors.target = Frame{{0, 0}, {0, 0}, Axes::Facing};
    Check(ResolveFrame(Anchor::Caster, anchors, out) == Error::None); // Unselected bad anchor is irrelevant.
    Check(SameFrame(out, valid));
    Shape point;
    const Frame frame{{0, 0}, {1, 0}, Axes::Facing};
    for (double bad : {inf, -inf, nan}) {
        Check(!ValidFrame(Frame{{bad, 0}, {1, 0}, Axes::Facing}));
        Check(!ValidFrame(Frame{{0, 0}, {bad, 0}, Axes::Facing}));
        Check(Contains(point, frame, {0, bad}).error == Error::InvalidPoint);
        Shape circle; circle.kind = Kind::Circle; circle.radius = bad;
        Check(!ValidShape(circle));
        Shape rectangle; rectangle.kind = Kind::Rectangle; rectangle.minimum = {bad, 0};
        Check(!ValidShape(rectangle));
    }
    for (Source source : {Source::Unspecified, Source::PlayerSkill, Source::NormalMonster, Source::Boss})
        Check(Contains(point, frame, {0, 0}, source).matches);
    for (Kind kind : {Kind::Point, Kind::Circle, Kind::Rectangle, Kind::Cone120, Kind::BossVisibleArea}) {
        Shape shape; shape.kind = kind; shape.bodyLength = 10;
        Check(Contains(shape, frame, {0, 0}, static_cast<Source>(255)).error == Error::InvalidShape);
    }
}
static void RectangleAndRadiusControls()
{
    const double tiny = (std::numeric_limits<double>::denorm_min)();
    const double huge = (std::numeric_limits<double>::max)();
    const double inf = (std::numeric_limits<double>::infinity)();
    Shape rectangle; rectangle.kind = Kind::Rectangle;
    rectangle.minimum = {0, 0}; rectangle.maximum = {10, 0};
    for (Point facing : {Point{3, 4}, Point{3 * tiny, 4 * tiny}, Point{huge * .75, huge}})
        Check(Contains(rectangle, Frame{{0, 0}, facing, Axes::Facing}, {6, 8}).matches);
    rectangle.minimum = rectangle.maximum = {2 * tiny, 0};
    Check(!Contains(rectangle, Frame{{0, 0}, {1, 1}, Axes::Facing}, {tiny, tiny}).matches);
    rectangle.minimum = {-huge, -huge}; rectangle.maximum = {huge, huge};
    // The scaled numerator overflows, but the normalized fallback's final
    // coordinates are finite and inside. Do not introduce a new false miss.
    Check(Contains(rectangle, Frame{{0, 0}, {1, 1}, Axes::Facing}, {huge, huge / 4}).matches);
    rectangle.minimum = {-2, -1}; rectangle.maximum = {4, 2};
    // Exact cardinal rotation oracle, including heading scale invariance at
    // both the subnormal and largest finite double magnitudes.
    for (Point axis : {Point{1, 0}, Point{0, 1}, Point{-1, 0}, Point{0, -1}})
        for (double magnitude : {tiny, 1., huge})
            for (Axes axes : {Axes::Facing, Axes::Map})
                for (int dx = -5; dx <= 5; ++dx)
                    for (int dy = -5; dy <= 5; ++dy) {
                        const double x = axes == Axes::Map ? dx : dx * axis.x + dy * axis.y;
                        const double y = axes == Axes::Map ? dy : dy * axis.x - dx * axis.y;
                        const bool expected = x >= -2 && x <= 4 && y >= -1 && y <= 2;
                        const Frame frame{{3, 5}, {axis.x * magnitude, axis.y * magnitude}, axes};
                        Check(Contains(rectangle, frame, {3. + dx, 5. + dy}).matches == expected);
                    }
    Shape circle; circle.kind = Kind::Circle; circle.radius = 5;
    const Frame frame{{0, 0}, {1, 0}, Axes::Facing};
    Check(Contains(circle, frame, {3, 4}).matches);
    Check(!Contains(circle, frame, {std::nextafter(5., inf), 0}).matches);
    circle.radius = tiny;
    Check(Contains(circle, frame, {tiny, 0}).matches);
    Check(!Contains(circle, frame, {tiny, tiny}).matches);
    Check(!Contains(circle, frame, {std::nextafter(tiny, inf), 0}).matches);
    circle.radius = -tiny;
    Check(Contains(circle, frame, {0, 0}).error == Error::InvalidShape);
    Shape boss; boss.kind = Kind::BossVisibleArea; boss.radius = 99999;
    const double radius = WorldViewRules::kMinimapRadiusTiles;
    Check(radius == 18);
    Check(Contains(boss, frame, {radius, 0}, Source::Boss).matches);
    Check(!Contains(boss, frame, {std::nextafter(radius, inf), 0}, Source::Boss).matches);
    Check(Contains(boss, frame, {0, 0}).error == Error::InvalidShape);
    Shape cone; cone.kind = Kind::Cone120;
    for (double length : {2 * tiny, 2., 10., huge}) {
        cone.bodyLength = length;
        const double reach = MonsterAttackRules::Reach(length);
        for (Point candidate : {Point{reach, 0}, Point{std::nextafter(reach, inf), 0},
                                Point{reach / 2, reach * std::sqrt(3.) / 2},
                                Point{-reach, 0}}) {
            Check(Contains(cone, frame, candidate).matches ==
                MonsterAttackRules::InCone(0, 0, 1, 0, length, candidate.x, candidate.y));
        }
    }
    cone.bodyLength = tiny; // Legacy Reach underflows to zero: still an invalid shape.
    Check(Contains(cone, frame, {0, 0}).error == Error::InvalidShape);
}
static void BossSafeZonePolicyControls()
{
    Check(BossSafeZoneBypassLevel == 500 && MaxBossPolicyLevel == 1000);
    for (int64_t level : {int64_t(-1), int64_t(0), int64_t(1), int64_t(499),
                         int64_t(1001), (std::numeric_limits<int64_t>::max)()})
        Check(!BypassesSafeZone(Kind::BossVisibleArea, Source::Boss, level));
    for (int64_t level : {int64_t(500), int64_t(520), int64_t(1000)}) {
        Check(BypassesSafeZone(Kind::BossVisibleArea, Source::Boss, level));
        for (Source source : {Source::Unspecified, Source::PlayerSkill, Source::NormalMonster, static_cast<Source>(255)})
            Check(!BypassesSafeZone(Kind::BossVisibleArea, source, level));
        for (Kind kind : {Kind::Point, Kind::Circle, Kind::Rectangle, Kind::Cone120, static_cast<Kind>(255)})
            Check(!BypassesSafeZone(kind, Source::Boss, level));
    }
    Shape boss; boss.kind = Kind::BossVisibleArea;
    const Frame frame{{0, 0}, {1, 0}, Axes::Facing};
    // Geometry is unchanged by this policy; safe-zone eligibility stays with
    // caller and cannot be inferred merely from Contains.matches.
    Check(Contains(boss, frame, {18, 0}, Source::Boss).matches);
    Check(!BypassesSafeZone(boss.kind, Source::Boss, 499));
}
int main()
{
    const double inf = (std::numeric_limits<double>::infinity)();
    Frame f{{3, 5}, {1, 0}, Axes::Facing};
    Shape point;
    Check(Contains(point, f, {3, 5}).matches);
    Check(!Contains(point, f, {3, 5.0001}).matches);
    Shape circle; circle.kind = Kind::Circle; circle.radius = 5;
    Check(Contains(circle, f, {6, 9}).matches);
    Check(!Contains(circle, f, {6, 9.0001}).matches);
    circle.radius = 0;
    Check(Contains(circle, f, f.origin).matches);
    circle.radius = -1;
    Check(Contains(circle, f, f.origin).error == Error::InvalidShape);
    circle.radius = inf;
    Check(!ValidShape(circle));
    Shape rectangle; rectangle.kind = Kind::Rectangle;
    rectangle.minimum = {0, -1}; rectangle.maximum = {4, 1};
    Check(Contains(rectangle, f, {7, 6}).matches);
    Check(!Contains(rectangle, f, {7.0001, 6}).matches);
    f.facing = {0, 2};
    Check(Contains(rectangle, f, {2, 9}).matches);
    Check(!Contains(rectangle, f, {1.9999, 9}).matches);
    f.axes = Axes::Map;
    Check(Contains(rectangle, f, {7, 6}).matches);
    rectangle.minimum = {2, 0}; rectangle.maximum = {1, 0};
    Check(!ValidShape(rectangle));
    Frame output{{91, 92}, {1, 0}, Axes::Map};
    Anchors anchors; anchors.caster = f;
    Check(ResolveFrame(Anchor::Target, anchors, output) == Error::MissingAnchor);
    Check(output.origin.x == 91);
    Check(ResolveFrame(static_cast<Anchor>(255), anchors, output) == Error::InvalidAnchor);
    Check(ResolveFrame(Anchor::Caster, anchors, output) == Error::None);
    Check(output.origin.x == f.origin.x);
    anchors.target = Frame{{1, 1}, {0, 0}, Axes::Facing};
    Check(ResolveFrame(Anchor::Target, anchors, output) == Error::InvalidFrame);
    Check(Contains(point, Frame{{0, 0}, {0, 0}, Axes::Map}, {0, 0}).error == Error::InvalidFrame);
    Check(Contains(point, f, {inf, 0}).error == Error::InvalidPoint);
    Shape cone; cone.kind = Kind::Cone120; cone.bodyLength = 10;
    // Exhaustive parity in both axes modes, several body lengths, headings,
    // translations and front/back/radial grid points. No epsilon radius growth.
    for (double length : {2., 3., 10., 20.})
        for (Point origin : {Point{0, 0}, Point{12, -9}})
            for (Point facing : {Point{1, 0}, Point{0, 3}, Point{-2, -2}})
                for (Axes axes : {Axes::Facing, Axes::Map})
                    for (int x = -12; x <= 12; ++x)
                        for (int y = -12; y <= 12; ++y) {
                            cone.bodyLength = length;
                            Frame frame{origin, facing, axes};
                            Point p{origin.x + x * .5, origin.y + y * .5};
                            Check(Contains(cone, frame, p).matches == MonsterAttackRules::InCone(
                                origin.x, origin.y, axes == Axes::Map ? 1 : facing.x,
                                axes == Axes::Map ? 0 : facing.y, length, p.x, p.y));
                        }
    const double huge = (std::numeric_limits<double>::max)();
    circle.radius = huge;
    Check(!Contains(circle, Frame{{-huge, 0}, {1, 0}, Axes::Facing}, {huge, 0}).matches);
    Check(Contains(circle, Frame{{0, 0}, {1, 0}, Axes::Facing}, {huge, 0}).matches);
    Check(!Contains(circle, Frame{{0, 0}, {1, 0}, Axes::Facing}, {huge, huge}).matches);
    Check(!ValidShape(Shape{static_cast<Kind>(255), 0, {}, {}, 0}));
    Shape visible; visible.kind = Kind::BossVisibleArea;
    // The restricted kind has no implicit caller privilege and no radius override.
    Check(!ValidShape(visible));
    for (Source source : {Source::PlayerSkill, Source::NormalMonster, static_cast<Source>(255)})
        Check(Contains(visible, f, f.origin, source).error == Error::InvalidShape);
    visible.radius = 99999;
    const double view = WorldViewRules::kMinimapRadiusTiles;
    Check(Contains(visible, f, {f.origin.x + view, f.origin.y}, Source::Boss).matches);
    Check(!Contains(visible, f, {f.origin.x + view + .001, f.origin.y}, Source::Boss).matches);
    Check(!Contains(visible, f, {f.origin.x + view, f.origin.y + view}, Source::Boss).matches);
    AnchorAndFiniteControls();
    RectangleAndRadiusControls();
    BossSafeZonePolicyControls();
    std::cout << checks << " checks PASS\n";
}
