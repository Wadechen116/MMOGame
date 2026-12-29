#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

// Isolated fixed-point candidate. All coordinates and distance credit use 1/64
// tile units. Does not change the legacy floating-point MovementRules API.
namespace TerrainCollision {
constexpr int64_t kScale = 64, kRadius = 20, kMaxStep = 480;
constexpr uint32_t kMaxDimension = 4096, kMaxVisits = 256;
constexpr uint8_t kPlayer = 0x10, kMonster = 0x20, kSight = 0x40;
struct Point { int64_t x = 0, y = 0; };
inline bool operator==(Point a, Point b) { return a.x == b.x && a.y == b.y; }
inline bool operator!=(Point a, Point b) { return !(a == b); }

class CollisionGrid {
public:
    static std::shared_ptr<const CollisionGrid> Create(uint32_t map, uint32_t revision,
            uint32_t width, uint32_t height, std::vector<uint8_t> cells) {
        if (!map || map > 65535 || !revision || !width || !height ||
            width > kMaxDimension || height > kMaxDimension ||
            cells.size() != uint64_t(width) * height) return {};
        for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x) {
            const auto cell = cells[std::size_t(y) * width + x];
            if ((cell & 0x80) || (cell & 0x0f) > 8) return {};
            // v1 ground movement profile: Water is not walkable by players or monsters.
            if ((cell & 0x0f) == 2 && (cell & (kPlayer|kMonster)) != (kPlayer|kMonster)) return {};
            if ((x == 0 || y == 0 || x + 1 == width || y + 1 == height) &&
                (cell & (kPlayer | kMonster)) != (kPlayer | kMonster)) return {};
        }
        return std::shared_ptr<const CollisionGrid>(new CollisionGrid(map, revision, width, height, std::move(cells)));
    }
    uint32_t Map() const { return map_; }
    uint32_t Revision() const { return revision_; }
    uint32_t Width() const { return width_; }
    uint32_t Height() const { return height_; }
    bool Blocked(int64_t x, int64_t y, uint8_t mask) const {
        return x < 0 || y < 0 || x >= width_ || y >= height_ ||
            (cells_[std::size_t(y) * width_ + std::size_t(x)] & mask) != 0;
    }
private:
    CollisionGrid(uint32_t map, uint32_t revision, uint32_t width, uint32_t height, std::vector<uint8_t> cells)
        : map_(map), revision_(revision), width_(width), height_(height), cells_(std::move(cells)) {}
    uint32_t map_, revision_, width_, height_;
    const std::vector<uint8_t> cells_;
};
struct CollisionView { std::shared_ptr<const CollisionGrid> grid; };
enum class Status { Accepted, InvalidInput, InvalidStart, CapExceeded, StalePlan };
class SweepResult;
class MovePlan {
public:
    MovePlan() = default;
    Point From() const { return from; }
    Point Target() const { return target; }
    uint64_t Credit() const { return credit; }
    bool Valid() const { return valid; }
private:
    Point from, target;
    uint64_t credit = 0;
    bool valid = false;
    MovePlan(Point a, Point b, uint64_t c) : from(a), target(b), credit(c), valid(true) {}
    friend MovePlan PlanMove(Point,Point,uint64_t);
    friend SweepResult SweepAabb(const CollisionView&,const MovePlan&,uint8_t,uint32_t);
    friend Status CommitMove(const CollisionView&,uint64_t&,Point&,const MovePlan&,const SweepResult&,uint8_t);
};
class SweepResult {
public:
    SweepResult() = default;
    Status GetStatus() const { return status; }
    Point Position() const { return point; }
    uint64_t PathUnits() const { return pathUnits; }
    uint32_t Visited() const { return visited; }
    bool Hit() const { return hit; }
    Point FirstEnd() const { return firstEnd; }
    bool SecondSegment() const { return secondSegment; }
    bool PrecisionStopped() const { return precisionStopped; }
private:
    MovePlan plan;
    uint8_t mask = 0;
    friend SweepResult SweepAabb(const CollisionView&,const MovePlan&,uint8_t,uint32_t);
    friend Status CommitMove(const CollisionView&,uint64_t&,Point&,const MovePlan&,const SweepResult&,uint8_t);
    Status status = Status::InvalidInput;
    Point point;
    uint64_t pathUnits = 0;
    uint32_t visited = 0;
    bool hit = false;
    Point firstEnd;
    bool secondSegment = false;
    bool precisionStopped = false;
    std::shared_ptr<const CollisionGrid> grid;
};

namespace detail {
inline uint64_t Abs(int64_t v) { return uint64_t(v < 0 ? -v : v); }
inline bool Coordinate(Point p) {
    constexpr int64_t bound = int64_t(kMaxDimension) * kScale + kMaxStep;
    return p.x >= -kMaxStep && p.y >= -kMaxStep && p.x <= bound && p.y <= bound;
}
inline uint64_t CeilLength(Point a, Point b) {
    const uint64_t x = Abs(b.x - a.x), y = Abs(b.y - a.y);
    const uint64_t n = x*x + y*y;
    uint64_t low = 0, high = x + y;
    while (low < high) {
        const uint64_t m = low + (high - low) / 2;
        if (m*m >= n) high = m; else low = m + 1;
    }
    return low;
}
inline int64_t FloorCell(int64_t v) { return v >= 0 ? v/kScale : -((-v + kScale - 1)/kScale); }
struct Ratio { int64_t n = 0, d = 1; };
// Public entry points first bound coordinates to [-480,262624] and a
// segment to 480 units. All slab numerators are at most 2*263104 and
// denominators at most 480; signed cross products fit far below INT64_MAX.
inline bool Less(Ratio a, Ratio b) { return a.n*b.d < b.n*a.d; }
inline bool Equal(Ratio a, Ratio b) { return a.n*b.d == b.n*a.d; }
struct Hit { bool hit = false; Ratio time{1,1}; uint8_t axes = 0; };
// Open rectangle interiors: touching a face, then moving parallel/away, is legal.
inline Hit RectHit(Point from, Point to, int64_t left, int64_t top, int64_t right, int64_t bottom) {
    Ratio enter{-1,1}, exit{2,1}; uint8_t axes = 0;
    const int64_t origin[2] = {from.x, from.y}, delta[2] = {to.x-from.x, to.y-from.y};
    const int64_t lo[2] = {left,top}, hi[2] = {right,bottom};
    for (unsigned axis = 0; axis != 2; ++axis) {
        if (delta[axis] == 0) {
            if (origin[axis] <= lo[axis] || origin[axis] >= hi[axis]) return {};
            continue;
        }
        Ratio entryRatio, exitRatio;
        if (delta[axis] > 0) {
            entryRatio = {lo[axis]-origin[axis],delta[axis]}; exitRatio = {hi[axis]-origin[axis],delta[axis]};
        } else {
            entryRatio = {origin[axis]-hi[axis],-delta[axis]}; exitRatio = {origin[axis]-lo[axis],-delta[axis]};
        }
        if (Less(enter,entryRatio)) { enter=entryRatio; axes=uint8_t(1u<<axis); }
        else if (Equal(enter,entryRatio)) axes=uint8_t(axes | (1u<<axis));
        if (Less(exitRatio,exit)) exit=exitRatio;
    }
    if (!Less(enter,exit) || !Less({0,1},exit) || !Less(enter,{1,1})) return {};
    if (Less(enter,{0,1})) enter={0,1};
    return {true,enter,axes};
}
inline bool Stand(const CollisionGrid& g, Point p, uint8_t mask) {
    if (!Coordinate(p)) return false;
    for (int64_t y=FloorCell(p.y-kRadius); y<=FloorCell(p.y+kRadius); ++y)
        for (int64_t x=FloorCell(p.x-kRadius); x<=FloorCell(p.x+kRadius); ++x)
            if (g.Blocked(x,y,mask) && p.x > x*kScale-kRadius && p.x < (x+1)*kScale+kRadius &&
                p.y > y*kScale-kRadius && p.y < (y+1)*kScale+kRadius) return false;
    return true;
}
inline bool Segment(const CollisionGrid& g, Point a, Point b, uint8_t mask,
                    uint32_t cap, uint32_t& visited, Hit& closest) {
    const int64_t x0=FloorCell(std::min(a.x,b.x)-kRadius), x1=FloorCell(std::max(a.x,b.x)+kRadius);
    const int64_t y0=FloorCell(std::min(a.y,b.y)-kRadius), y1=FloorCell(std::max(a.y,b.y)+kRadius);
    const uint64_t count=uint64_t(x1-x0+1)*uint64_t(y1-y0+1);
    if (count > cap-visited) return false;
    for (int64_t y=y0;y<=y1;++y) for (int64_t x=x0;x<=x1;++x) {
        ++visited;
        if (!g.Blocked(x,y,mask)) continue;
        const Hit h=RectHit(a,b,x*kScale-kRadius,y*kScale-kRadius,(x+1)*kScale+kRadius,(y+1)*kScale+kRadius);
        if (!h.hit) continue;
        if (!closest.hit || Less(h.time,closest.time)) closest=h;
        else if (Equal(h.time,closest.time)) closest.axes=uint8_t(closest.axes|h.axes);
    }
    return true;
}
inline Point BeforeContact(Point a, Point b, Hit h) {
    const int64_t dx=b.x-a.x,dy=b.y-a.y;
    Point p{a.x+dx*h.time.n/h.time.d,a.y+dy*h.time.n/h.time.d};
    if ((h.axes&1) && p.x!=a.x) p.x+=dx>0?-1:1;
    if ((h.axes&2) && p.y!=a.y) p.y+=dy>0?-1:1;
    return p;
}
} // namespace detail

inline bool CanStand(const CollisionView& v, Point p, uint8_t mask=kPlayer) {
    return v.grid && mask && !(mask & ~uint8_t(kPlayer|kMonster)) && detail::Stand(*v.grid,p,mask);
}
// Caller owns elapsed-time replenishment. This plan is immutable and cannot
// create credit. Integer truncation is toward the starting point.
inline MovePlan PlanMove(Point from, Point requested, uint64_t creditUnits) {
    if (!detail::Coordinate(from) || !detail::Coordinate(requested) || creditUnits>uint64_t(kMaxStep)) return {};
    const uint64_t length=detail::CeilLength(from,requested);
    Point target=requested;
    if (length>creditUnits) {
        target.x=from.x+(requested.x-from.x)*int64_t(creditUnits)/int64_t(length);
        target.y=from.y+(requested.y-from.y)*int64_t(creditUnits)/int64_t(length);
    }
    return MovePlan(from,target,creditUnits);
}
inline SweepResult SweepAabb(const CollisionView& view, const MovePlan& plan,
                            uint8_t mask=kPlayer, uint32_t visitCap=kMaxVisits) {
    SweepResult out; out.point=plan.from; out.firstEnd=plan.from; out.grid=view.grid; out.plan=plan; out.mask=mask;
    if (!view.grid || !plan.valid || !mask || (mask & ~uint8_t(kPlayer|kMonster)) ||
        visitCap>kMaxVisits || !detail::Coordinate(plan.from) || !detail::Coordinate(plan.target) ||
        plan.credit>uint64_t(kMaxStep) || detail::CeilLength(plan.from,plan.target)>plan.credit) return out;
    if (!detail::Stand(*view.grid,plan.from,mask)) { out.status=Status::InvalidStart; return out; }
    Point a=plan.from,b=plan.target; uint64_t length=0;
    for (unsigned segment=0;segment!=2;++segment) {
        detail::Hit hit;
        if (!detail::Segment(*view.grid,a,b,mask,visitCap,out.visited,hit)) {
            out.status=Status::CapExceeded; out.point=plan.from; out.pathUnits=0; return out;
        }
        Point finish=hit.hit?detail::BeforeContact(a,b,hit):b;
        // Component quantization can change the line's slope near another corner.
        // Verify the actual integer segment, not only its endpoint. A precision
        // stop is conservative: keep this segment at a and only try the already
        // selected free axis below. Every verification consumes the same cap.
        if (hit.hit && finish!=a) {
            detail::Hit rounded;
            if (!detail::Segment(*view.grid,a,finish,mask,visitCap,out.visited,rounded)) {
                out.status=Status::CapExceeded; out.point=plan.from; out.pathUnits=0; return out;
            }
            if (rounded.hit) { finish=a; out.precisionStopped=true; }
        }
        if (!detail::Stand(*view.grid,finish,mask)) return out;
        length+=detail::CeilLength(a,finish);
        if (length>plan.credit) return out;
        out.point=finish; out.hit=out.hit||hit.hit;
        if (segment==0) out.firstEnd=finish;
        else out.secondSegment=true;
        if (!hit.hit || hit.axes==3 || segment==1) break;
        a=finish;
        if (hit.axes&1) b.x=finish.x;
        if (hit.axes&2) b.y=finish.y;
        if (a==b) break;
    }
    out.status=Status::Accepted; out.pathUnits=length; return out;
}
// Transactional check: caller's credit and origin must still be the planned
// values. No state changes on any refusal, including capacity exhaustion.
inline Status CommitMove(const CollisionView& view, uint64_t& credit, Point& point, const MovePlan& plan, const SweepResult& result, uint8_t mask=kPlayer) {
    if (!plan.valid || point!=plan.from || credit!=plan.credit) return Status::StalePlan;
    if (!view.grid || result.grid!=view.grid || result.mask!=mask ||
        result.plan.from!=plan.from || result.plan.target!=plan.target ||
        result.plan.credit!=plan.credit || result.plan.valid!=plan.valid) return Status::StalePlan;
    if (result.status!=Status::Accepted) return result.status;
    if (result.pathUnits>credit || !detail::Coordinate(result.point)) return Status::InvalidInput;
    point=result.point; credit-=result.pathUnits; return Status::Accepted;
}
} // namespace TerrainCollision
