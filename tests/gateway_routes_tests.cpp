#include "GatewayRoutes.h"
#include "GatewayStartup.h"

#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>

using namespace mmo::services;

static unsigned checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) throw std::runtime_error( \
    std::string("line ") + std::to_string(__LINE__) + ": " #condition); } while (false)

static GatewayRoutesConfig Config()
{
    GatewayRoutesConfig config;
    config.requestNamespaceHi = UINT64_C(0xfedcba9876543210);
    return config;
}
static ControlRegion Region(uint64_t number = 3) { return {UINT64_C(0x8123456789abcdef), 2, number}; }
static ResolveRegionResult Reply(uint64_t epoch = 1, uint64_t sequence = 10, ControlRegion region = Region())
{
    ResolveRegionResult reply;
    reply.region = region;
    reply.ownerNode = UINT64_C(0xf123456789abcdef);
    reply.ownerBoot = UINT64_C(0xe123456789abcdef);
    reply.ownerEpoch = epoch;
    reply.committedSequence = sequence;
    ServiceEndpoint endpoint;
    endpoint.family = 4; endpoint.port = 9001;
    endpoint.address[0] = 127; endpoint.address[3] = 1;
    reply.endpoint = endpoint; reply.ready = true;
    reply.leaseRemainingMs = 1000; reply.proofRemainingMs = 400;
    return reply;
}
static GatewayResolveTicket Begin(GatewayRoutes& routes, uint64_t now, ControlRegion region = Region())
{
    const auto result = routes.BeginResolve(region, now);
    CHECK(result.status == GatewayRouteStatus::Ok && result.ticket);
    CHECK(result.ticket->region.world == region.world && result.ticket->region.map == region.map &&
          result.ticket->region.region == region.region && result.ticket->startedAtMs == now);
    return *result.ticket;
}
static GatewayRoute Cached(GatewayRoutes& routes, uint64_t now, ControlRegion region = Region())
{
    const auto result = routes.Find(region, now);
    CHECK(result.status == GatewayRouteStatus::Ok && result.route);
    return *result.route;
}

static void ConservativeDeadlineAndClock()
{
    GatewayRoutes routes(Config());
    const auto request = Begin(routes, 100);
    CHECK(request.id.hi == Config().requestNamespaceHi && request.id.lo == 1);
    CHECK(routes.AcceptResolve(request.id, Reply(), 200) == GatewayRouteStatus::Ok);
    const auto route = Cached(routes, 200);
    CHECK(route.expiresAtMs == 475); // START100 + min(1000,400) - margin25
    CHECK(route.ownerNode == UINT64_C(0xf123456789abcdef));
    CHECK(route.ownerBoot == UINT64_C(0xe123456789abcdef) && route.region.world == Region().world);
    CHECK(Cached(routes, 474).revision == route.revision);
    CHECK(routes.Find(Region(), 475).status == GatewayRouteStatus::Miss);
    CHECK(routes.RegionCount() == 1); // expiration retains rollback protection
    CHECK(routes.Find(Region(), 474).status == GatewayRouteStatus::ClockRegression);
    CHECK(routes.BeginResolve(Region(), 474).status == GatewayRouteStatus::ClockRegression);

    auto delayed = Begin(routes, 500);
    CHECK(routes.AcceptResolve(delayed.id, Reply(), 875) == GatewayRouteStatus::Expired);
    CHECK(routes.Find(Region(), 875).status == GatewayRouteStatus::Miss);
    CHECK(routes.AcceptResolve(delayed.id, Reply(), 876) == GatewayRouteStatus::UnknownRequest);
    auto tiny = Begin(routes, 900);
    auto reply = Reply(); reply.proofRemainingMs = 25;
    CHECK(routes.AcceptResolve(tiny.id, reply, 900) == GatewayRouteStatus::Expired);

    const auto pending = Begin(routes, 1000);
    CHECK(routes.AcceptResolve(pending.id, Reply(), 999) == GatewayRouteStatus::ClockRegression);
    CHECK(routes.PendingCount() == 1);
    CHECK(routes.AcceptResolve(pending.id, Reply(), 1000) == GatewayRouteStatus::Ok);
}

static void CorrelationAndCompleteProof()
{
    GatewayRoutes routes(Config());
    const auto pending = Begin(routes, 0);
    auto unknown = pending.id; ++unknown.hi;
    CHECK(routes.AcceptResolve(unknown, Reply(), 1) == GatewayRouteStatus::UnknownRequest);
    unknown = pending.id; ++unknown.lo;
    CHECK(routes.AcceptResolve(unknown, Reply(), 2) == GatewayRouteStatus::UnknownRequest);
    CHECK(routes.PendingCount() == 1);
    CHECK(routes.AcceptResolve(pending.id, Reply(1, 10, Region(4)), 3) == GatewayRouteStatus::RegionMismatch);
    CHECK(routes.PendingCount() == 0 && routes.Find(Region(), 3).status == GatewayRouteStatus::Miss);
    for (unsigned mutation = 0; mutation < 12; ++mutation)
    {
        const auto request = Begin(routes, 10 + mutation);
        auto reply = Reply();
        switch (mutation)
        {
        case 0: reply.ownerNode.reset(); break;
        case 1: reply.ownerBoot = 0; break;
        case 2: reply.ownerEpoch = 0; break;
        case 3: reply.committedSequence.reset(); break;
        case 4: reply.endpoint.reset(); break;
        case 5: reply.endpoint->port = 0; break;
        case 6: reply.ready = false; break;
        case 7: reply.leaseRemainingMs = 0; break;
        case 8: reply.proofRemainingMs.reset(); break;
        case 9: reply.status = WireStatus::RetryLater; break; // forbidden success fields
        case 10: reply.status = static_cast<WireStatus>(65535); break;
        case 11: reply.endpoint->address[0] = 239; break;
        }
        CHECK(routes.AcceptResolve(request.id, reply, 10 + mutation) == GatewayRouteStatus::InvalidInput);
        CHECK(routes.Find(Region(), 10 + mutation).status == GatewayRouteStatus::Miss);
    }
}

static void ReorderingAndDurableWatermarks()
{
    GatewayRoutes routes(Config());
    const auto older = Begin(routes, 0);
    const auto newer = Begin(routes, 1);
    auto next = Reply(2, 20); next.ownerBoot = 72; next.endpoint->port = 9002;
    CHECK(routes.AcceptResolve(newer.id, next, 2) == GatewayRouteStatus::Ok);
    const auto installed = Cached(routes, 2);
    CHECK(routes.AcceptResolve(older.id, Reply(), 3) == GatewayRouteStatus::EpochRegression);
    CHECK(Cached(routes, 3).revision == installed.revision);

    const auto rollback = Begin(routes, 4);
    auto stale = next; stale.committedSequence = 19;
    CHECK(routes.AcceptResolve(rollback.id, stale, 5) == GatewayRouteStatus::SequenceRegression);
    CHECK(Cached(routes, 5).committedSequence == 20);
    CHECK(routes.Find(Region(), installed.expiresAtMs).status == GatewayRouteStatus::Miss);
    const auto afterExpiry = Begin(routes, 400);
    CHECK(routes.AcceptResolve(afterExpiry.id, Reply(), 401) == GatewayRouteStatus::EpochRegression);

    // A higher epoch proves old authority obsolete even if its state regresses.
    const auto badTakeover = Begin(routes, 402);
    auto regressed = Reply(3, 19); regressed.ownerBoot = 73;
    CHECK(routes.AcceptResolve(badTakeover.id, regressed, 403) == GatewayRouteStatus::SequenceRegression);
    CHECK(routes.Find(Region(), 403).status == GatewayRouteStatus::Miss);
    const auto zombie = Begin(routes, 404);
    CHECK(routes.AcceptResolve(zombie.id, next, 405) == GatewayRouteStatus::EpochRegression);
    const auto recovered = Begin(routes, 406);
    regressed.committedSequence = 20;
    CHECK(routes.AcceptResolve(recovered.id, regressed, 407) == GatewayRouteStatus::Ok);
    CHECK(Cached(routes, 407).ownerEpoch == 3);
}

static void ConflictsAndInvalidationTokens()
{
    for (unsigned mutation = 0; mutation < 3; ++mutation)
    {
        GatewayRoutes routes(Config());
        auto first = Begin(routes, 0);
        CHECK(routes.AcceptResolve(first.id, Reply(), 1) == GatewayRouteStatus::Ok);
        const auto original = Cached(routes, 1);
        const auto conflict = Begin(routes, 2);
        auto reply = Reply();
        if (mutation == 0) reply.ownerNode = 33;
        if (mutation == 1) reply.ownerBoot = 44;
        if (mutation == 2) reply.endpoint->port = 9002;
        CHECK(routes.AcceptResolve(conflict.id, reply, 3) == GatewayRouteStatus::Conflict);
        CHECK(routes.Find(Region(), 3).status == GatewayRouteStatus::Miss);
        const auto retry = Begin(routes, 4);
        CHECK(routes.AcceptResolve(retry.id, Reply(), 5) == GatewayRouteStatus::Ok);
        CHECK(Cached(routes, 5).revision != original.revision);
    }
    for (const auto target : {WireStatus::NotOwner, WireStatus::StaleEpoch, WireStatus::ExpiredLease})
    {
        GatewayRoutes routes(Config());
        const auto first = Begin(routes, 0);
        CHECK(routes.AcceptResolve(first.id, Reply(), 1) == GatewayRouteStatus::Ok);
        const auto old = Cached(routes, 1);
        const auto inFlight = Begin(routes, 2);
        CHECK(routes.Invalidate(old, target, 3) == GatewayRouteStatus::Ok);
        CHECK(routes.Find(Region(), 3).status == GatewayRouteStatus::Miss);
        CHECK(routes.AcceptResolve(inFlight.id, Reply(), 4) == GatewayRouteStatus::Superseded);
        const auto fresh = Begin(routes, 5);
        auto replacement = Reply(2, 11); replacement.ownerBoot = 201;
        CHECK(routes.AcceptResolve(fresh.id, replacement, 6) == GatewayRouteStatus::Ok);
        const auto current = Cached(routes, 6);
        CHECK(routes.Invalidate(old, target, 7) == GatewayRouteStatus::Ignored);
        CHECK(Cached(routes, 7).revision == current.revision);
        CHECK(routes.Invalidate(current, WireStatus::RetryLater, 8) == GatewayRouteStatus::Ignored);
        CHECK(Cached(routes, 8).revision == current.revision);
    }
}

static void LocalTransportInvalidation()
{
    GatewayRoutes routes(Config());
    const auto first = Begin(routes, 100);
    CHECK(routes.AcceptResolve(first.id, Reply(), 101) == GatewayRouteStatus::Ok);
    const auto original = Cached(routes, 101);
    const auto pending = Begin(routes, 102);
    CHECK(routes.InvalidateTransport(original, 103) == GatewayRouteStatus::Ok);
    CHECK(routes.Find(Region(), 103).status == GatewayRouteStatus::Miss);
    CHECK(routes.InvalidateTransport(original, 103) == GatewayRouteStatus::Ignored);
    CHECK(routes.AcceptResolve(pending.id, Reply(), 104) == GatewayRouteStatus::Superseded);
    const auto retry = Begin(routes, 105);
    CHECK(routes.AcceptResolve(retry.id, Reply(), 106) == GatewayRouteStatus::Ok);
    const auto restored = Cached(routes, 106);
    CHECK(restored.revision != original.revision);
    CHECK(routes.InvalidateTransport(original, 107) == GatewayRouteStatus::Ignored);
    CHECK(Cached(routes, 107).revision == restored.revision);

    // Same-owner proof refresh still produces a new attempt token. A delayed
    // failure belongs only to the exact connection attempt that observed it.
    const auto refresh = Begin(routes, 108);
    CHECK(routes.AcceptResolve(refresh.id, Reply(1, 11), 109) == GatewayRouteStatus::Ok);
    const auto refreshed = Cached(routes, 109);
    CHECK(refreshed.revision != restored.revision && refreshed.ownerEpoch == restored.ownerEpoch);
    CHECK(routes.InvalidateTransport(restored, 110) == GatewayRouteStatus::Ignored);
    CHECK(Cached(routes, 110).revision == refreshed.revision);

    const auto takeover = Begin(routes, 111);
    auto replacement = Reply(2, 12); replacement.ownerBoot = 201;
    CHECK(routes.AcceptResolve(takeover.id, replacement, 112) == GatewayRouteStatus::Ok);
    const auto current = Cached(routes, 112);
    CHECK(routes.InvalidateTransport(refreshed, 113) == GatewayRouteStatus::Ignored);
    CHECK(Cached(routes, 113).revision == current.revision);

    auto unknown = current; unknown.region = Region(99);
    CHECK(routes.InvalidateTransport(unknown, 114) == GatewayRouteStatus::Ignored);
    unknown = current; ++unknown.revision;
    CHECK(routes.InvalidateTransport(unknown, 115) == GatewayRouteStatus::Ignored);
    CHECK(routes.InvalidateTransport(current, 114) == GatewayRouteStatus::ClockRegression);
    CHECK(Cached(routes, 115).revision == current.revision);
    CHECK(routes.InvalidateTransport(current, current.expiresAtMs) == GatewayRouteStatus::Ignored);
    CHECK(routes.Find(Region(), current.expiresAtMs).status == GatewayRouteStatus::Miss);
    const auto afterExpiry = Begin(routes, current.expiresAtMs);
    CHECK(routes.AcceptResolve(afterExpiry.id, replacement, current.expiresAtMs + 1) == GatewayRouteStatus::Ok);
    CHECK(Cached(routes, current.expiresAtMs + 1).ownerEpoch == 2);
}

static void LocalUnknownAbandonsWithoutChangingAuthority()
{
    GatewayRoutes routes(Config());
    const auto first = Begin(routes, 100);
    CHECK(routes.AcceptResolve(first.id, Reply(2, 20), 101) == GatewayRouteStatus::Ok);
    const auto original = Cached(routes, 101);
    const auto unknown = Begin(routes, 102);
    auto badId = unknown.id; ++badId.hi;
    CHECK(routes.AbandonResolve(badId, 103) == GatewayRouteStatus::UnknownRequest);
    CHECK(routes.PendingCount() == 1);
    CHECK(routes.AbandonResolve(unknown.id, 102) == GatewayRouteStatus::ClockRegression);
    CHECK(routes.AbandonResolve(unknown.id, 104) == GatewayRouteStatus::Ok);
    CHECK(routes.PendingCount() == 0);
    CHECK(Cached(routes, 104).revision == original.revision);
    CHECK(Cached(routes, 104).expiresAtMs == original.expiresAtMs);
    CHECK(routes.AcceptResolve(unknown.id, Reply(99, 999), 105) == GatewayRouteStatus::UnknownRequest);
    CHECK(Cached(routes, 105).expiresAtMs == original.expiresAtMs);
    const auto rollback = Begin(routes, 106);
    CHECK(routes.AcceptResolve(rollback.id, Reply(), 107) == GatewayRouteStatus::EpochRegression);
    const auto lateUnknown = Begin(routes, 108);
    CHECK(routes.AbandonResolve(lateUnknown.id, original.expiresAtMs) == GatewayRouteStatus::Ok);
    CHECK(routes.Find(Region(), original.expiresAtMs).status == GatewayRouteStatus::Miss);
    const auto expired = Begin(routes, 1000);
    const auto expiredAt = 1000 + Config().requestTimeoutMs;
    CHECK(routes.AbandonResolve(expired.id, expiredAt) == GatewayRouteStatus::Expired);
    CHECK(routes.AbandonResolve(expired.id, expiredAt) == GatewayRouteStatus::UnknownRequest);
    CHECK(routes.Find(Region(), expiredAt).status == GatewayRouteStatus::Miss);
}

static void UnusableTakeoverStillInvalidatesOldAuthority()
{
    GatewayRoutes routes(Config());
    const auto first = Begin(routes, 0);
    CHECK(routes.AcceptResolve(first.id, Reply(), 1) == GatewayRouteStatus::Ok);
    const auto regressed = Begin(routes, 2);
    auto replacement = Reply(2, 9);
    CHECK(routes.AcceptResolve(regressed.id, replacement, 3) == GatewayRouteStatus::SequenceRegression);
    CHECK(routes.Find(Region(), 3).status == GatewayRouteStatus::Miss);
    const auto zombie = Begin(routes, 4);
    CHECK(routes.AcceptResolve(zombie.id, Reply(), 5) == GatewayRouteStatus::EpochRegression);
    replacement.committedSequence = 10;
    const auto recovered = Begin(routes, 6);
    CHECK(routes.AcceptResolve(recovered.id, replacement, 7) == GatewayRouteStatus::Ok);
    const auto noTimeLeft = Begin(routes, 8);
    auto expired = Reply(3, 11); expired.proofRemainingMs = 1;
    CHECK(routes.AcceptResolve(noTimeLeft.id, expired, 9) == GatewayRouteStatus::Expired);
    CHECK(routes.Find(Region(), 9).status == GatewayRouteStatus::Miss);
    const auto old = Begin(routes, 10);
    CHECK(routes.AcceptResolve(old.id, replacement, 11) == GatewayRouteStatus::EpochRegression);
}

static void RefusalsDoNotEraseNewerRoutes()
{
    GatewayRoutes routes(Config());
    const auto first = Begin(routes, 0);
    CHECK(routes.AcceptResolve(first.id, Reply(), 1) == GatewayRouteStatus::Ok);
    const auto failed = Begin(routes, 2);
    const auto replacement = Begin(routes, 3);
    auto changed = Reply(2, 11); changed.ownerBoot = 201;
    CHECK(routes.AcceptResolve(replacement.id, changed, 4) == GatewayRouteStatus::Ok);
    ResolveRegionResult refused; refused.region = Region(); refused.status = WireStatus::RetryLater;
    CHECK(routes.AcceptResolve(failed.id, refused, 5) == GatewayRouteStatus::Rejected);
    CHECK(Cached(routes, 5).ownerEpoch == 2);
    const auto currentFailed = Begin(routes, 6);
    const auto tooEarly = Begin(routes, 7);
    CHECK(routes.AcceptResolve(currentFailed.id, refused, 8) == GatewayRouteStatus::Rejected);
    CHECK(routes.Find(Region(), 8).status == GatewayRouteStatus::Miss);
    CHECK(routes.AcceptResolve(tooEarly.id, changed, 9) == GatewayRouteStatus::Superseded);
}

static void RefusalsFenceOlderSuccessWithoutActiveRoute()
{
    {
        GatewayRoutes routes(Config());
        const auto older = Begin(routes, 100);
        const auto newer = Begin(routes, 101);
        ResolveRegionResult refused; refused.region = Region(); refused.status = WireStatus::RetryLater;
        CHECK(routes.AcceptResolve(newer.id, refused, 102) == GatewayRouteStatus::Rejected);
        CHECK(routes.AcceptResolve(older.id, Reply(), 103) == GatewayRouteStatus::Superseded);
        CHECK(routes.Find(Region(), 103).status == GatewayRouteStatus::Miss);
        const auto fresh = Begin(routes, 104);
        CHECK(routes.AcceptResolve(fresh.id, Reply(), 105) == GatewayRouteStatus::Ok);
    }
    {
        GatewayRoutes routes(Config());
        const auto first = Begin(routes, 0);
        CHECK(routes.AcceptResolve(first.id, Reply(), 1) == GatewayRouteStatus::Ok);
        const auto older = Begin(routes, 200);
        const auto newer = Begin(routes, 201);
        ResolveRegionResult refused; refused.region = Region(); refused.status = WireStatus::NotFound;
        // Original route expires at375 while the two lookup RPCs remain valid.
        CHECK(routes.AcceptResolve(newer.id, refused, 375) == GatewayRouteStatus::Rejected);
        CHECK(routes.AcceptResolve(older.id, Reply(), 376) == GatewayRouteStatus::Superseded);
        CHECK(routes.Find(Region(), 376).status == GatewayRouteStatus::Miss);
        const auto fresh = Begin(routes, 377);
        CHECK(routes.AcceptResolve(fresh.id, Reply(), 378) == GatewayRouteStatus::Ok);
    }
}

static void BoundsExpiryAndOverflow()
{
    for (unsigned mutation = 0; mutation < 5; ++mutation)
    {
        auto config = Config();
        switch (mutation)
        {
        case 0: config.requestNamespaceHi = 0; break;
        case 1: config.initialRequestSequence = 0; break;
        case 2: config.maxPending = 0; break;
        case 3: config.maxRegions = 0; break;
        case 4: config.requestTimeoutMs = 0; break;
        }
        bool rejected = false;
        try { static_cast<void>(GatewayRoutes(config)); }
        catch (const std::invalid_argument&) { rejected = true; }
        CHECK(rejected);
    }
    auto config = Config(); config.maxPending = 1; config.maxRegions = 1; config.requestTimeoutMs = 100;
    GatewayRoutes routes(config);
    CHECK(routes.BeginResolve({0, 1, 1}, 0).status == GatewayRouteStatus::InvalidInput);
    const auto pending = Begin(routes, 0);
    CHECK(routes.BeginResolve(Region(), 1).status == GatewayRouteStatus::Overloaded);
    CHECK(routes.AcceptResolve(pending.id, Reply(), 100) == GatewayRouteStatus::Expired);
    CHECK(routes.PendingCount() == 0 && routes.RegionCount() == 1);
    CHECK(routes.BeginResolve(Region(4), 100).status == GatewayRouteStatus::Overloaded);
    const auto retry = Begin(routes, 100);
    CHECK(retry.id.lo == 2);
    CHECK(routes.AcceptResolve(retry.id, Reply(), 101) == GatewayRouteStatus::Ok);
    CHECK(routes.Find(Region(), 475).status == GatewayRouteStatus::Miss);
    CHECK(routes.BeginResolve(Region(4), 475).status == GatewayRouteStatus::Overloaded);

    config = Config(); config.initialRequestSequence = (std::numeric_limits<uint64_t>::max)();
    GatewayRoutes exhausted(config);
    const auto last = Begin(exhausted, 0);
    CHECK(last.id.lo == (std::numeric_limits<uint64_t>::max)());
    CHECK(exhausted.BeginResolve(Region(), 1).status == GatewayRouteStatus::RequestIdExhausted);
    CHECK(exhausted.AcceptResolve(last.id, Reply(), 2) == GatewayRouteStatus::Ok);
    CHECK(exhausted.BeginResolve(Region(), 3).status == GatewayRouteStatus::RequestIdExhausted);

    GatewayRoutes overflow(Config());
    const uint64_t maximum = (std::numeric_limits<uint64_t>::max)();
    CHECK(overflow.BeginResolve(Region(), maximum - 100).status == GatewayRouteStatus::ArithmeticOverflow);
    CHECK(overflow.PendingCount() == 0 && overflow.RegionCount() == 0);
    auto shortConfig = Config(); shortConfig.requestTimeoutMs = 1; shortConfig.safetyMarginMs = 0;
    GatewayRoutes ttlOverflow(shortConfig);
    const auto nearEnd = Begin(ttlOverflow, maximum - 2);
    CHECK(ttlOverflow.AcceptResolve(nearEnd.id, Reply(), maximum - 2) == GatewayRouteStatus::ArithmeticOverflow);
    CHECK(ttlOverflow.Find(Region(), maximum - 2).status == GatewayRouteStatus::Miss);
}

static void StartupDeadline()
{
    using State = GatewayStartup::State;
    GatewayStartup timely(1000);
    CHECK(timely.Observe(false, 0) == State::Pending);
    CHECK(timely.Observe(true, 999) == State::Ready);
    CHECK(timely.Observe(false, 1000) == State::Ready); // later outage is not startup failure
    CHECK(timely.Observe(true, 2000) == State::Ready);

    GatewayStartup boundary(1000);
    CHECK(boundary.Observe(false, 999) == State::Pending);
    CHECK(boundary.Observe(true, 1000) == State::TimedOut); // ready and expiry in same poll
    CHECK(boundary.Observe(true, 1001) == State::TimedOut);

    GatewayStartup late(1000);
    CHECK(late.Observe(true, 1001) == State::TimedOut); // first poll delayed beyond budget
    GatewayStartup missing(1000);
    CHECK(missing.Observe(false, 1000) == State::TimedOut);
    CHECK(missing.Observe(true, 1001) == State::TimedOut);
}

int main()
{
    try
    {
        StartupDeadline();
        ConservativeDeadlineAndClock();
        CorrelationAndCompleteProof();
        ReorderingAndDurableWatermarks();
        ConflictsAndInvalidationTokens();
        LocalTransportInvalidation();
        LocalUnknownAbandonsWithoutChangingAuthority();
        UnusableTakeoverStillInvalidatesOldAuthority();
        RefusalsDoNotEraseNewerRoutes();
        RefusalsFenceOlderSuccessWithoutActiveRoute();
        BoundsExpiryAndOverflow();
        std::printf("gateway_routes_tests: %u checks passed (routing state only; no proxy/HA)\n", checks);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "gateway_routes_tests: %s\n", error.what());
        return 1;
    }
}
