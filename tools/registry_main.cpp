// Local Registry service entry point. Policy/admission administration is a
// separate trusted operator command; no Map self-grant operation exists here.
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

#include "CappedOpen.h"
#include "RegistryBackendFactory.h"
#include "RegistryDaemon.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <set>
#include <thread>

namespace {
using namespace mmo::services;
std::atomic<bool> stopping{false};
static_assert(std::atomic<bool>::is_always_lock_free, "signal stop flag must be lock-free");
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
    if (text.empty()) return false;
    uint64_t result = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return false;
        const uint64_t digit = static_cast<uint64_t>(ch - '0');
        if (digit > maximum || result > (maximum - digit) / 10) return false;
        result = result * 10 + digit;
    }
    if (result < minimum || result > maximum) return false;
    value = result;
    return true;
}
bool Role(const std::string& text, ControlRole& role)
{
    if (text == "Registry") role = ControlRole::Registry;
    else if (text == "Gateway") role = ControlRole::Gateway;
    else if (text == "Map") role = ControlRole::Map;
    else if (text == "Social") role = ControlRole::Social;
    else return false;
    return true;
}
bool Address(const std::string& text)
{
    in6_addr value{};
    return inet_pton(AF_INET, text.c_str(), &value) == 1 || inet_pton(AF_INET6, text.c_str(), &value) == 1;
}
bool Environment(const std::string& name, std::string& value)
{
    if (name.empty() || name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
        return false;
#ifdef _WIN32
    char* raw = nullptr;
    size_t length = 0;
    if (_dupenv_s(&raw, &length, name.c_str()) != 0) return false;
    value = raw ? raw : "";
    std::free(raw);
#else
    const char* raw = std::getenv(name.c_str());
    value = raw ? raw : "";
#endif
    return !value.empty();
}
void Usage()
{
    std::puts("Usage: MMORegistry --db URL | --db-env ENV_NAME --listen NUMERIC_IP --port 1..65535"
              " --node-id N --boot-id B --ca FILE --cert FILE --key FILE --peer N:Role [--peer N:Role ...]"
              " [--db-instance-id ID] [--timeout-ms 1..60000] [--max-workers 1..16] [--max-queued 1..256] [--max-requests 1..4096]");
    std::puts("--db-instance-id: exact db_instance_id of an identified schema-15 SQLite database (8..64 of [A-Za-z0-9_-],"
              " as printed by MMOGameServer --upgrade-schema). Omitted: the database must have no identity row."
              " Malformed, or with postgres:, is rejected (exit 2).");
    std::puts("Roles are Registry, Gateway, Map, Social. Each trusted --peer grants only Register/Heartbeat/Resolve;"
              " role is never taken from Hello. Private policy/admit commands are not exposed.");
}
} // namespace

int main(int argc, char** argv)
{
    using namespace mmo::services;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    RegistryDaemonConfig config;
    std::string database, dbEnvironment;
    std::optional<std::string> dbInstanceId;  // R-32: trusted exact id of an identified v15 SQLite database
    bool haveListen = false, havePort = false, haveNode = false, haveBoot = false;
    bool haveDb = false, haveEnv = false, haveCa = false, haveCert = false, haveKey = false;
    std::set<std::string> seen;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--help") { Usage(); return 0; }
        if (flag != "--peer" && !seen.insert(flag).second) { Usage(); return 2; }
        if (i + 1 >= argc) { Usage(); return 2; }
        const std::string value = argv[++i];
        uint64_t number = 0;
        if (flag == "--db" && !haveDb && !haveEnv) { database = value; haveDb = true; }
        else if (flag == "--db-env" && !haveDb && !haveEnv) { dbEnvironment = value; haveEnv = true; }
        else if (flag == "--db-instance-id" && mmo::persist::ValidDbInstanceId(value)) dbInstanceId = value;
        else if (flag == "--listen" && !haveListen && Address(value)) { config.numericAddress = value; haveListen = true; }
        else if (flag == "--port" && !havePort && Number(value, 1, 65535, number)) {
            config.port = static_cast<uint16_t>(number); havePort = true;
        } else if (flag == "--node-id" && !haveNode && Number(value, 1, UINT64_MAX, number)) {
            config.tls.localNode = number; haveNode = true;
        } else if (flag == "--boot-id" && !haveBoot && Number(value, 1, uint64_t(INT64_MAX), number)) {
            config.tls.localBoot = number; haveBoot = true;
        } else if (flag == "--ca" && !haveCa && !value.empty()) { config.tls.caFile = value; haveCa = true; }
        else if (flag == "--cert" && !haveCert && !value.empty()) { config.tls.certificateFile = value; haveCert = true; }
        else if (flag == "--key" && !haveKey && !value.empty()) { config.tls.privateKeyFile = value; haveKey = true; }
        else if (flag == "--timeout-ms" && Number(value, 1, 60000, number)) config.tls.timeoutMs = static_cast<uint32_t>(number);
        else if (flag == "--max-workers" && Number(value, 1, 16, number)) config.maxWorkers = static_cast<uint32_t>(number);
        else if (flag == "--max-queued" && Number(value, 1, 256, number)) config.maxQueued = static_cast<uint32_t>(number);
        else if (flag == "--max-requests" && Number(value, 1, 4096, number)) config.maxRequests = static_cast<uint32_t>(number);
        else if (flag == "--peer" && config.peers.size() < NodeMaxAllowedPeers) {
            const auto colon = value.find(':');
            TrustedRegistryPeer peer;
            if (colon == std::string::npos || !Number(value.substr(0, colon), 1, UINT64_MAX, peer.node) ||
                !Role(value.substr(colon + 1), peer.role)) { Usage(); return 2; }
            for (const auto& existing : config.peers)
                if (existing.node == peer.node) { Usage(); return 2; }
            peer.acl = {true, true, true}; // explicit trusted CLI policy for these three non-admin operations
            config.peers.push_back(peer);
        } else { Usage(); return 2; }
    }
    if (!haveListen || !havePort || !haveNode || !haveBoot || !haveCa || !haveCert || !haveKey ||
        config.peers.empty() || (!haveDb && !haveEnv) || (haveEnv && !Environment(dbEnvironment, database)) || database.empty()) {
        Usage(); return 2;
    }
    const auto backend = mmo::store::ParseBackendUrl(database);
    if (backend.kind == mmo::store::BackendKind::Invalid ||
        (backend.kind == mmo::store::BackendKind::Postgres && mmo::store::ConninfoHasPassword(backend.target)) ||
        (dbInstanceId && backend.kind != mmo::store::BackendKind::Sqlite)) {
        std::fputs("Registry database configuration was rejected\n", stderr); return 2;
    }
    config.backendOpener = [database, dbInstanceId](std::string& error) -> std::unique_ptr<IRegistryBackend> {
        return OpenRegistryBackend(database, error, {}, nullptr, dbInstanceId); // factory imposes query/connect/lock limits; owned worker only
    };
    InstallSignals();
    std::string error;
    auto daemon = RegistryDaemon::Start(std::move(config), error);
    if (!daemon) { std::fputs("Registry daemon could not start\n", stderr); return 1; }
    std::printf("[REGISTRY] listener ready port=%u; worker backend availability is checked on authenticated requests\n",
                unsigned(daemon->BoundPort()));
    while (!stopping.load() && !daemon->IsStopping()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const bool requested = stopping.load();
    daemon->Stop();
    const auto stats = daemon->Stats();
    std::printf("[REGISTRY] stopped accepted=%llu finished=%llu queue_rejected=%llu\n",
        static_cast<unsigned long long>(stats.accepted), static_cast<unsigned long long>(stats.finished),
        static_cast<unsigned long long>(stats.rejectedQueue));
    return requested ? 0 : 1;
}
