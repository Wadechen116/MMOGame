#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio/ip/address.hpp>
#include "GatewayControlSource.h"
#include "GatewayTransport.h"
#include "GatewayStartup.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#endif

namespace {
using namespace mmo::services;
std::atomic<bool> stopping{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal flag must be lock free");
#ifdef _WIN32
BOOL WINAPI StopSignal(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) return FALSE;
    stopping.store(true);
    return TRUE;
}
void InstallSignals() { SetConsoleCtrlHandler(StopSignal, TRUE); }
#else
extern "C" void StopSignal(int) { stopping.store(true); }
void InstallSignals()
{
    struct sigaction action{};
    action.sa_handler = StopSignal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);
}
#endif

bool Number(const std::string& text, uint64_t minimum, uint64_t maximum, uint64_t& value)
{
    if (text.empty() || text.front() < '0' || text.front() > '9') return false;
    uint64_t parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || parsed < minimum || parsed > maximum)
        return false;
    value = parsed;
    return true;
}
bool Address(const std::string& text)
{
    if (text.empty() || text.find('%') != std::string::npos) return false;
    asio::error_code error;
    static_cast<void>(asio::ip::make_address(text, error));
    return !error;
}
bool Endpoint(const std::string& text, uint16_t port, ServiceEndpoint& output)
{
    if (!Address(text)) return false;
    asio::error_code error;
    const auto address = asio::ip::make_address(text, error);
    if (error) return false;
    ServiceEndpoint endpoint;
    endpoint.port = port;
    if (address.is_v4()) {
        endpoint.family = 4;
        const auto bytes = address.to_v4().to_bytes();
        std::copy(bytes.begin(), bytes.end(), endpoint.address.begin());
    } else {
        endpoint.family = 6;
        endpoint.address = address.to_v6().to_bytes();
    }
    if (!control_codec_detail::ValidEndpoint(endpoint)) return false;
    output = endpoint;
    return true;
}
bool SplitEndpoint(const std::string& text, std::string& ip, uint16_t& port)
{
    const auto colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    std::string address = text.substr(0, colon);
    if (address.front() == '[') {
        if (address.size() < 3 || address.back() != ']') return false;
        address = address.substr(1, address.size() - 2);
    }
    uint64_t parsed = 0;
    ServiceEndpoint endpoint;
    if (!Number(text.substr(colon + 1), 1, 65535, parsed) ||
        !Endpoint(address, static_cast<uint16_t>(parsed), endpoint)) return false;
    ip = std::move(address);
    port = static_cast<uint16_t>(parsed);
    return true;
}
bool SameEndpoint(const ServiceEndpoint& a, const ServiceEndpoint& b)
{ return a.family == b.family && a.port == b.port && a.address == b.address; }
struct AllowedTarget { uint64_t node = 0; ServiceEndpoint endpoint; };
bool ParseRegion(const std::string& text, ControlRegion& region)
{
    const auto first = text.find(':');
    const auto second = first == std::string::npos ? first : text.find(':',first+1);
    if (first == std::string::npos || second == std::string::npos || text.find(':',second+1) != std::string::npos)
        return false;
    return Number(text.substr(0,first),1,uint64_t(INT64_MAX),region.world) &&
        Number(text.substr(first+1,second-first-1),1,65535,region.map) &&
        Number(text.substr(second+1),1,uint64_t(INT64_MAX),region.region);
}
bool SameRegion(const ControlRegion& a,const ControlRegion& b)
{ return a.world == b.world && a.map == b.map && a.region == b.region; }
bool ParseTarget(const std::string& text, AllowedTarget& target)
{
    const auto at = text.find('@');
    if (at == std::string::npos || !Number(text.substr(0, at), 1, UINT64_MAX, target.node)) return false;
    std::string ip;
    uint16_t port = 0;
    return SplitEndpoint(text.substr(at + 1), ip, port) && Endpoint(ip, port, target.endpoint);
}
void Usage()
{
    std::puts("Usage: MMOGateway --listen NUMERIC_IP --port P --advertise-ip NUMERIC_IP"
        " --node-id N --boot-id B --registry IP:PORT --registry-node-id N"
        " --registry-ca FILE --registry-cert FILE --registry-key FILE"
        " --world-id N --map-id N --region-id N --allow-upstream NODE@IP:PORT"
        " --upstream-ca FILE --upstream-cert FILE --upstream-key FILE"
        " [--frontend-cert FILE --frontend-key FILE] [--route-preface]"
        " [--allow-region WORLD:MAP:REGION ...] [--max-regions 1..1024]"
        " [--allow-upstream ...] [--registry-wait-ms 1000..600000]"
        " [--max-clients 1..4096] [--max-connecting 1..256]"
        " [--connect-timeout-ms N] [--write-timeout-ms N] [--idle-timeout-ms N] [--drain-timeout-ms N]");
    std::puts("Registered fixed-region byte proxy for explicitly trusted endpoints."
        " No database, self-admission, transparent handoff or payload logging.");
    std::puts("Upstream uses mTLS and RouteOpen. --allow-raw-upstream explicitly selects legacy raw TCP"
        " and cannot be combined with upstream TLS flags.");
    std::puts("Frontend cert/key turn --port into a TLS-only player listener (TLS1.2+)."
        " --route-preface requires frontend and upstream TLS; allowed regions include the default region.");
}
uint64_t SteadyMs()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
} // namespace

int main(int argc, char** argv)
{
    using namespace mmo::services;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    GatewayTransportConfig transport;
    GatewayControlSourceConfig control;
    GatewayUpstreamTlsConfig upstreamTls;
    GatewayFrontendTlsConfig frontendTls;
    bool allowRawUpstream = false;
    std::string advertise;
    std::vector<AllowedTarget> allowed;
    std::vector<ControlRegion> allowedRegions;
    std::set<std::string> seen;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--help") { Usage(); return 0; }
        if (flag == "--allow-raw-upstream") {
            if (!seen.insert(flag).second) { Usage(); return 2; }
            allowRawUpstream = true;
            continue;
        }
        if (flag == "--route-preface") {
            if (!seen.insert(flag).second) { Usage(); return 2; }
            transport.routePreface = true; continue;
        }
        if (i + 1 >= argc || ((flag != "--allow-upstream" && flag != "--allow-region") && !seen.insert(flag).second)) { Usage(); return 2; }
        const std::string value = argv[++i];
        uint64_t number = 0;
        if (flag == "--listen" && Address(value)) transport.listenAddress = value;
        else if (flag == "--port" && Number(value, 1, 65535, number)) transport.listenPort = static_cast<uint16_t>(number);
        else if (flag == "--advertise-ip" && Address(value)) advertise = value;
        else if (flag == "--node-id" && Number(value, 1, UINT64_MAX, number)) control.registry.tls.localNode = number;
        else if (flag == "--boot-id" && Number(value, 1, uint64_t(INT64_MAX), number)) control.registry.tls.localBoot = number;
        else if (flag == "--registry" && SplitEndpoint(value, control.registry.numericAddress, control.registry.port)) {}
        else if (flag == "--registry-node-id" && Number(value, 1, UINT64_MAX, number)) control.registry.tls.expectedPeerNode = number;
        else if (flag == "--registry-ca" && !value.empty()) control.registry.tls.caFile = value;
        else if (flag == "--registry-cert" && !value.empty()) control.registry.tls.certificateFile = value;
        else if (flag == "--registry-key" && !value.empty()) control.registry.tls.privateKeyFile = value;
        else if (flag == "--upstream-ca" && !value.empty()) upstreamTls.caFile = value;
        else if (flag == "--upstream-cert" && !value.empty()) upstreamTls.certificateFile = value;
        else if (flag == "--upstream-key" && !value.empty()) upstreamTls.privateKeyFile = value;
        else if (flag == "--frontend-cert" && !value.empty()) frontendTls.certificateFile = value;
        else if (flag == "--frontend-key" && !value.empty()) frontendTls.privateKeyFile = value;
        else if (flag == "--max-regions" && Number(value,1,1024,number)) control.maxRegions = static_cast<size_t>(number);
        else if (flag == "--allow-region" && allowedRegions.size() < 64) {
            ControlRegion region;
            if (!ParseRegion(value,region) || std::any_of(allowedRegions.begin(),allowedRegions.end(),
                [&](const ControlRegion& previous) { return SameRegion(region,previous); })) { Usage(); return 2; }
            allowedRegions.push_back(region);
        }
        else if (flag == "--world-id" && Number(value, 1, uint64_t(INT64_MAX), number)) control.region.world = number;
        else if (flag == "--map-id" && Number(value, 1, 65535, number)) control.region.map = number;
        else if (flag == "--region-id" && Number(value, 1, uint64_t(INT64_MAX), number)) control.region.region = number;
        else if (flag == "--registry-wait-ms" && Number(value, 1000, 600000, number)) control.startupWaitMs = static_cast<uint32_t>(number);
        else if (flag == "--max-clients" && Number(value, 1, 4096, number)) transport.maxClients = static_cast<size_t>(number);
        else if (flag == "--max-connecting" && Number(value, 1, 256, number)) transport.maxConnecting = static_cast<size_t>(number);
        else if (flag == "--connect-timeout-ms" && Number(value, 1, 60000, number)) transport.connectTimeoutMs = static_cast<uint32_t>(number);
        else if (flag == "--write-timeout-ms" && Number(value, 1, 60000, number)) transport.writeTimeoutMs = static_cast<uint32_t>(number);
        else if (flag == "--idle-timeout-ms" && Number(value, 1, 60000, number)) transport.idleTimeoutMs = static_cast<uint32_t>(number);
        else if (flag == "--drain-timeout-ms" && Number(value, 1, 60000, number)) transport.drainTimeoutMs = static_cast<uint32_t>(number);
        else if (flag == "--allow-upstream" && allowed.size() < 16) {
            AllowedTarget target;
            if (!ParseTarget(value, target)) { Usage(); return 2; }
            for (const auto& previous : allowed)
                if (previous.node == target.node && SameEndpoint(previous.endpoint, target.endpoint)) { Usage(); return 2; }
            allowed.push_back(target);
        } else { Usage(); return 2; }
    }
    const std::set<std::string> required{"--listen", "--port", "--advertise-ip", "--node-id", "--boot-id",
        "--registry", "--registry-node-id", "--registry-ca", "--registry-cert", "--registry-key",
        "--world-id", "--map-id", "--region-id"};
    if (!std::includes(seen.begin(), seen.end(), required.begin(), required.end()) || allowed.empty() ||
        control.registry.tls.localNode == control.registry.tls.expectedPeerNode ||
        !Endpoint(advertise, transport.listenPort, control.registry.registration.endpoint)) {
        Usage(); return 2;
    }
    if (!seen.count("--max-connecting")) transport.maxConnecting = (std::min)(transport.maxConnecting, transport.maxClients);
    if (transport.maxConnecting > transport.maxClients) { Usage(); return 2; }
    const bool anyUpstreamTls = seen.count("--upstream-ca") || seen.count("--upstream-cert") || seen.count("--upstream-key");
    if ((frontendTls.certificateFile.empty() != frontendTls.privateKeyFile.empty()) ||
        (allowRawUpstream && !frontendTls.certificateFile.empty()) ||
        (transport.routePreface && frontendTls.certificateFile.empty()) ||
        (!transport.routePreface && !allowedRegions.empty()) ||
        (allowRawUpstream && anyUpstreamTls) || (!allowRawUpstream &&
        (upstreamTls.caFile.empty() || upstreamTls.certificateFile.empty() || upstreamTls.privateKeyFile.empty()))) {
        Usage(); return 2;
    }
    if (!allowRawUpstream) {
        upstreamTls.localNode = control.registry.tls.localNode;
        upstreamTls.localBoot = control.registry.tls.localBoot;
        transport.upstreamTls = std::move(upstreamTls);
    }
    if (!frontendTls.certificateFile.empty()) transport.frontendTls = std::move(frontendTls);
    if (transport.routePreface) {
        if (!ParseRegion(std::to_string(control.region.world)+":"+std::to_string(control.region.map)+":"+
            std::to_string(control.region.region),control.region)) { Usage(); return 2; }
        if (std::none_of(allowedRegions.begin(),allowedRegions.end(),
            [&](const ControlRegion& region) { return SameRegion(region,control.region); })) allowedRegions.push_back(control.region);
        if (allowedRegions.size() > control.maxRegions) { Usage(); return 2; }
        transport.regionAllowed = [allowedRegions](const ControlRegion& region) {
            return std::any_of(allowedRegions.begin(),allowedRegions.end(),
                [&](const ControlRegion& candidate) { return SameRegion(candidate,region); });
        };
    }
    control.registry.registration.role = ControlRole::Gateway;
    control.registry.registration.capacity = static_cast<uint32_t>(transport.maxClients);
    try {
        std::random_device random;
        control.registry.requestNamespaceHi = ((static_cast<uint64_t>(random()) << 32) ^ random()) | 1;
        control.routeRequestNamespaceHi = control.registry.requestNamespaceHi ^ (uint64_t{1} << 63);
    } catch (...) {
        std::fputs("Gateway request namespace could not be initialized\n", stderr);
        return 1;
    }
    transport.upstreamAllowed = [allowed](const GatewayRoute& route) {
        return std::any_of(allowed.begin(), allowed.end(), [&](const AllowedTarget& target) {
            return route.ownerNode == target.node && SameEndpoint(route.endpoint, target.endpoint);
        });
    };
    transport.routeSourceFactory = [control](uint16_t boundPort) mutable -> std::unique_ptr<IGatewayRouteSource> {
        control.registry.registration.endpoint.port = boundPort;
        return std::make_unique<GatewayControlSource>(control);
    };
    InstallSignals();
    std::string error;
    const uint64_t started = SteadyMs();
    auto proxy = GatewayTransport::Start(std::move(transport), error);
    if (!proxy) { std::fputs("Gateway transport could not start\n", stderr); return 1; }
    std::printf("[GATEWAY] bound port=%u; awaiting registered route\n", unsigned(proxy->BoundPort()));
    const bool prefaceMode = seen.count("--route-preface") != 0;
    bool wasReady = false;
    GatewayStartup startup(control.startupWaitMs);
    uint64_t loggedNode = 0, loggedBoot = 0, loggedEpoch = 0;
    int exitCode = 0;
    while (!stopping.load()) {
        const auto stats = proxy->Stats();
        if (stats.authorityRefused) { exitCode = 4; break; }
        if (stats.stopped) { exitCode = 1; break; }
        if (startup.Observe(prefaceMode ? stats.controlReady : stats.ready, SteadyMs() - started) == GatewayStartup::State::TimedOut) {
            exitCode = 5;
            break;
        }
        if (stats.ready && !wasReady) {
            wasReady = true;
            std::puts("[GATEWAY] registered default-region route ready");
        }
        if (stats.ready && (stats.routeOwnerNode != loggedNode || stats.routeOwnerBoot != loggedBoot ||
                            stats.routeOwnerEpoch != loggedEpoch)) {
            loggedNode = stats.routeOwnerNode; loggedBoot = stats.routeOwnerBoot; loggedEpoch = stats.routeOwnerEpoch;
            std::printf("[GATEWAY] route owner_node=%llu owner_boot=%llu owner_epoch=%llu revision=%llu\n",
                static_cast<unsigned long long>(loggedNode), static_cast<unsigned long long>(loggedBoot),
                static_cast<unsigned long long>(loggedEpoch), static_cast<unsigned long long>(stats.routeRevision));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    proxy->Stop();
    const auto stats = proxy->Stats();
    std::printf("[GATEWAY] stopped accepted=%llu rejected=%llu upstream_failures=%llu peak_clients=%llu\n",
        static_cast<unsigned long long>(stats.accepted), static_cast<unsigned long long>(stats.rejected),
        static_cast<unsigned long long>(stats.connectFailures), static_cast<unsigned long long>(stats.peakActive));
    return exitCode;
}
