#include "RegistrationGate.h"

#include "Platform.h"

#include "CharacterLease.h"  // RandomBootId

#include <algorithm>
#include <cctype>
#include <chrono>

namespace mmo::core {

namespace {
uint64_t SteadyMs()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

RegResult Call(const std::function<RegResult()>& f)
{
    try { return f(); }
    catch (const std::exception& e) { return {RegStatus::RetryLater, std::string("transport: ") + e.what()}; }
    catch (...) { return {RegStatus::RetryLater, "transport failure"}; }
}
} // namespace

bool UsableAdvertiseIp(const std::string& ip)
{
    if (ip.empty() || ip.size() > 45) return false;
    if (ip.find(':') == std::string::npos) {  // IPv4 dotted quad, no leading zeros
        int parts = 0;
        size_t i = 0;
        bool nonzero = false;
        while (i <= ip.size()) {
            size_t j = i;
            while (j < ip.size() && ip[j] >= '0' && ip[j] <= '9') ++j;
            if (j == i || j - i > 3 || (j - i > 1 && ip[i] == '0')) return false;
            const int v = std::stoi(ip.substr(i, j - i));
            if (v > 255) return false;
            nonzero = nonzero || v != 0;
            ++parts;
            if (j == ip.size()) break;
            if (ip[j] != '.') return false;
            i = j + 1;
        }
        return parts == 4 && nonzero;
    }
    // IPv6 (hex groups, at most one "::"; no zone id, no embedded IPv4). The unspecified address is refused.
    const size_t dc = ip.find("::");
    if (dc != std::string::npos && ip.find("::", dc + 1) != std::string::npos) return false;
    int groups = 0;
    bool nonzero = false;
    size_t i = 0;
    while (i < ip.size()) {
        if (ip[i] == ':') {
            if (i == dc || i == dc + 1) { ++i; continue; }
            if (i == 0 || i + 1 == ip.size()) return false;
            ++i;
            continue;
        }
        size_t j = i;
        while (j < ip.size() && std::isxdigit(static_cast<unsigned char>(ip[j]))) {
            nonzero = nonzero || ip[j] != '0';
            ++j;
        }
        if (j == i || j - i > 4) return false;
        if (j < ip.size() && ip[j] != ':') return false;
        ++groups;
        i = j;
    }
    if (dc == std::string::npos ? groups != 8 : groups > 7) return false;
    return nonzero;
}

GateClock SteadyGateClock()
{
    GateClock c;
    c.nowMs = SteadyMs;
    c.sleepMs = [](uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
    return c;
}

StartupRegistration RegisterAtStartup(IMapRegistrar* registrar, const StartupParams& p, const GateClock& clock)
{
    StartupRegistration out;
    if (!registrar) {
        out.boot = p.bootId ? p.bootId : RandomBootId();
        out.detail = "standalone";
        return out;
    }
    if (p.bootId == 0 || p.bootId > kMaxBootId || p.node == 0) {
        out.exitCode = kExitBadArguments;
        out.detail = p.node == 0 ? "node id must be nonzero" : "a registered Map process needs --boot-id 1..2^63-1";
        return out;
    }
    if (!UsableAdvertiseIp(p.advertised.ip) || p.advertised.port == 0) {
        out.exitCode = kExitBadArguments;
        out.detail = "a registered Map process needs an explicit numeric advertise IP (not 0.0.0.0/::) and a port";
        return out;
    }
    out.boot = p.bootId;
    const uint64_t start = clock.nowMs();
    for (;;) {
        const uint64_t callStart = clock.nowMs();
        if (callStart < start || callStart - start >= p.waitMs) {
            out.exitCode = kExitRegistryUnreachable;
            return out;
        }
        const uint32_t remaining = p.waitMs - uint32_t(callStart - start);
        ++out.attempts;
        const RegResult r = Call([&] { return registrar->RegisterWithBudget(p.node, p.bootId, p.advertised, p.capacity, remaining); });
        const uint64_t returned = clock.nowMs();
        if (returned < start || returned - start >= p.waitMs) {
            out.exitCode = kExitRegistryUnreachable;
            out.detail = "registration startup deadline expired";
            return out;
        }
        out.detail = r.detail;
        if (r.status == RegStatus::Ok && r.registrationEpoch == 0) {
            out.exitCode = kExitRegistrationRefused;  // a registration without an epoch cannot be proven ready
            out.detail = "registrar answered Ok without a registration epoch";
            return out;
        }
        if (r.status == RegStatus::Ok) {
            const uint64_t reference = r.freshnessReferenceMs.value_or(callStart);
            if (reference > returned) {
                out.exitCode = kExitRegistrationRefused;
                out.detail = "registrar returned an invalid freshness reference";
                return out;
            }
            out.freshnessReferenceMs = reference;
            out.registered = true;
            out.registrationEpoch = r.registrationEpoch;
            out.storeOptions.requireRegistration = true;
            return out;
        }
        if (r.status == RegStatus::Refused) {
            out.exitCode = kExitRegistrationRefused;
            return out;
        }
        const uint64_t elapsed = clock.nowMs() - start;
        if (elapsed >= p.waitMs) {
            out.exitCode = kExitRegistryUnreachable;
            return out;
        }
        const uint64_t left = p.waitMs - elapsed;
        clock.sleepMs(uint32_t(left < p.retryDelayMs ? left : p.retryDelayMs));
    }
}

HeartbeatVerdict DecideHeartbeat(RegStatus status, uint64_t lastOkMs, uint64_t nowMs, uint32_t failAfterMs)
{
    if (status == RegStatus::Refused || nowMs < lastOkMs || nowMs - lastOkMs >= failAfterMs)
        return HeartbeatVerdict::FailStop;
    return status == RegStatus::Ok ? HeartbeatVerdict::Healthy : HeartbeatVerdict::Degraded;
}

uint64_t RegistrationHeartbeat::NowMs() { return SteadyMs(); }

RegistrationHeartbeat::RegistrationHeartbeat(const Config& cfg) : cfg_(cfg) { lastOkMs_ = cfg.initialReferenceMs.value_or(NowMs()); }

std::unique_ptr<RegistrationHeartbeat> RegistrationHeartbeat::Start(const Config& cfg)
{
    if (!cfg.registrar || cfg.intervalMs == 0 || cfg.failAfterMs == 0 || cfg.retryIntervalMs == 0) return nullptr;
    std::unique_ptr<RegistrationHeartbeat> h(new RegistrationHeartbeat(cfg));
    h->worker_ = std::thread([p = h.get()] { p->Run(); });
    return h;
}

uint64_t RegistrationHeartbeat::ToPlatformDeadline(uint64_t steadyDeadline, uint64_t platformNow, uint64_t steadyNow)
{
    return steadyDeadline > steadyNow ? platformNow + (steadyDeadline - steadyNow) : platformNow;
}

RegistrationHeartbeat::Health RegistrationHeartbeat::GetHealth() const
{
    Health h;
    const uint64_t last = lastOkMs_.load();
    h.failed = failStop_.load();
    const uint64_t platformNow = mmo::platform::NowMs();
    const uint64_t steadyNow = NowMs();  // after platformNow: the remaining time is never overstated
    h.deadlineMs = ToPlatformDeadline(last + cfg_.failAfterMs, platformNow, steadyNow);
    // A cutoff that already elapsed is reported failed even before ShouldFailStop/the worker latch it.
    if (failStop_.load() || DecideHeartbeat(RegStatus::RetryLater, last, steadyNow, cfg_.failAfterMs) == HeartbeatVerdict::FailStop)
        h.failed = true;
    if (h.failed) h.deadlineMs = platformNow;  // never a future deadline for a failed boot
    return h;
}

RegistrationHeartbeat::~RegistrationHeartbeat() { Stop(); }

void RegistrationHeartbeat::Stop()
{
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void RegistrationHeartbeat::SetFailStop(const std::string& why)
{
    std::lock_guard<std::mutex> lk(mu_);
    if (failStop_.load()) return;
    reason_ = why;
    failStop_ = true;
}

bool RegistrationHeartbeat::ShouldFailStop(std::string& why)
{
    if (!failStop_.load()) {
        // Staleness is judged here too, so a Heartbeat call that never returns still fail-stops in time.
        const uint64_t last = lastOkMs_.load();
        if (DecideHeartbeat(RegStatus::RetryLater, last, NowMs(), cfg_.failAfterMs) != HeartbeatVerdict::FailStop) return false;
        SetFailStop("no successful registry heartbeat for " + std::to_string(cfg_.failAfterMs) + " ms");
    }
    std::lock_guard<std::mutex> lk(mu_);
    why = reason_;
    return true;
}

void RegistrationHeartbeat::Run()
{
    uint32_t nextWaitMs = cfg_.intervalMs;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(mu_);
            if (cv_.wait_for(lk, std::chrono::milliseconds(nextWaitMs), [&] { return stop_ || failStop_.load(); })) return;
            if (failStop_.load()) return;
        }
        std::string why;
        if (ShouldFailStop(why)) return;
        const uint64_t callStart = NowMs();
        const RegResult r = Call([&] { return cfg_.registrar->Heartbeat(); });
        const uint64_t now = NowMs();
        if (failStop_.load()) return; // an already-started blocked Ok cannot revive a fail-stopped boot
        // The health cutoff in force while the call was outstanding is lastOkMs_ + failAfterMs. If it already
        // elapsed when the result arrived, the boot is dead even if the main loop has not polled yet: latch here,
        // before any Ok can move lastOkMs_ forward and revive it.
        if (DecideHeartbeat(RegStatus::RetryLater, lastOkMs_.load(), now, cfg_.failAfterMs) == HeartbeatVerdict::FailStop) {
            SetFailStop("registry heartbeat returned after the health cutoff had elapsed");
            return;
        }
        if (r.status == RegStatus::Ok) {
            const uint64_t reference = r.freshnessReferenceMs.value_or(callStart);
            if (reference > now) {
                SetFailStop("registry returned an invalid heartbeat freshness reference");
                return;
            }
            const uint64_t conservative = (std::max)(lastOkMs_.load(), reference);
            if (DecideHeartbeat(RegStatus::Ok, conservative, now, cfg_.failAfterMs) == HeartbeatVerdict::FailStop) {
                SetFailStop("registry heartbeat success is already stale");
                return;
            }
            if (!failStop_.load()) lastOkMs_ = conservative;
            nextWaitMs = cfg_.intervalMs;
            continue;
        }
        if (DecideHeartbeat(r.status, lastOkMs_.load(), now, cfg_.failAfterMs) == HeartbeatVerdict::FailStop) {
            SetFailStop(r.status == RegStatus::Refused ? "registry refused the heartbeat: " + r.detail
                                                       : "registry heartbeat failing since the last Ok: " + r.detail);
            return;  // final: no more heartbeats from a fail-stopped boot
        }
        nextWaitMs = (std::min)(cfg_.intervalMs, cfg_.retryIntervalMs);
    }
}

} // namespace mmo::core
