#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <csignal>
#endif

#include "SocialDaemon.h"
#include "StoreSocialBackend.h"
#include "StoreFactory.h"
#include "CappedOpen.h"
#include "RegistryControlClient.h"
#include <openssl/rand.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <thread>

namespace {
using namespace mmo::services;
std::atomic<bool> stopping{false};
static_assert(std::atomic<bool>::is_always_lock_free,"signal flag must be lock-free");
#ifdef _WIN32
BOOL WINAPI StopSignal(DWORD type)
{
    if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT) return FALSE;
    stopping = true; return TRUE;
}
void InstallSignals() { SetConsoleCtrlHandler(StopSignal,TRUE); }
#else
extern "C" void StopSignal(int) { stopping = true; }
void InstallSignals()
{
    struct sigaction action{}; action.sa_handler = StopSignal; sigemptyset(&action.sa_mask);
    sigaction(SIGINT,&action,nullptr); sigaction(SIGTERM,&action,nullptr); std::signal(SIGPIPE,SIG_IGN);
}
#endif
bool Number(const std::string& text, uint64_t maximum, uint64_t& result)
{
    if (text.empty()) return false;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9' || value > (maximum - uint64_t(c-'0')) / 10) return false;
        value = value*10 + uint64_t(c-'0');
    }
    if (!value || value > maximum) return false;
    result = value; return true;
}
bool Endpoint(const std::string& address, uint16_t port, ServiceEndpoint& result)
{
    in_addr v4{}; in6_addr v6{};
    result = {}; result.port = port;
    if (inet_pton(AF_INET,address.c_str(),&v4) == 1) {
        result.family = 4; std::memcpy(result.address.data(),&v4,4); return true;
    }
    if (inet_pton(AF_INET6,address.c_str(),&v6) == 1) {
        result.family = 6; std::memcpy(result.address.data(),&v6,16); return true;
    }
    return false;
}
bool Environment(const std::string& name, std::string& result)
{
    if (name.empty() || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
        return false;
#ifdef _WIN32
    char* value = nullptr; size_t size = 0;
    if (_dupenv_s(&value,&size,name.c_str()) != 0) return false;
    result = value ? value : ""; std::free(value);
#else
    const char* value = std::getenv(name.c_str()); result = value ? value : "";
#endif
    return !result.empty();
}
void Usage()
{
    std::puts("Usage: MMOSocial --db URL | --db-env ENV_NAME --world-id N --node-id N --boot-id B"
              " --listen NUMERIC_IP --advertise-ip NUMERIC_IP --port 1..65535 --ca FILE --cert FILE --key FILE"
              " --peer MAP_NODE [--peer MAP_NODE ...] --registry-ip NUMERIC_IP --registry-port PORT"
              " --registry-node-id N --registry-ca FILE --registry-cert FILE --registry-key FILE"
              " [--startup-ms 1000..600000] [--timeout-ms 1..60000]"
              " [--exp-profile legacy|exp16] [--db-instance-id TRUSTED_ID]"
              " [--max-workers 1..16] [--max-queued 1..256] [--max-requests 1..4096]");
}
uint64_t SteadyMs()
{
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
        RegistryControlClient::Clock::now().time_since_epoch()).count());
}
} // namespace

int main(int argc, char** argv)
{
    using namespace mmo::services;
    std::setvbuf(stdout,nullptr,_IONBF,0);
    SocialDaemonConfig daemonConfig;
    RegistryControlClient::Config registry;
    mmo::store::social::SocialConfig store;
    mmo::store::StoreOptions storageOptions;
    storageOptions.requireRegistration = true;
    std::string database, databaseEnv, advertise;
    uint32_t startupMs = 30000;
    std::set<std::string> seen;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--help") { Usage(); return 0; }
        if ((flag != "--peer" && !seen.insert(flag).second) || i+1 >= argc) { Usage(); return 2; }
        const std::string value = argv[++i]; uint64_t number = 0; ServiceEndpoint endpoint;
        if (flag == "--db" && !seen.count("--db-env")) database = value;
        else if (flag == "--db-env" && !seen.count("--db")) databaseEnv = value;
        else if (flag == "--exp-profile" && value == "legacy") storageOptions.experienceProfile = mmo::store::ExperienceProfile::Legacy;
        else if (flag == "--exp-profile" && value == "exp16") storageOptions.experienceProfile = mmo::store::ExperienceProfile::Exp16;
        else if (flag == "--db-instance-id" && mmo::persist::ValidDbInstanceId(value)) storageOptions.dbInstanceId = value;
        else if (flag == "--world-id" && Number(value,INT64_MAX,number)) store.world = number;
        else if (flag == "--node-id" && Number(value,INT64_MAX,number)) daemonConfig.tls.localNode = number;
        else if (flag == "--boot-id" && Number(value,INT64_MAX,number)) daemonConfig.tls.localBoot = number;
        else if (flag == "--listen" && Endpoint(value,1,endpoint)) daemonConfig.numericAddress = value;
        else if (flag == "--advertise-ip" && mmo::core::UsableAdvertiseIp(value)) advertise = value;
        else if (flag == "--port" && Number(value,65535,number)) daemonConfig.port = uint16_t(number);
        else if (flag == "--ca" && !value.empty()) daemonConfig.tls.caFile = value;
        else if (flag == "--cert" && !value.empty()) daemonConfig.tls.certificateFile = value;
        else if (flag == "--key" && !value.empty()) daemonConfig.tls.privateKeyFile = value;
        else if (flag == "--registry-ip" && Endpoint(value,1,endpoint)) registry.numericAddress = value;
        else if (flag == "--registry-port" && Number(value,65535,number)) registry.port = uint16_t(number);
        else if (flag == "--registry-node-id" && Number(value,INT64_MAX,number)) registry.tls.expectedPeerNode = number;
        else if (flag == "--registry-ca" && !value.empty()) registry.tls.caFile = value;
        else if (flag == "--registry-cert" && !value.empty()) registry.tls.certificateFile = value;
        else if (flag == "--registry-key" && !value.empty()) registry.tls.privateKeyFile = value;
        else if (flag == "--startup-ms" && Number(value,600000,number) && number >= 1000) startupMs = uint32_t(number);
        else if (flag == "--timeout-ms" && Number(value,60000,number)) daemonConfig.tls.timeoutMs = uint32_t(number);
        else if (flag == "--max-workers" && Number(value,16,number)) daemonConfig.maxWorkers = uint32_t(number);
        else if (flag == "--max-queued" && Number(value,256,number)) daemonConfig.maxQueued = uint32_t(number);
        else if (flag == "--max-requests" && Number(value,4096,number)) daemonConfig.maxRequests = uint32_t(number);
        else if (flag == "--peer" && Number(value,INT64_MAX,number) && daemonConfig.peers.size() < NodeMaxAllowedPeers) {
            for (const auto& peer : daemonConfig.peers) if (peer.node == number) { Usage(); return 2; }
            daemonConfig.peers.push_back({number,ControlRole::Map,{true,true,true,true}});
        } else { Usage(); return 2; }
    }
    for (const char* flag : {"--world-id","--node-id","--boot-id","--listen","--advertise-ip","--port",
                             "--ca","--cert","--key","--registry-ip","--registry-port","--registry-node-id",
                             "--registry-ca","--registry-cert","--registry-key"})
        if (!seen.count(flag)) { Usage(); return 2; }
    if (daemonConfig.peers.empty() || (!databaseEnv.empty() && !Environment(databaseEnv,database)) || database.empty()) {
        Usage(); return 2;
    }
    for (const auto& peer : daemonConfig.peers)
        if (peer.node == daemonConfig.tls.localNode) { Usage(); return 2; }
    const auto parsed = mmo::store::ParseBackendUrl(database);
    if (parsed.kind == mmo::store::BackendKind::Invalid ||
        (parsed.kind == mmo::store::BackendKind::Postgres && mmo::store::ConninfoHasPassword(parsed.target)) ||
        (parsed.kind == mmo::store::BackendKind::Sqlite && storageOptions.experienceProfile == mmo::store::ExperienceProfile::Exp16 &&
         !mmo::persist::ValidDbInstanceId(storageOptions.dbInstanceId))) {
        std::puts("Social database configuration rejected"); return 2;
    }
    registry.tls.localNode = daemonConfig.tls.localNode; registry.tls.localBoot = daemonConfig.tls.localBoot;
    registry.registration.role = ControlRole::Social; registry.registration.capacity = daemonConfig.maxWorkers;
    if (!Endpoint(advertise,daemonConfig.port,registry.registration.endpoint)) return 2;
    store.self = {daemonConfig.tls.localNode,daemonConfig.tls.localBoot};
    unsigned char random[8];
    // A fresh random namespace avoids reusing registration requests across process starts.
    if (RAND_bytes(random,sizeof random) != 1) { std::puts("Social startup failed"); return 1; }
    std::memcpy(&registry.requestNamespaceHi,random,sizeof random); registry.requestNamespaceHi |= 1;
    InstallSignals();
    try {
        auto control = std::make_shared<RegistryControlClient>(registry);
        const auto deadline = RegistryControlClient::Clock::now()+std::chrono::milliseconds(startupMs);
        std::optional<uint64_t> freshness;
        while (!stopping) {
            if (RegistryControlClient::Clock::now() >= deadline) return 5;
            const auto registered = control->Register(deadline);
            if (RegistryControlClient::Clock::now() >= deadline) return 5;
            if (registered.status == WireStatus::Ok) {
                freshness = control->LastRegistrationFreshnessReferenceMs();
                if (!registered.registrationEpoch || !freshness ||
                    mmo::core::DecideHeartbeat(mmo::core::RegStatus::Ok,*freshness,SteadyMs(),9000) == mmo::core::HeartbeatVerdict::FailStop)
                    return 4;
                break;
            }
            if (registered.status != WireStatus::RetryLater && registered.status != WireStatus::Overloaded) return 4;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (stopping) return 0;
        mmo::core::RegistrationHeartbeat::Config heartbeatConfig;
        heartbeatConfig.registrar = control; heartbeatConfig.initialReferenceMs = freshness;
        auto heartbeat = mmo::core::RegistrationHeartbeat::Start(heartbeatConfig);
        if (!heartbeat) return 1;
        // RegistryControlClient::Heartbeat() uses the configured Social role and
        // preserves the original request/counter freshness across reconnects.
        daemonConfig.authorityUsable = [&] { return !heartbeat->GetHealth().failed; };
        daemonConfig.backendOpener = [database,store,storageOptions](std::string& error) -> std::unique_ptr<ISocialBackend> {
            auto opened = mmo::store::OpenSocialStore(database,store,storageOptions,error);
            return opened ? std::make_unique<StoreSocialBackend>(std::move(opened)) : nullptr;
        };
        std::string error;
        auto daemon = SocialDaemon::Start(std::move(daemonConfig),error);
        if (!daemon) { std::puts("Social listener could not start"); return 1; }
        std::printf("[SOCIAL] registered mailbox listener port=%u; backend checked on authenticated requests\n",
                    unsigned(daemon->BoundPort()));
        bool lost = false;
        while (!stopping && !daemon->IsStopping()) {
            std::string reason;
            if (heartbeat->ShouldFailStop(reason)) { lost = true; daemon->RequestStop(); break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!stopping) lost = true;
        daemon->Stop(); heartbeat->Stop();
        std::puts("[SOCIAL] stopped");
        return lost ? 4 : 0;
    } catch (...) { std::puts("Social startup or service failed"); return 1; }
}
