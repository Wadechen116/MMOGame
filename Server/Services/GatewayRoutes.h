#pragma once

#include "ControlCodec.h"

#include <limits>
#include <map>
#include <optional>
#include <tuple>

namespace mmo::services {

struct GatewayRequestId { uint64_t hi = 0, lo = 0; };

struct GatewayRoutesConfig {
    // Trusted unique namespace for this cache's lifetime, changed on restart.
    uint64_t requestNamespaceHi = 0;
    uint64_t initialRequestSequence = 1;
    std::size_t maxPending = 32, maxRegions = 1024;
    uint32_t requestTimeoutMs = 3000, safetyMarginMs = 25;
};

enum class GatewayRouteStatus {
    Ok, Miss, InvalidInput, ClockRegression, Overloaded, RequestIdExhausted,
    ArithmeticOverflow, UnknownRequest, RegionMismatch, Rejected, Expired,
    EpochRegression, SequenceRegression, Conflict, Superseded, Ignored
};

struct GatewayResolveTicket {
    GatewayRequestId id;
    ControlRegion region;
    uint64_t startedAtMs = 0;
};
struct GatewayBeginResult {
    GatewayRouteStatus status = GatewayRouteStatus::InvalidInput;
    std::optional<GatewayResolveTicket> ticket;
};
struct GatewayRoute {
    ControlRegion region;
    uint64_t ownerNode = 0, ownerBoot = 0, ownerEpoch = 0, committedSequence = 0;
    ServiceEndpoint endpoint;
    uint64_t expiresAtMs = 0;
    // Unique within this cache; pass the attempted route back to Invalidate.
    uint64_t revision = 0;
};
struct GatewayLookupResult {
    GatewayRouteStatus status = GatewayRouteStatus::Miss;
    std::optional<GatewayRoute> route;
};

// Routing state only: no sockets, authentication, clock, thread or background
// work. One owner supplies nondecreasing LOCAL monotonic milliseconds on every
// call. AcceptResolve requires a decoded response from an authenticated Registry;
// it cannot establish that trust or replace target-side authority fencing.
//
// maxRegions includes inactive epoch/sequence watermarks. They are deliberately
// not evicted: forgetting a watermark would permit a later delayed rollback.
// Capacity exhaustion is explicit Overloaded; size for the deployment's regions.
class GatewayRoutes {
public:
    explicit GatewayRoutes(GatewayRoutesConfig config) : config_(config), nextRequest_(config.initialRequestSequence)
    {
        if (!config.requestNamespaceHi || !config.initialRequestSequence || !config.maxPending ||
            !config.maxRegions || !config.requestTimeoutMs)
            throw std::invalid_argument("gateway routes: nonzero namespace, sequence, capacities and timeout required");
    }

    // Call at request START, before enqueue/send. Retries of the same RPC retain
    // its ticket and start time; do not call BeginResolve to reset its deadline.
    GatewayBeginResult BeginResolve(const ControlRegion& region, uint64_t startedAtMs)
    {
        if (!control_codec_detail::ValidRegion(region)) return {GatewayRouteStatus::InvalidInput, std::nullopt};
        if (!AdvanceTime(startedAtMs)) return {GatewayRouteStatus::ClockRegression, std::nullopt};
        Prune(startedAtMs);
        if (exhausted_) return {GatewayRouteStatus::RequestIdExhausted, std::nullopt};
        if (pending_.size() >= config_.maxPending ||
            (regions_.find(region) == regions_.end() && regions_.size() >= config_.maxRegions))
            return {GatewayRouteStatus::Overloaded, std::nullopt};
        if (AddOverflows(startedAtMs, config_.requestTimeoutMs))
            return {GatewayRouteStatus::ArithmeticOverflow, std::nullopt};
        auto& state = regions_[region];
        const GatewayResolveTicket ticket{{config_.requestNamespaceHi, nextRequest_}, region, startedAtMs};
        pending_.emplace(nextRequest_, Pending{ticket, startedAtMs + config_.requestTimeoutMs,
            state.active ? state.active->revision : 0});
        lastIssued_ = nextRequest_;
        if (nextRequest_ == (std::numeric_limits<uint64_t>::max)()) exhausted_ = true;
        else ++nextRequest_;
        return {GatewayRouteStatus::Ok, ticket};
    }

    // A local unknown outcome consumes only its ticket. It proves nothing about
    // authority: preserve the route's original expiry and all rollback fences.
    GatewayRouteStatus AbandonResolve(const GatewayRequestId& id, uint64_t nowMs)
    {
        if (!AdvanceTime(nowMs)) return GatewayRouteStatus::ClockRegression;
        if (id.hi != config_.requestNamespaceHi || !id.lo)
        {
            Prune(nowMs);
            return GatewayRouteStatus::UnknownRequest;
        }
        const auto found = pending_.find(id.lo);
        if (found == pending_.end())
        {
            Prune(nowMs);
            return GatewayRouteStatus::UnknownRequest;
        }
        const bool expired = nowMs >= found->second.deadlineMs;
        pending_.erase(found);
        Prune(nowMs);
        return expired ? GatewayRouteStatus::Expired : GatewayRouteStatus::Ok;
    }

    // Any correlated response consumes its pending ticket, including refusals
    // and malformed replies. Unknown/mismatched IDs cannot alter a route.
    GatewayRouteStatus AcceptResolve(const GatewayRequestId& id, const ResolveRegionResult& response, uint64_t receivedAtMs)
    {
        if (!AdvanceTime(receivedAtMs)) return GatewayRouteStatus::ClockRegression;
        if (id.hi != config_.requestNamespaceHi || !id.lo)
        {
            Prune(receivedAtMs);
            return GatewayRouteStatus::UnknownRequest;
        }
        const auto found = pending_.find(id.lo);
        if (found == pending_.end())
        {
            Prune(receivedAtMs);
            return GatewayRouteStatus::UnknownRequest;
        }
        const Pending pending = found->second;
        pending_.erase(found);
        Prune(receivedAtMs);
        if (receivedAtMs >= pending.deadlineMs) return GatewayRouteStatus::Expired;
        if (!SameRegion(response.region, pending.ticket.region)) return GatewayRouteStatus::RegionMismatch;
        if (!control_codec_detail::Valid(response)) return GatewayRouteStatus::InvalidInput;
        auto& state = regions_.at(pending.ticket.region);
        if (id.lo <= state.blockedThrough) return GatewayRouteStatus::Superseded;
        if (response.status != WireStatus::Ok)
        {
            // An older failed lookup must not erase a route installed meanwhile.
            // A fresh refusal also fences older in-flight success when there
            // is no cached route (including one that expired while waiting).
            if (!state.active || state.active->revision == pending.observedRevision) BlockCurrent(state);
            return GatewayRouteStatus::Rejected;
        }

        const uint64_t epoch = *response.ownerEpoch, sequence = *response.committedSequence;
        if (epoch < state.epoch) return GatewayRouteStatus::EpochRegression;
        const bool replacement = epoch > state.epoch;
        if (!replacement && (!SameIdentity(state, response) || !SameEndpoint(state.endpoint, *response.endpoint)))
        {
            BlockCurrent(state);
            return GatewayRouteStatus::Conflict;
        }
        if (replacement)
        {
            // Even an unusable new-owner reply invalidates the old authority.
            // Keep the prior durable sequence floor across epochs.
            state.epoch = epoch;
            state.node = *response.ownerNode;
            state.boot = *response.ownerBoot;
            state.endpoint = *response.endpoint;
            state.active.reset();
        }
        if (sequence < state.sequence) return GatewayRouteStatus::SequenceRegression;
        state.sequence = sequence;
        const uint32_t remaining = (std::min)(*response.leaseRemainingMs, *response.proofRemainingMs);
        if (remaining <= config_.safetyMarginMs) return GatewayRouteStatus::Expired;
        const uint64_t duration = remaining - config_.safetyMarginMs;
        if (AddOverflows(pending.ticket.startedAtMs, duration)) return GatewayRouteStatus::ArithmeticOverflow;
        const uint64_t expiresAt = pending.ticket.startedAtMs + duration;
        if (receivedAtMs >= expiresAt) return GatewayRouteStatus::Expired;
        state.active = GatewayRoute{pending.ticket.region, state.node, state.boot, epoch, sequence,
            state.endpoint, expiresAt, id.lo};
        return GatewayRouteStatus::Ok;
    }

    GatewayLookupResult Find(const ControlRegion& region, uint64_t nowMs)
    {
        if (!control_codec_detail::ValidRegion(region)) return {GatewayRouteStatus::InvalidInput, std::nullopt};
        if (!AdvanceTime(nowMs)) return {GatewayRouteStatus::ClockRegression, std::nullopt};
        Prune(nowMs);
        const auto found = regions_.find(region);
        if (found == regions_.end() || !found->second.active) return {GatewayRouteStatus::Miss, std::nullopt};
        return {GatewayRouteStatus::Ok, found->second.active};
    }

    // Call with the exact route used by the failed target operation. A delayed
    // error for an older revision never clears a replacement route. Invalidation
    // also blocks every already-issued lookup from resurrecting that route;
    // obtaining a route again requires a fresh BeginResolve.
    GatewayRouteStatus Invalidate(const GatewayRoute& attempted, WireStatus targetStatus, uint64_t nowMs)
    {
        if (!AdvanceTime(nowMs)) return GatewayRouteStatus::ClockRegression;
        Prune(nowMs);
        if (targetStatus != WireStatus::NotOwner && targetStatus != WireStatus::StaleEpoch &&
            targetStatus != WireStatus::ExpiredLease) return GatewayRouteStatus::Ignored;
        return InvalidateCurrent(attempted);
    }

    // A local TCP failure is not evidence of a DB lease error. It nevertheless
    // requires a fresh lookup for this exact attempted revision; do not invent
    // a WireStatus or erase a route installed after that local connect began.
    GatewayRouteStatus InvalidateTransport(const GatewayRoute& attempted, uint64_t nowMs)
    {
        if (!AdvanceTime(nowMs)) return GatewayRouteStatus::ClockRegression;
        Prune(nowMs);
        return InvalidateCurrent(attempted);
    }

    std::size_t PendingCount() const { return pending_.size(); }
    std::size_t RegionCount() const { return regions_.size(); }

private:
    GatewayRouteStatus InvalidateCurrent(const GatewayRoute& attempted)
    {
        const auto found = regions_.find(attempted.region);
        if (found == regions_.end() || !found->second.active) return GatewayRouteStatus::Ignored;
        auto& state = found->second;
        const auto& current = *state.active;
        if (!attempted.revision || current.revision != attempted.revision || current.ownerNode != attempted.ownerNode ||
            current.ownerBoot != attempted.ownerBoot || current.ownerEpoch != attempted.ownerEpoch)
            return GatewayRouteStatus::Ignored;
        BlockCurrent(state);
        return GatewayRouteStatus::Ok;
    }

    struct RegionLess {
        bool operator()(const ControlRegion& a, const ControlRegion& b) const
        { return std::tie(a.world, a.map, a.region) < std::tie(b.world, b.map, b.region); }
    };
    struct State {
        uint64_t epoch = 0, sequence = 0, node = 0, boot = 0, blockedThrough = 0;
        ServiceEndpoint endpoint;
        std::optional<GatewayRoute> active;
    };
    struct Pending {
        GatewayResolveTicket ticket;
        uint64_t deadlineMs = 0, observedRevision = 0;
    };
    static bool SameRegion(const ControlRegion& a, const ControlRegion& b)
    { return a.world == b.world && a.map == b.map && a.region == b.region; }
    static bool SameEndpoint(const ServiceEndpoint& a, const ServiceEndpoint& b)
    { return a.family == b.family && a.port == b.port && a.address == b.address; }
    static bool SameIdentity(const State& state, const ResolveRegionResult& response)
    { return state.node == *response.ownerNode && state.boot == *response.ownerBoot; }
    static bool AddOverflows(uint64_t a, uint64_t b)
    { return b > (std::numeric_limits<uint64_t>::max)() - a; }
    bool AdvanceTime(uint64_t now)
    {
        if (now < lastNowMs_) return false;
        lastNowMs_ = now;
        return true;
    }
    void BlockCurrent(State& state)
    {
        state.active.reset();
        state.blockedThrough = lastIssued_;
    }
    void Prune(uint64_t now)
    {
        for (auto it = pending_.begin(); it != pending_.end();)
            if (it->second.deadlineMs <= now) it = pending_.erase(it);
            else ++it;
        for (auto& item : regions_)
            if (item.second.active && item.second.active->expiresAtMs <= now) item.second.active.reset();
    }

    GatewayRoutesConfig config_;
    uint64_t nextRequest_ = 1, lastIssued_ = 0, lastNowMs_ = 0;
    bool exhausted_ = false;
    std::map<ControlRegion, State, RegionLess> regions_;
    std::map<uint64_t, Pending> pending_;
};

} // namespace mmo::services
