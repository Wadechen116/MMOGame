#include "GatewayControlSource.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <vector>

namespace mmo::services {
namespace {
using Clock = RegistryControlClient::Clock;
using Deadline = RegistryControlClient::Deadline;
constexpr uint64_t MaxCounter = UINT64_C(0x7fffffffffffffff);
uint64_t NowMs()
{ return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()); }
bool SameRegion(const ControlRegion& a,const ControlRegion& b)
{ return a.world==b.world && a.map==b.map && a.region==b.region; }
bool SameId(const GatewayRequestId& a,const GatewayRequestId& b) { return a.hi==b.hi && a.lo==b.lo; }
uint64_t AddSaturated(uint64_t a,uint64_t b)
{ return b>(std::numeric_limits<uint64_t>::max)()-a ? (std::numeric_limits<uint64_t>::max)() : a+b; }
bool ValidRegion(const ControlRegion& region)
{ return region.world && region.world<=MaxCounter && region.map && region.map<=65535 && region.region && region.region<=MaxCounter; }
std::optional<Deadline> FromMilliseconds(uint64_t value)
{
    const auto maximum=std::chrono::duration_cast<std::chrono::milliseconds>(Deadline::max().time_since_epoch()).count();
    if (maximum<0 || value>static_cast<uint64_t>(maximum)) return std::nullopt;
    return Deadline(std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(static_cast<int64_t>(value))));
}
ResolveRegionResult Refuse(const ControlRegion& region)
{ ResolveRegionResult result; result.status=WireStatus::RetryLater; result.region=region; return result; }
bool DefinitiveRefusal(WireStatus status)
{ return status!=WireStatus::Ok && status!=WireStatus::RetryLater && status!=WireStatus::Overloaded; }
GatewayRoutesConfig RouteConfig(const GatewayControlSourceConfig& config)
{
    GatewayRoutesConfig result;
    result.requestNamespaceHi=config.routeRequestNamespaceHi;
    result.maxPending=32; result.maxRegions=config.maxRegions;
    result.requestTimeoutMs=config.resolveTimeoutMs; result.safetyMarginMs=config.routeSafetyMarginMs;
    return result;
}
} // namespace

struct GatewayControlSource::Impl {
    struct Job { GatewayResolveTicket ticket; Deadline deadline; };
    struct Completion { GatewayResolveTicket ticket; ResolveRegionResult result; bool authenticated; };
    struct RegionState {
        ControlRegion region;
        uint64_t nextLookupAfter=0,inFlightExpires=0;
        std::optional<GatewayRequestId> inFlight;
    };

    explicit Impl(Config settings):config(std::move(settings)),routes(RouteConfig(config))
    {
        if (config.registry.registration.role!=ControlRole::Gateway ||
            !control_codec_detail::Valid(config.registry.registration) ||
            !ValidRegion(config.region) || !config.routeRequestNamespaceHi ||
            config.routeRequestNamespaceHi==config.registry.requestNamespaceHi ||
            !config.startupWaitMs || !config.heartbeatIntervalMs || !config.heartbeatRetryMs ||
            !config.heartbeatFailAfterMs || !config.resolveTimeoutMs ||
            !config.maxQueued || config.maxQueued>32 || !config.maxResults || config.maxResults>32 ||
            !config.maxRegions || config.maxRegions>1024)
            throw std::invalid_argument("invalid Gateway control source configuration");
        startupDeadline=Clock::now()+std::chrono::milliseconds(config.startupWaitMs);
        regions.reserve(config.maxRegions);
        regions.push_back({config.region,0,0,std::nullopt});
        worker=std::thread([this] { Run(); });
    }
    ~Impl() { Stop(); }

    void RequestStop()
    {
        // R-53 audit: publish under the mutex like Terminal(); otherwise the worker can miss this notify
        // and sleep until its wait_until deadline (delay only, never a hang).
        { std::lock_guard<std::mutex> lock(mutex); stopping.store(true); }
        changed.notify_all();
    }
    void Stop()
    {
        RequestStop();
        if (worker.joinable()) worker.join();
    }
    void Terminal(bool refused)
    {
        std::lock_guard<std::mutex> lock(mutex);
        stats.revoked=stats.revoked || refused;
        stats.registered=false; stats.heartbeatConfirmed=false;
        stats.freshnessReferenceMs.reset();
        stopping.store(true);
        changed.notify_all();
    }
    GatewayControlSourceStats Snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto result=stats; result.queued=jobs.size(); result.results=results.size();
        return result;
    }
    void Complete(const Job& job,ResolveRegionResult value,bool authenticated=false)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping.load()) return;
        if (results.size()>=config.maxResults) { ++stats.droppedResults; return; }
        results.push_back({job.ticket,std::move(value),authenticated});
        stats.peakResults=(std::max)(stats.peakResults,results.size());
    }
    void ExpireQueued()
    {
        for (std::size_t count=0;count<config.maxQueued;++count)
        {
            std::optional<Job> expired;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (jobs.empty() || jobs.front().deadline>Clock::now()) return;
                expired=jobs.front(); jobs.pop_front();
            }
            Complete(*expired,Refuse(expired->ticket.region));
        }
    }
    void WaitUntil(Deadline until,bool wakeForJobs)
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!jobs.empty()) until=(std::min)(until,jobs.front().deadline);
        changed.wait_until(lock,until,[&] { return stopping.load() || (wakeForJobs && !jobs.empty()); });
    }
    void Run()
    {
        try { RunClient(); }
        catch (...) { Terminal(true); } // fixed configuration/provider boundary, no exception text escapes
        std::lock_guard<std::mutex> lock(mutex);
        stats.stopped=true; stats.registered=false; stats.heartbeatConfirmed=false;
        stats.freshnessReferenceMs.reset();
    }
    void RunClient()
    {
        RegistryControlClient client(config.registry); // owns all TLS operations on this worker
        bool registered=false,confirmed=false;
        uint64_t epoch=0,counter=1;
        std::optional<uint64_t> healthReference;
        std::optional<mmo::services::Heartbeat> pendingHeartbeat;
        auto nextRegister=Clock::now(); auto nextHeartbeat=Clock::now();
        while (!stopping.load())
        {
            ExpireQueued();
            const auto now=Clock::now(); const auto nowMs=NowMs();
            if (!confirmed && now>=startupDeadline) { Terminal(false); break; }
            if (confirmed && (!healthReference || *healthReference>nowMs ||
                nowMs-*healthReference>=config.heartbeatFailAfterMs)) { Terminal(true); break; }
            if (!registered)
            {
                if (now<nextRegister) { WaitUntil((std::min)(nextRegister,startupDeadline),false); continue; }
                { std::lock_guard<std::mutex> lock(mutex); ++stats.registerAttempts; }
                const auto result=client.Register(startupDeadline);
                if (stopping.load()) break;
                if (result.status==WireStatus::Ok)
                {
                    epoch=*result.registrationEpoch; registered=true; nextHeartbeat=Clock::now();
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!stopping.load()) { stats.registered=true; stats.registrationEpoch=epoch; }
                }
                else if (DefinitiveRefusal(result.status)) { Terminal(true); break; }
                else nextRegister=Clock::now()+std::chrono::milliseconds(config.heartbeatRetryMs);
                continue;
            }
            if (now>=nextHeartbeat)
            {
                if (!pendingHeartbeat) pendingHeartbeat=mmo::services::Heartbeat{epoch,counter,0,0,0,true,false};
                { std::lock_guard<std::mutex> lock(mutex); ++stats.heartbeatAttempts; }
                auto deadline=confirmed ? Deadline::max() : startupDeadline;
                if (confirmed && healthReference)
                {
                    const auto healthDeadline=FromMilliseconds(AddSaturated(*healthReference,config.heartbeatFailAfterMs));
                    if (!healthDeadline) { Terminal(true); break; }
                    deadline=(std::min)(deadline,*healthDeadline);
                }
                const auto result=client.Heartbeat(*pendingHeartbeat,deadline);
                if (stopping.load()) break;
                if (result.status==WireStatus::Ok)
                {
                    const auto reference=client.LastHeartbeatFreshnessReferenceMs();
                    const uint64_t after=NowMs();
                    if (!reference || *reference>after) { Terminal(true); break; }
                    if (confirmed && after-*reference>=config.heartbeatFailAfterMs) { Terminal(true); break; }
                    const bool fresh=after-*reference<config.heartbeatFailAfterMs;
                    if (fresh)
                    {
                        healthReference=healthReference ? (std::max)(*healthReference,*reference) : *reference;
                        confirmed=true;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        if (!stopping.load())
                        {
                            stats.heartbeatCounter=pendingHeartbeat->counter;
                            stats.heartbeatConfirmed=confirmed;
                            stats.freshnessReferenceMs=healthReference;
                        }
                    }
                    pendingHeartbeat.reset();
                    if (counter==MaxCounter) { Terminal(true); break; }
                    ++counter;
                    // A replayed Ok does not move the heartbeat schedule into
                    // the future. If its origin is old, send a NEW counter next.
                    const auto origin=FromMilliseconds(AddSaturated(*reference,config.heartbeatIntervalMs));
                    nextHeartbeat=origin ? (std::max)(Clock::now(),*origin) : Clock::now();
                }
                else if (DefinitiveRefusal(result.status)) { Terminal(true); break; }
                else nextHeartbeat=Clock::now()+std::chrono::milliseconds((std::min)(config.heartbeatIntervalMs,config.heartbeatRetryMs));
                continue;
            }
            std::optional<Job> job;
            if (confirmed && !pendingHeartbeat)
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (!jobs.empty()) { job=jobs.front(); jobs.pop_front(); }
            }
            if (job)
            {
                const auto margin=std::chrono::milliseconds((std::min)(uint32_t{50},config.heartbeatIntervalMs/4));
                auto deadline=(std::min)(job->deadline,nextHeartbeat-margin);
                if (healthReference)
                {
                    const auto healthDeadline=FromMilliseconds(AddSaturated(*healthReference,config.heartbeatFailAfterMs));
                    if (!healthDeadline) { Terminal(true); break; }
                    deadline=(std::min)(deadline,*healthDeadline);
                }
                if (deadline<=Clock::now()+std::chrono::milliseconds(2))
                {
                    Complete(*job,Refuse(job->ticket.region));
                    nextHeartbeat=Clock::now();
                    continue;
                }
                { std::lock_guard<std::mutex> lock(mutex); ++stats.resolveAttempts; }
                auto result=client.Resolve(ResolveRegion{job->ticket.region},deadline);
                if (stopping.load()) break;
                const bool authenticated=client.LastResolveAuthenticated();
                if (client.IsRefused() || result.status==WireStatus::Unauthorized || result.status==WireStatus::StaleEpoch)
                { Terminal(true); break; }
                // A definitive failure from reconnect/registration belongs to
                // this Gateway. A verified Resolve refusal can be map-local.
                if (!authenticated && DefinitiveRefusal(result.status)) { Terminal(true); break; }
                Complete(*job,std::move(result),authenticated);
                continue;
            }
            auto until=confirmed ? nextHeartbeat : (std::min)(nextHeartbeat,startupDeadline);
            if (confirmed && healthReference)
            {
                const auto healthDeadline=FromMilliseconds(AddSaturated(*healthReference,config.heartbeatFailAfterMs));
                if (!healthDeadline) { Terminal(true); break; }
                until=(std::min)(until,*healthDeadline);
            }
            WaitUntil(until,confirmed && !pendingHeartbeat);
        }
        client.Close(); // never called by data IO/Stop on another thread
    }

    bool Advance(uint64_t now)
    {
        if (ioClockSeen && now<lastIoNow) { ioRefused=true; Terminal(true); return false; }
        ioClockSeen=true; lastIoNow=now;
        return true;
    }
    bool Healthy(const GatewayControlSourceStats& state,uint64_t now)
    {
        if (ioRefused || stopping.load() || state.revoked || state.stopped || !state.registered ||
            !state.heartbeatConfirmed || !state.freshnessReferenceMs) return false;
        // A concurrent worker can publish a start a fraction after the caller
        // sampled `now`; wait for the next IO poll instead of minting freshness.
        if (*state.freshnessReferenceMs>now) return false;
        if (now-*state.freshnessReferenceMs>=config.heartbeatFailAfterMs)
        { ioRefused=true; Terminal(true); return false; }
        return true;
    }
    void Poll(uint64_t now)
    {
        if (!Advance(now)) return;
        std::deque<Completion> ready;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (std::size_t n=0;n<config.maxResults && !results.empty();++n)
            { ready.push_back(std::move(results.front())); results.pop_front(); }
        }
        auto state=Snapshot();
        const bool healthy=Healthy(state,now);
        for (auto& completion:ready)
        {
            auto* tracked=Tracked(completion.ticket.region);
            if (!tracked || !tracked->inFlight || !SameId(*tracked->inFlight,completion.ticket.id)) continue;
            tracked->inFlight.reset();
            if (healthy)
            {
                const auto status=completion.authenticated
                    ? routes.AcceptResolve(completion.ticket.id,completion.result,now)
                    : routes.AbandonResolve(completion.ticket.id,now);
                tracked->nextLookupAfter=AddSaturated(now,config.heartbeatRetryMs);
                if (completion.authenticated && status==GatewayRouteStatus::Ok)
                {
                    const auto route=routes.Find(tracked->region,now);
                    if (route.route)
                        tracked->nextLookupAfter=AddSaturated(now,(std::min)(uint64_t{config.heartbeatRetryMs},
                            (std::max)(uint64_t{1},(route.route->expiresAtMs-now)/2)));
                }
            }
            else routes.AbandonResolve(completion.ticket.id,now);
        }
        if (!healthy) return;
        // Refresh live routes first, then misses, with a rotating start so a
        // saturated queue cannot permanently starve a tracked region. Fences
        // remain in both tables even when a route expires or is refused.
        const auto count=regions.size();
        std::vector<std::optional<GatewayRoute>> cached;
        cached.reserve(count);
        for (auto& tracked:regions) {
            Expire(tracked,now);
            cached.push_back(routes.Find(tracked.region,now).route);
        }
        for (unsigned pass=0;pass<2;++pass)
            for (std::size_t offset=0;offset<count;++offset) {
                const auto index=(refreshCursor+offset)%count;
                if (cached[index].has_value()!=(pass==0)) continue;
                Schedule(regions[index],cached[index],now);
            }
        refreshCursor=(refreshCursor+1)%count;
    }
    RegionState* Tracked(const ControlRegion& region)
    {
        for (auto& tracked:regions) if (SameRegion(tracked.region,region)) return &tracked;
        return nullptr;
    }
    void Expire(RegionState& tracked,uint64_t now)
    {
        if (tracked.inFlight && now>=tracked.inFlightExpires) {
            routes.AbandonResolve(*tracked.inFlight,now);
            tracked.inFlight.reset();
            tracked.nextLookupAfter=AddSaturated(now,config.heartbeatRetryMs);
        }
    }
    void Schedule(RegionState& tracked,const std::optional<GatewayRoute>& route,uint64_t now)
    {
        if (tracked.inFlight || now<tracked.nextLookupAfter) return;
        const auto& cached=route;
        if (cached && cached->expiresAtMs-now>config.refreshLeadMs) return;
        const auto deadlineMs=AddSaturated(now,config.resolveTimeoutMs);
        const auto deadline=FromMilliseconds(deadlineMs);
        if (!deadline) { ioRefused=true; Terminal(true); return; }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (jobs.size()>=config.maxQueued) { ++stats.lookupOverloads; return; }
        }
        const auto begun=routes.BeginResolve(tracked.region,now);
        if (!begun.ticket) { std::lock_guard<std::mutex> lock(mutex); ++stats.lookupOverloads; return; }
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (stopping.load()) return;
            jobs.push_back({*begun.ticket,*deadline});
            stats.peakQueued=(std::max)(stats.peakQueued,jobs.size());
        }
        tracked.inFlight=begun.ticket->id; tracked.inFlightExpires=deadlineMs;
        changed.notify_one();
    }
    std::optional<GatewayRoute> Lookup(const ControlRegion& region,uint64_t now)
    {
        if (!ValidRegion(region) || !Advance(now) || !Healthy(Snapshot(),now)) return std::nullopt;
        auto* tracked=Tracked(region);
        if (!tracked) {
            if (regions.size()>=config.maxRegions) {
                std::lock_guard<std::mutex> lock(mutex); ++stats.lookupOverloads;
                return std::nullopt;
            }
            // Reserve the non-evictable watermark slot even if the shared
            // worker queue is currently full. Poll will retry without an RPC
            // on the IO owner, and cannot displace an existing region.
            regions.push_back({region,0,0,std::nullopt});
            tracked=&regions.back();
        }
        Expire(*tracked,now);
        const auto cached=routes.Find(region,now).route;
        Schedule(*tracked,cached,now);
        return cached;
    }
    void TransportFailed(const GatewayRoute& route,uint64_t now)
    {
        if (!ValidRegion(route.region) || !Advance(now)) return;
        auto* tracked=Tracked(route.region);
        if (tracked && routes.InvalidateTransport(route,now)==GatewayRouteStatus::Ok) tracked->nextLookupAfter=now;
    }

    Config config;
    GatewayRoutes routes;
    std::thread worker;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::atomic<bool> stopping{false};
    GatewayControlSourceStats stats;
    std::deque<Job> jobs;
    std::deque<Completion> results;
    Deadline startupDeadline;
    bool ioClockSeen=false,ioRefused=false;
    uint64_t lastIoNow=0;
    std::vector<RegionState> regions; // IO-owner only; includes inactive fences
    std::size_t refreshCursor=0;
};

GatewayControlSource::GatewayControlSource(Config config):impl_(std::make_unique<Impl>(std::move(config))) {}
GatewayControlSource::~GatewayControlSource()=default;
void GatewayControlSource::Poll(uint64_t now) { impl_->Poll(now); }
std::optional<GatewayRoute> GatewayControlSource::Lookup(uint64_t now) { return impl_->Lookup(impl_->config.region,now); }
std::optional<GatewayRoute> GatewayControlSource::Lookup(const ControlRegion& region,uint64_t now) { return impl_->Lookup(region,now); }
void GatewayControlSource::TransportFailed(const GatewayRoute& route,uint64_t now) { impl_->TransportFailed(route,now); }
bool GatewayControlSource::IsRefused() const { return impl_->ioRefused || impl_->Snapshot().revoked; }
bool GatewayControlSource::IsControlReady(uint64_t now) { return impl_->Advance(now) && impl_->Healthy(impl_->Snapshot(),now); }
void GatewayControlSource::RequestStop() { impl_->RequestStop(); }
GatewayControlSourceStats GatewayControlSource::GetStats() const
{
    auto result=impl_->Snapshot();
    result.trackedRegions=impl_->regions.size();
    for (const auto& tracked:impl_->regions) if (tracked.inFlight) ++result.pendingResolves;
    return result;
}
void GatewayControlSource::Stop() { impl_->Stop(); }

} // namespace mmo::services
