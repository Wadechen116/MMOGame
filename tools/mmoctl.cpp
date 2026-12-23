// Trusted local deployment CLI. This is not an authenticated network admin API.
// Database credentials come from inherited libpq environment/pgpass, never argv.
#include "../Server/Services/RegistryBackendFactory.h"
#include "../Server/Persistence/CappedOpen.h"

#include <charconv>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace {
using mmo::services::ControlRole;
using mmo::services::RegistryBackendError;
using mmo::store::WErr;

struct Command {
    bool policy = false;
    std::string database;
    std::optional<std::string> dbInstanceId;  // R-32: --db-instance-id (trusted exact id of an identified v15 SQLite db)
    uint64_t node = 0, boot = 0, grant = 0, expectedEpoch = 0;
    uint32_t ttl = 0;
    ControlRole role = ControlRole::Registry;
    const char* roleName = "registry";
    bool enabled = false;
};

bool Number(std::string_view text, uint64_t max, bool allowZero, uint64_t& out)
{
    if (text.empty()) return false;
    for (const char c : text) if (c < '0' || c > '9') return false;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), out, 10);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && out <= max && (allowZero || out != 0);
}

bool Role(const std::string& text, Command& out)
{
    if (text == "map") { out.role = ControlRole::Map; out.roleName = "map"; }
    else if (text == "gateway") { out.role = ControlRole::Gateway; out.roleName = "gateway"; }
    else if (text == "social") { out.role = ControlRole::Social; out.roleName = "social"; }
    else if (text == "registry") { out.role = ControlRole::Registry; out.roleName = "registry"; }
    else return false;
    return true;
}

bool Parse(int argc, char** argv, Command& out)
{
    if (argc < 2) return false;
    const std::string operation = argv[1];
    if (operation != "policy" && operation != "admit") return false;
    out.policy = operation == "policy";
    std::map<std::string, std::string> options;
    for (int i = 2; i < argc; i += 2) {
        if (i + 1 >= argc) return false;
        const std::string flag = argv[i];
        const bool common = flag == "--db" || flag == "--node" || flag == "--role" || flag == "--db-instance-id";
        const bool specific = out.policy ? flag == "--enabled" :
            flag == "--boot" || flag == "--grant-id" || flag == "--ttl-ms" || flag == "--expected-epoch";
        if ((!common && !specific) || !options.emplace(flag, argv[i+1]).second) return false;
    }
    const auto id = options.find("--db-instance-id");
    if (id != options.end()) {
        if (!mmo::persist::ValidDbInstanceId(id->second)) return false;  // malformed: refused (exit 2), never ignored
        out.dbInstanceId = id->second;
    }
    const size_t expectedCount = (out.policy ? 4u : 7u) + (out.dbInstanceId ? 1u : 0u);
    if (options.size() != expectedCount) return false;
    out.database = options.at("--db");
    if (out.database.empty() || !Role(options.at("--role"), out) ||
        !Number(options.at("--node"), std::numeric_limits<uint64_t>::max(), false, out.node)) return false;
    if (out.policy) {
        if (options.at("--enabled") == "true") out.enabled = true;
        else if (options.at("--enabled") == "false") out.enabled = false;
        else return false;
        return true;
    }
    uint64_t ttl = 0;
    if (!Number(options.at("--boot"), mmo::store::registry::kMaxCounter, false, out.boot) ||
        !Number(options.at("--grant-id"), mmo::store::registry::kMaxCounter, false, out.grant) ||
        !Number(options.at("--expected-epoch"), mmo::store::registry::kMaxCounter, true, out.expectedEpoch) ||
        !Number(options.at("--ttl-ms"), mmo::store::registry::kMaxAdmissionTtlMs, false, ttl)) return false;
    out.ttl = static_cast<uint32_t>(ttl);
    return true;
}

void Usage()
{
    std::puts("mmoctl policy --db URL [--db-instance-id ID] --node N --role map|gateway|social|registry --enabled true|false\n"
              "mmoctl admit --db URL [--db-instance-id ID] --node N --boot B --grant-id G --role map|gateway|social|registry "
              "--ttl-ms T --expected-epoch E\n"
              "--db-instance-id ID: exact db_instance_id of an identified schema-15 SQLite database (as printed by "
              "MMOGameServer --upgrade-schema; 8..64 of [A-Za-z0-9_-]). Omitted: the database must have no identity row. "
              "Malformed, or with postgres:, is invalid configuration (exit 2).\n"
              "IDs and durations are decimal. node is nonzero uint64; boot/grant are 1..INT64_MAX; "
              "expected epoch is 0..INT64_MAX. TTL is 1..86400000 ms.\n"
              "URL: file path, sqlite:<path>, or postgres:<keyword conninfo>. "
              "Use inherited libpq environment/pgpass for credentials.\n"
              "Explicit options= startup settings are retained with fixed timeouts. "
              "PGOPTIONS/service startup settings are not expanded; pass required search_path explicitly.\n"
              "Exit: 0 success, 1 storage/operation failure (outcome may be unknown), 2 invalid configuration. "
              "JSON ID fields are strings to preserve uint64 precision.");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "--help") { Usage(); return 0; }
    Command command;
    try {
        if (!Parse(argc, argv, command)) {
            std::puts("{\"status\":\"InvalidConfiguration\",\"message\":\"invalid command or option; see --help\"}");
            return 2;
        }
    } catch (...) {
        std::puts("{\"status\":\"InvalidConfiguration\",\"message\":\"cannot parse command\"}");
        return 2;
    }
    try {
        std::string error;
        RegistryBackendError failure = RegistryBackendError::None;
        auto backend = mmo::services::OpenRegistryBackend(command.database, error, {}, &failure, command.dbInstanceId);
        if (!backend) {
            const bool invalid = failure == RegistryBackendError::InvalidConfiguration ||
                failure == RegistryBackendError::BackendUnavailable;
            std::puts(invalid ? "{\"status\":\"InvalidConfiguration\",\"message\":\"backend configuration rejected\"}" :
                               "{\"status\":\"OpenFailed\",\"message\":\"cannot open Registry backend\"}");
            return invalid ? 2 : 1;
        }
        const WErr result = command.policy
            ? backend->Get()->SetPolicy(command.node, command.role, command.enabled)
            : backend->Get()->IssueAdmission(command.node, command.boot, command.grant, command.role,
                                             command.expectedEpoch, command.ttl);
        // All interpolated strings are fixed enum/operation names; numeric IDs
        // are decimal strings. Never echo connection URLs or backend errors.
        if (command.policy) {
            std::printf("{\"status\":\"%s\",\"operation\":\"policy\",\"node\":\"%llu\",\"role\":\"%s\",\"enabled\":%s}\n",
                        mmo::store::ToString(result), static_cast<unsigned long long>(command.node),
                        command.roleName, command.enabled ? "true" : "false");
        } else {
            std::printf("{\"status\":\"%s\",\"operation\":\"admit\",\"node\":\"%llu\",\"boot\":\"%llu\","
                        "\"grant_id\":\"%llu\",\"role\":\"%s\",\"expected_epoch\":\"%llu\",\"ttl_ms\":%u}\n",
                        mmo::store::ToString(result), static_cast<unsigned long long>(command.node),
                        static_cast<unsigned long long>(command.boot), static_cast<unsigned long long>(command.grant),
                        command.roleName, static_cast<unsigned long long>(command.expectedEpoch), command.ttl);
        }
        return result == WErr::Ok ? 0 : 1;
    } catch (...) {
        std::puts("{\"status\":\"Io\",\"message\":\"Registry operation failed; outcome may be unknown\"}");
        return 1;
    }
}
