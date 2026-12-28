#pragma once
#include "CollisionRules.h"
#include "MovementRules.h"
#include <algorithm>
#include <cmath>
#include <cstdint>

// Isolated adapter; no packet, server, or client path is enabled by this header.
// The caller owns actor/session/world authority and serializes the whole call.
// Enforce speed profile is [1/8,30] tiles/s: smaller quarter-second
// credit caps cannot guarantee progress in every integer direction. Off/null still use legacy.
namespace CollisionMovement {
enum class Mode { Off, Shadow, Enforce };
enum class Reason {
    NotEvaluated, Accepted, DeadReset, ClockRollbackReset, InvalidInput,
    InvalidBudget, NeedsCanonicalOrigin, InvalidStart, Capacity, StalePlan
};
struct Observation {
    bool accepted = false;
    Reason reason = Reason::NotEvaluated;
    TerrainCollision::Status sweepStatus = TerrainCollision::Status::InvalidInput;
    bool terrainHit = false;
    bool precisionStopped = false;
    std::uint32_t scanVisits = 0;
    std::uint64_t chargedUnits = 0;
};
struct Result {
    bool accepted = false;
    bool usedLegacy = false;
    bool shadowEvaluated = false;
    Observation collision;
    float collisionX = 0, collisionY = 0;
    MovementRules::Budget collisionBudget;
};

namespace detail {
inline bool Canonical(float value) {
    const double units = static_cast<double>(value) * TerrainCollision::kScale;
    return std::trunc(units) == units;
}
inline Observation Enforce(const TerrainCollision::CollisionView& view,
        MovementRules::Budget& budget, float& x, float& y, float requestedX, float requestedY,
        std::uint64_t now, std::int32_t hp, float speed, float minX, float minY,
        float maxX, float maxY, std::uint8_t mask, std::uint32_t visitCap) {
    Observation out;
    if (hp <= 0) { budget.Reset(now); out.reason=Reason::DeadReset; return out; }
    if (!view.grid || !std::isfinite(x) || !std::isfinite(y) ||
        !std::isfinite(requestedX) || !std::isfinite(requestedY) ||
        !std::isfinite(speed) || speed < 0.125f || speed > 30 ||
        !std::isfinite(minX) || !std::isfinite(minY) ||
        !std::isfinite(maxX) || !std::isfinite(maxY) ||
        minX > maxX || minY > maxY || minX < 0 || minY < 0 ||
        maxX > static_cast<float>(view.grid->Width()) ||
        maxY > static_cast<float>(view.grid->Height()) ||
        !mask || (mask & ~std::uint8_t(TerrainCollision::kPlayer|TerrainCollision::kMonster)) ||
        visitCap > TerrainCollision::kMaxVisits) {
        out.reason=Reason::InvalidInput; return out;
    }
    if (x < minX || y < minY || x > maxX || y > maxY) {
        out.reason=Reason::InvalidStart; return out;
    }
    // Never snap an ordinary movement origin. Activation/placement recovery is
    // a separate authoritative operation, followed by a generation transition.
    if (!Canonical(x) || !Canonical(y)) {
        out.reason=Reason::NeedsCanonicalOrigin; return out;
    }
    if (now < budget.updatedAt) {
        budget.Reset(now); out.reason=Reason::ClockRollbackReset; return out;
    }
    if (!std::isfinite(budget.distance) || budget.distance < 0) {
        out.reason=Reason::InvalidBudget; return out;
    }
    // The same replenishment expression/order as legacy Move, calculated on a
    // local transaction. All later refusals leave the original budget intact.
    const std::uint64_t elapsed=std::min<std::uint64_t>(now-budget.updatedAt,250);
    const double limit=static_cast<double>(speed)*0.25;
    const double available=std::min(limit,budget.distance+static_cast<double>(speed)*elapsed/1000.0);
    const auto units=static_cast<std::uint64_t>(std::floor(available*TerrainCollision::kScale));
    const TerrainCollision::Point from{
        static_cast<std::int64_t>(static_cast<double>(x)*TerrainCollision::kScale),
        static_cast<std::int64_t>(static_cast<double>(y)*TerrainCollision::kScale)};
    // Bounds can be noncanonical. Intersect them with the fixed-point lattice
    // before rounding a request, so rounding cannot cross a caller's boundary.
    const auto lowX=static_cast<std::int64_t>(std::ceil(static_cast<double>(minX)*TerrainCollision::kScale));
    const auto lowY=static_cast<std::int64_t>(std::ceil(static_cast<double>(minY)*TerrainCollision::kScale));
    const auto highX=static_cast<std::int64_t>(std::floor(static_cast<double>(maxX)*TerrainCollision::kScale));
    const auto highY=static_cast<std::int64_t>(std::floor(static_cast<double>(maxY)*TerrainCollision::kScale));
    if (lowX>highX || lowY>highY) { out.reason=Reason::InvalidInput; return out; }
    const double targetX=std::max(minX,std::min(maxX,requestedX));
    const double targetY=std::max(minY,std::min(maxY,requestedY));
    const TerrainCollision::Point target{
        std::max(lowX,std::min(highX,static_cast<std::int64_t>(std::round(targetX*TerrainCollision::kScale)))),
        std::max(lowY,std::min(highY,static_cast<std::int64_t>(std::round(targetY*TerrainCollision::kScale))))};
    const auto plan=TerrainCollision::PlanMove(from,target,units);
    const auto sweep=TerrainCollision::SweepAabb(view,plan,mask,visitCap);
    out.sweepStatus=sweep.GetStatus(); out.terrainHit=sweep.Hit();
    out.precisionStopped=sweep.PrecisionStopped(); out.scanVisits=sweep.Visited();
    auto position=from; auto remainingUnits=units;
    const auto status=TerrainCollision::CommitMove(view,remainingUnits,position,plan,sweep,mask);
    if (status!=TerrainCollision::Status::Accepted) {
        switch (status) {
        case TerrainCollision::Status::InvalidStart: out.reason=Reason::InvalidStart; break;
        case TerrainCollision::Status::CapExceeded: out.reason=Reason::Capacity; break;
        case TerrainCollision::Status::StalePlan: out.reason=Reason::StalePlan; break;
        default: out.reason=Reason::InvalidInput; break;
        }
        return out;
    }
    const double cost=static_cast<double>(sweep.PathUnits())/TerrainCollision::kScale;
    if (cost>available) { out.reason=Reason::InvalidBudget; return out; }
    x=static_cast<float>(static_cast<double>(position.x)/TerrainCollision::kScale);
    y=static_cast<float>(static_cast<double>(position.y)/TerrainCollision::kScale);
    budget.updatedAt=now;
    // Keep the sub-1/64 remainder. Repeated packets at one timestamp cannot
    // create another whole unit, and discarded/recreated credit cannot accrue.
    budget.distance=std::max(0.0,available-cost);
    out.chargedUnits=sweep.PathUnits(); out.accepted=true; out.reason=Reason::Accepted;
    return out;
}
} // namespace detail

inline Result Move(Mode mode, const TerrainCollision::CollisionView* view,
        MovementRules::Budget& budget, float& x, float& y, float requestedX, float requestedY,
        std::uint64_t now, std::int32_t hp, float speed, float minX, float minY,
        float maxX, float maxY, std::uint8_t mask=TerrainCollision::kPlayer,
        std::uint32_t visitCap=TerrainCollision::kMaxVisits) {
    Result out; out.collisionX=x; out.collisionY=y; out.collisionBudget=budget;
    if (mode==Mode::Off || !view || !view->grid) {
        out.usedLegacy=true;
        out.accepted=MovementRules::Move(budget,x,y,requestedX,requestedY,now,hp,speed,minX,minY,maxX,maxY);
        return out;
    }
    if (mode==Mode::Shadow) {
        out.shadowEvaluated=true;
        out.collision=detail::Enforce(*view,out.collisionBudget,out.collisionX,out.collisionY,
            requestedX,requestedY,now,hp,speed,minX,minY,maxX,maxY,mask,visitCap);
        out.usedLegacy=true;
        out.accepted=MovementRules::Move(budget,x,y,requestedX,requestedY,now,hp,speed,minX,minY,maxX,maxY);
        return out;
    }
    if (mode!=Mode::Enforce) { out.collision.reason=Reason::InvalidInput; return out; }
    out.collision=detail::Enforce(*view,budget,x,y,requestedX,requestedY,now,hp,speed,minX,minY,maxX,maxY,mask,visitCap);
    out.accepted=out.collision.accepted;
    out.collisionX=x; out.collisionY=y; out.collisionBudget=budget;
    return out;
}
} // namespace CollisionMovement
