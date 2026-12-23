// v15 phase 3 C2: PostgreSQL capped opener. See PgCappedOpen.h. This file never constructs a pg::Tx and never calls
// Conn::Reset (source-checked by pg_capped_open_tests T-oc2-01h): every transaction boundary here is explicit.
#include "PgCappedOpen.h"

#include "PgWorldStore.h"  // ApplyPgMigrationStepInTx, PgLatestSchemaVersion

#include <libpq-fe.h>

#include <cctype>
#include <map>
#include <sstream>
#include <cstring>
#include <mutex>
#include <set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace mmo::pg {
// R-07 L3: the only production caller of Conn::InstallFence (private); used by OpenCappedPg below.
class CapFenceInstaller {
public:
    static void Install(Conn& c, const CapFence& f) { c.InstallFence(f); }
};
}  // namespace mmo::pg

namespace mmo::persist {

bool IsUnixSocketHost(const std::string& in)
{
    // libpq treats an absolute path (or, on Linux, '@abstract') as a Unix-domain socket; any '/' or '\\' is a path.
    return !in.empty() && (in[0] == '/' || in[0] == '@' || in.find('/') != std::string::npos ||
                           in.find('\\') != std::string::npos);
}

namespace {

std::mutex g_seamMu;
std::function<void(int)> g_afterPrecheck;
std::string g_injectSql;
std::function<std::string(const std::string&)> g_conninfoOverride;

bool NameChars(const std::string& v)
{
    if (v.empty() || v.size() > 63) return false;
    for (unsigned char ch : v)
        if (!(std::isalnum(ch) || ch == '_' || ch == '.' || ch == '-')) return false;
    return true;
}

std::string Quote(const std::string& value)
{
    std::string out = "'";
    for (char ch : value) {
        if (ch == '\\' || ch == '\'') out.push_back('\\');
        out.push_back(ch);
    }
    out.push_back('\'');
    return out;
}

bool CanonicalHost(const std::string& in, std::string& out)
{
    if (in.empty() || in.size() > 253) return false;
    if (IsUnixSocketHost(in)) return false;  // V1: TCP only (see PgTarget)
    if (in.find(':') != std::string::npos) {  // IPv6 literal
        unsigned char buf[16];
        char txt[64];
        if (inet_pton(AF_INET6, in.c_str(), buf) != 1 || !inet_ntop(AF_INET6, buf, txt, sizeof txt)) return false;
        out = txt;
        return true;
    }
    bool digitsDots = true;
    for (unsigned char ch : in) digitsDots = digitsDots && (std::isdigit(ch) || ch == '.');
    if (digitsDots) {  // IPv4 literal: exactly 4 decimal parts 0..255 without leading zeros
        int parts = 0;
        size_t i = 0;
        while (i <= in.size()) {
            size_t j = in.find('.', i);
            if (j == std::string::npos) j = in.size();
            const std::string p = in.substr(i, j - i);
            if (p.empty() || p.size() > 3 || (p.size() > 1 && p[0] == '0') || std::stoi(p) > 255) return false;
            ++parts;
            i = j + 1;
        }
        if (parts != 4) return false;
        out = in;
        return true;
    }
    std::string h = in;
    if (h.back() == '.') h.pop_back();
    if (h.empty()) return false;
    for (char& ch : h) {
        ch = char(std::tolower(static_cast<unsigned char>(ch)));
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '.')) return false;
    }
    if (h.find("..") != std::string::npos || h.front() == '.' || h.front() == '-') return false;
    out = h;
    return true;
}

bool SameIdentity(const DbIdentity& a, const DbIdentity& b)
{
    return a.legacy == b.legacy && (a.legacy || a.id == b.id);
}

std::string Lower(std::string s)
{
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

// Raw single-value helpers on the capped connection (no pg::Tx, no Reset).
bool One(pg::Conn& c, const std::string& sql, const std::vector<pg::Param>& p, std::string& out)
{
    pg::Result r = c.Exec(sql, p);
    if (!r.Ok() || r.Rows() != 1) return false;
    out = r.IsNull(0, 0) ? std::string() : r.Text(0, 0);
    return true;
}

// Ends the caller-owned transaction without Reset. false = could not return to idle (caller closes the conn).
bool Rollback(pg::Conn& c)
{
    if (!c.Healthy()) return false;
    if (c.Idle()) return true;
    c.Run("ROLLBACK");
    return c.Idle();
}

bool Commit(pg::Conn& c)
{
    if (c.InFailedTx()) return false;
    pg::Result r = c.Exec("COMMIT");
    return r.Ok() && r.CmdStatus() == "COMMIT" && c.Idle();
}

enum class Step { Ok, Refused, Io };

// One migration (or create) transaction: the ONLY boundary owner for that step. Never Reset.
Step MigrationTx(pg::Conn& c, const std::string& schema, int64_t key, bool create, int expectVersion,
                 const DbIdentity& expectId, std::string& err)
{
    if (!c.Idle()) { err = "migration transaction requires an idle connection"; return Step::Io; }
    if (!c.Run("BEGIN ISOLATION LEVEL READ COMMITTED")) { err = "BEGIN failed"; return Step::Io; }
    auto fail = [&](Step s, const char* why) {
        err = why;
        if (!Rollback(c)) return Step::Io;
        return s;
    };
    std::string v;
    if (!pg::testing::DeployKeyFenceDisabled()) {
        if (!One(c, "SELECT pg_try_advisory_xact_lock_shared($1::int8)", {pg::Param::I(key)}, v)) return fail(Step::Io, "deploy key query failed");
        if (v != "t") return fail(Step::Refused, "deployment key not held");
    }
    if (!c.Exec("SELECT pg_advisory_xact_lock($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)}).Ok())
        return fail(Step::Io, "schema serializer not granted");
    PgProbe p;
    if (ProbeStateInTx(c, schema, p) != ProbeStatus::Ok) return fail(Step::Io, "recheck probe failed");
    if (create) {
        if (p.versionTable || p.ownRelations != 0) return fail(Step::Refused, "schema no longer empty");
        if (!c.Run("CREATE TABLE " + schema + ".mmo_schema_version (version INTEGER NOT NULL)") ||
            !c.Run("INSERT INTO " + schema + ".mmo_schema_version VALUES (0)"))
            return fail(Step::Io, "create failed");
    } else {
        pg::Result r = c.Exec("SELECT version FROM " + schema + ".mmo_schema_version FOR UPDATE");
        if (!r.Ok()) return fail(Step::Io, "version recheck failed");
        if (r.Rows() != 1 || r.I(0, 0) != expectVersion) return fail(Step::Refused, "schema version changed since the precheck");
        const bool idOk = expectId.legacy
            ? (p.identity == PgIdentityState::Absent || p.identity == PgIdentityState::TableNoRow)
            : (p.identity == PgIdentityState::Row && p.identityId == expectId.id);
        if (!idOk) return fail(Step::Refused, "identity changed since the precheck");
        std::string e;
        if (!store::ApplyPgMigrationStepInTx(c, expectVersion, e)) return fail(Step::Io, "migration step failed");
    }
    if (!Commit(c)) { err = "COMMIT failed"; Rollback(c); return Step::Io; }
    return Step::Ok;
}

// Identity verdict, mirrors C1 IdentityVerdict.
OpenRefusal IdentityVerdict(const DbIdentity& want, const PgProbe& p)
{
    if (p.identity == PgIdentityState::Bad) return OpenRefusal::IdentityMismatch;
    const bool row = p.identity == PgIdentityState::Row;
    if (want.legacy) return row ? OpenRefusal::IdentityMismatch : OpenRefusal::None;
    if (!row) return OpenRefusal::IdentityMissing;
    return p.identityId == want.id ? OpenRefusal::None : OpenRefusal::IdentityMismatch;
}

// Mirrors C1 VersionVerdict.
OpenRefusal VersionVerdict(DbMode mode, int v)
{
    if (v < 0) return OpenRefusal::Io;
    // Schema17 (party award): V17 is an explicit exact-17 read-only open. 17 is above the migration list
    // (PgLatestSchemaVersion() == 16): it is reached only by UpgradePgParty17Explicit, so V17 is decided first.
    if (mode == DbMode::V17) {
        if (v > store::kPgParty17SchemaVersion) return OpenRefusal::NewerThanBuild;
        return v < store::kPgParty17SchemaVersion ? OpenRefusal::BelowRequired : OpenRefusal::None;
    }
    if (v > store::PgLatestSchemaVersion()) return OpenRefusal::NewerThanBuild;
    if (mode == DbMode::V16) {
        if (v > store::kPgExp16SchemaVersion) return OpenRefusal::AboveCap;
        return v < store::kPgExp16SchemaVersion ? OpenRefusal::BelowRequired : OpenRefusal::None;
    }
    // v16 gate (schema16 step C): v16 is known to this build but NOT production; no capped open accepts or
    // migrates it until the EXP16 runtime (steps D/E) is sealed. Same verdict as an unknown newer schema.
    if (v > store::kPgProductionSchemaVersion) return OpenRefusal::NewerThanBuild;
    if (mode == DbMode::V1 && v > kV1SchemaCap) return OpenRefusal::AboveCap;
    if (mode == DbMode::V15 && v > kV15Schema) return OpenRefusal::AboveCap;
    if (mode == DbMode::V15 && v < kV15Schema) return OpenRefusal::BelowRequired;
    return OpenRefusal::None;
}

// The exact protected read-only contract of a capped exact-version open (V16: the Exp16 contract; V17: the Exp16
// contract at 17 plus the party17 contract). Inside the caller's REPEATABLE READ READ ONLY transaction.
bool ValidateExactContractInTx(int version, pg::Conn& c, std::string& detail)
{
    if (version == store::kPgExp16SchemaVersion) return store::ValidatePgExp16SchemaInTx(c, detail);
    if (version == store::kPgParty17SchemaVersion) return store::ValidatePgParty17SchemaInTx(c, detail);
    detail = "no exact contract for this version";
    return false;
}

}  // namespace

// ---------------------------------------------------------------- target

bool operator==(const PgTarget& a, const PgTarget& b)
{
    return a.host == b.host && a.port == b.port && a.dbname == b.dbname && a.user == b.user && a.schemas == b.schemas &&
           SameIdentity(a.identity, b.identity) && a.runtimeConninfo == b.runtimeConninfo;
}

bool operator==(const PgBinding& a, const PgBinding& b) { return a.db == b.db && a.addr == b.addr && a.port == b.port; }

bool ValidPgSchemaName(const std::string& s)
{
    if (s.empty() || s.size() > 63) return false;
    if (!(std::islower(static_cast<unsigned char>(s[0])) || s[0] == '_')) return false;
    for (unsigned char ch : s)
        if (!(std::islower(ch) || std::isdigit(ch) || ch == '_')) return false;
    if (s.rfind("pg_", 0) == 0 || s == "information_schema") return false;
    return true;
}

bool ParsePgTarget(const std::string& spec, PgTarget& out, std::string& error)
{
    out = PgTarget{};
    error.clear();
    const std::string low = Lower(spec);
    if (spec.find('\0') != std::string::npos || spec.find("://") != std::string::npos ||
        low.find("password") != std::string::npos) {
        error = "PostgreSQL target must omit credentials and URI forms";
        return false;
    }
    std::set<std::string> seen;
    bool haveHost = false, havePort = false, haveDb = false, haveSchema = false;
    size_t i = 0;
    while (i < spec.size()) {
        while (i < spec.size() && (spec[i] == ' ' || spec[i] == '\t')) ++i;
        if (i >= spec.size()) break;
        size_t j = i;
        while (j < spec.size() && spec[j] != ' ' && spec[j] != '\t') ++j;
        const std::string tok = spec.substr(i, j - i);
        i = j;
        const size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0) { error = "PostgreSQL target: malformed key=value"; return false; }
        const std::string key = tok.substr(0, eq), val = tok.substr(eq + 1);
        if (!seen.insert(key).second) { error = "PostgreSQL target: duplicate key"; return false; }
        if (val.empty() || val.find_first_of("'\"\\") != std::string::npos) { error = "PostgreSQL target: invalid value"; return false; }
        if (key == "host") {
            if (IsUnixSocketHost(val)) { error = kPgUnixSocketRefused; return false; }
            if (!CanonicalHost(val, out.host)) { error = "PostgreSQL target: invalid host"; return false; }
            haveHost = true;
        } else if (key == "port") {
            if (val.size() > 5 || val[0] == '0') { error = "PostgreSQL target: invalid port"; return false; }
            for (unsigned char ch : val) if (!std::isdigit(ch)) { error = "PostgreSQL target: invalid port"; return false; }
            const long p = std::stol(val);
            if (p < 1 || p > 65535) { error = "PostgreSQL target: invalid port"; return false; }
            out.port = uint16_t(p);
            havePort = true;
        } else if (key == "dbname") {
            if (!NameChars(val)) { error = "PostgreSQL target: invalid dbname"; return false; }
            out.dbname = val;
            haveDb = true;
        } else if (key == "user") {
            if (!NameChars(val)) { error = "PostgreSQL target: invalid user"; return false; }
            out.user = val;
        } else if (key == "schema") {
            if (val.find(',') != std::string::npos) {
                error = "PostgreSQL target: exactly one authoritative schema is required (multi-schema refused)";
                return false;
            }
            if (!ValidPgSchemaName(val)) { error = "PostgreSQL target: invalid schema name"; return false; }
            out.schemas = {val};
            haveSchema = true;
        } else if (key == "identity") {
            if (val == "legacy") out.identity = DbIdentity::Legacy();
            else if (ValidDbInstanceId(val)) out.identity = DbIdentity::Exact(val);
            else { error = "PostgreSQL target: invalid identity"; return false; }
        } else {
            error = "PostgreSQL target: unsupported key (free options/service/hostaddr/URI are refused)";
            return false;
        }
    }
    if (!haveHost || !havePort || !haveDb || !haveSchema) { error = "PostgreSQL target: host, port, dbname and schema are required"; return false; }
    return true;
}

bool ParsePgRuntimeTarget(const std::string& conninfo, const std::string& expectedId, PgTarget& out, std::string& error)
{
    out = PgTarget{};
    if (!ValidDbInstanceId(expectedId)) { error = "Exp16 PostgreSQL needs an exact configured db_instance_id"; return false; }
    std::string bounded;
    if (!pg::PrepareBoundedConninfo(conninfo, bounded, error)) return false;
    char* diagnostic = nullptr;
    std::unique_ptr<PQconninfoOption, decltype(&PQconninfoFree)> parsed(PQconninfoParse(conninfo.c_str(), &diagnostic), &PQconninfoFree);
    if (diagnostic) PQfreemem(diagnostic);
    if (!parsed) { error = "invalid PostgreSQL runtime configuration"; return false; }
    std::map<std::string, std::string> values;
    for (const PQconninfoOption* p = parsed.get(); p->keyword; ++p)
        if (p->val) values[p->keyword] = p->val;
    if (values.count("service")) { error = "Exp16 PostgreSQL requires an explicit endpoint, not a service"; return false; }
    std::string schema, token;
    std::istringstream options(values["options"]);
    while (options >> token) {
        if (token == "-c") { if (!(options >> token)) { error = "invalid PostgreSQL startup options"; return false; } }
        else if (token.rfind("-c", 0) == 0) token.erase(0, 2);
        else continue;
        if (token.rfind("search_path=", 0) != 0) continue;
        if (!schema.empty()) { error = "duplicate PostgreSQL search_path"; return false; }
        std::vector<std::string> names;
        if (!ParseSearchPath(token.substr(12), names) || names.size() != 1) {
            error = "Exp16 PostgreSQL requires one explicit authoritative schema"; return false;
        }
        schema = names[0];
    }
    if (schema.empty()) { error = "Exp16 PostgreSQL requires one explicit search_path"; return false; }
    std::string spec = "host=" + values["host"] + " port=" + values["port"] + " dbname=" + values["dbname"] +
                       " schema=" + schema + " identity=" + expectedId;
    if (values.count("user")) spec += " user=" + values["user"];
    if (!ParsePgTarget(spec, out, error)) return false;
    out.runtimeConninfo = std::move(bounded);
    return true;
}

std::string BuildConninfo(const PgTarget& t)
{
    if (!t.runtimeConninfo.empty()) return t.runtimeConninfo;
    std::string s = "host=" + Quote(t.host) + " port=" + Quote(std::to_string(t.port)) + " dbname=" + Quote(t.dbname);
    if (t.user) s += " user=" + Quote(*t.user);
    std::string path;
    for (size_t i = 0; i < t.schemas.size(); ++i) path += (i ? "," : "") + t.schemas[i];
    s += " connect_timeout='5' options=" + Quote("-csearch_path=" + path + " -cstatement_timeout=5000 -clock_timeout=3000");
    return s;
}

bool ParseSearchPath(const std::string& setting, std::vector<std::string>& out)
{
    out.clear();
    size_t i = 0;
    const size_t n = setting.size();
    if (n == 0) return false;
    while (true) {
        while (i < n && setting[i] == ' ') ++i;
        std::string el;
        if (i < n && setting[i] == '"') {
            const size_t e = setting.find('"', i + 1);
            if (e == std::string::npos) return false;
            el = setting.substr(i + 1, e - i - 1);
            i = e + 1;
        } else {
            const size_t s0 = i;
            while (i < n && setting[i] != ',' && setting[i] != ' ') ++i;
            el = setting.substr(s0, i - s0);
        }
        if (!ValidPgSchemaName(el)) return false;
        out.push_back(el);
        while (i < n && setting[i] == ' ') ++i;
        if (i == n) return true;
        if (setting[i] != ',') return false;
        ++i;
    }
}

bool CheckServerEndpoint(bool addrNull, bool portNull, std::string& why)
{
    if (addrNull || portNull) { why = kPgNullServerEndpoint; return false; }
    return true;
}

bool VerifyBinding(pg::Conn& c, const PgTarget& t, const PgBinding& b0, std::string& why)
{
    pg::Result r = c.Exec(
        "SELECT current_database(), host(inet_server_addr()), inet_server_port(), "
        "current_user, current_setting('search_path'), current_setting('statement_timeout'), "
        "current_setting('lock_timeout'), current_setting('default_transaction_read_only')");
    if (!r.Ok() || r.Rows() != 1) { why = "binding query failed"; return false; }
    if (!CheckServerEndpoint(r.IsNull(0, 1), r.IsNull(0, 2), why)) return false;
    const PgBinding b{r.Text(0, 0), r.Text(0, 1), int(r.I(0, 2))};
    if (b.db != t.dbname) { why = "wrong database"; return false; }
    if (b.port != int(t.port)) { why = "wrong server port"; return false; }
    if (!(b == b0)) { why = "store connection is not on the deployment lock session's server/database"; return false; }
    if (t.user && r.Text(0, 3) != *t.user) { why = "wrong user"; return false; }
    pg::Result s = c.Exec("SELECT s::text FROM unnest(current_schemas(false)) WITH ORDINALITY AS u(s, i) ORDER BY i");
    if (!s.Ok()) { why = "current_schemas query failed"; return false; }
    std::vector<std::string> cur;
    for (int i = 0; i < s.Rows(); ++i) cur.push_back(s.Text(i, 0));
    if (cur != t.schemas) { why = "wrong schema binding (current_schemas)"; return false; }
    std::vector<std::string> sp;
    if (!ParseSearchPath(r.Text(0, 4), sp) || sp != t.schemas) { why = "wrong schema binding (search_path)"; return false; }
    if (r.Text(0, 5) != "5s" || r.Text(0, 6) != "3s") { why = "foreign startup options (timeouts)"; return false; }
    if (r.Text(0, 7) != "off") { why = "foreign startup options (read only)"; return false; }
    return true;
}

// ---------------------------------------------------------------- session

std::unique_ptr<DeploymentSession> DeploymentSession::Acquire(const PgTarget& target, deploy::LockMode mode,
                                                              deploy::LockStatus& status, std::string& error)
{
    if (target.schemas.size() != 1 || !ValidPgSchemaName(target.schemas[0]) || target.port == 0) {
        status = deploy::LockStatus::Error;
        error = "invalid PostgreSQL target";
        return nullptr;
    }
    const std::string key = target.identity.legacy ? "legacy" : target.identity.id;
    auto lock = deploy::PgDeployLock::Acquire(BuildConninfo(target), key, mode, status, error);
    if (!lock) return nullptr;
    PgBinding b;
    if (!lock->ServerBinding(b.db, b.addr, b.port) || b.db != target.dbname || b.port != int(target.port) ||
        b.addr == "unix") {
        status = deploy::LockStatus::Error;
        error = "deployment lock session is not on the configured database/port";
        return nullptr;
    }
    return std::unique_ptr<DeploymentSession>(new DeploymentSession(std::move(lock), target, b));
}

// ---------------------------------------------------------------- probe

std::vector<std::string> PgExpectedRelations(int version)
{
    // Tables created by kPgMigrations[v-1] (PgWorldStore.cpp); v15 only alters/rebuilds existing tables; v16 (EXP16,
    // explicit upgrade only) adds the profile and audit tables.
    static const std::vector<std::pair<int, const char*>> kIntro = {
        {0, "mmo_schema_version"},
        {1, "accounts"}, {1, "characters"}, {1, "inventory"}, {1, "equipment"},
        {2, "guilds"}, {2, "guild_members"},
        {3, "world_regions"}, {3, "world_events"}, {3, "world_entities"}, {3, "world_ground_items"},
        {3, "world_kills"}, {3, "world_requests"},
        {4, "registry_node_policy"}, {4, "registry_nodes"}, {4, "registry_boots"}, {4, "registry_boot_admissions"},
        {4, "registry_request_log"}, {4, "region_ready_proof"},
        {5, "character_leases"},
        {7, "social_messages"}, {7, "social_mailboxes"}, {7, "social_outbox"}, {7, "social_inbox"},
        {7, "social_sender_limits"},
        {9, "character_applied_ops"},
        {10, "social_sender_dedup_floor"},
        {12, "transfer_tickets"},
        {13, "world_ground_item_loot"},
        {14, "party_auth_counters"}, {14, "party_auth_parties"}, {14, "party_auth_members"},
        {14, "party_auth_invites"}, {14, "party_auth_presence"}, {14, "party_auth_sessions"},
        {14, "party_auth_requests"},
        {16, "mmo_exp_profile"}, {16, "mmo_exp16_migration"},
    };
    std::vector<std::string> out;
    for (const auto& [v, name] : kIntro)
        if (v <= version) out.push_back(name);
    return out;
}

const char* ToString(ProbeStatus s)
{
    switch (s) {
    case ProbeStatus::Ok: return "Ok";
    case ProbeStatus::ProtocolMisuse: return "ProtocolMisuse";
    case ProbeStatus::Io: return "Io";
    }
    return "Unknown";
}

ProbeStatus ProbeStateInTx(pg::Conn& c, const std::string& schema, PgProbe& out)
{
    out = PgProbe{};
    if (!c.Healthy()) return ProbeStatus::Io;
    if (c.Idle()) return ProbeStatus::ProtocolMisuse;  // no statement sent
    if (!ValidPgSchemaName(schema)) return ProbeStatus::ProtocolMisuse;
    auto reg = [&](const std::string& rel, bool& exists) {
        std::string v;
        if (!One(c, "SELECT to_regclass($1) IS NOT NULL", {pg::Param::T(schema + "." + rel)}, v)) return false;
        exists = v == "t";
        return true;
    };
    std::string n;
    if (!One(c, "SELECT count(*) FROM pg_class WHERE relnamespace = (SELECT oid FROM pg_namespace WHERE nspname = $1)",
             {pg::Param::T(schema)}, n))
        return ProbeStatus::Io;
    out.ownRelations = std::atoi(n.c_str());
    if (!reg("mmo_schema_version", out.versionTable)) return ProbeStatus::Io;
    bool idTable = false;
    if (!reg("mmo_db_identity", idTable)) return ProbeStatus::Io;
    if (out.versionTable) {
        pg::Result v = c.Exec("SELECT version FROM " + schema + ".mmo_schema_version");
        if (!v.Ok()) return ProbeStatus::Io;
        if (v.Rows() != 1 || v.IsNull(0, 0) || v.I(0, 0) < 0 || v.I(0, 0) > 1000) out.versionBad = true;
        else out.version = int(v.I(0, 0));
    }
    if (idTable) {
        pg::Result r = c.Exec("SELECT k, db_instance_id FROM " + schema + ".mmo_db_identity");
        if (!r.Ok()) out.identity = PgIdentityState::Bad;
        else if (r.Rows() == 0) out.identity = PgIdentityState::TableNoRow;
        else if (r.Rows() == 1 && r.I(0, 0) == 1 && !r.IsNull(0, 1) && ValidDbInstanceId(r.Text(0, 1))) {
            out.identity = PgIdentityState::Row;
            out.identityId = r.Text(0, 1);
        } else {
            out.identity = PgIdentityState::Bad;
        }
        if (!c.Healthy()) return ProbeStatus::Io;
    }
    if (out.versionTable && !out.versionBad) {
        for (const std::string& rel : PgExpectedRelations(out.version < store::PgLatestSchemaVersion() ? out.version : store::PgLatestSchemaVersion())) {
            bool e = false;
            if (!reg(rel, e)) return ProbeStatus::Io;
            if (!e) out.missing.push_back(rel);
        }
    }
    return c.Healthy() && !c.InFailedTx() ? ProbeStatus::Ok : ProbeStatus::Io;
}

// ---------------------------------------------------------------- open

std::unique_ptr<pg::Conn> OpenCappedPg(DeploymentSession& session, const PgTarget& target, const CapPolicy& policy,
                                       OpenRefusal& why, std::string& detail)
{
    why = OpenRefusal::Config;
    detail.clear();
    // 0. Policy / target (before any connection).
    // V16 is an explicit exact16 read-only open; creation/migration remain exclusive to their offline tools.
    // V17 (schema17 party award) is the same explicit exact read-only open at 17 plus the party17 contract.
    if (policy.mode != DbMode::V1 && policy.mode != DbMode::V15 && policy.mode != DbMode::V16 && policy.mode != DbMode::V17) { detail = "mode not supported by the PostgreSQL opener"; return nullptr; }
    if ((policy.mode == DbMode::V15 || policy.mode == DbMode::V16 || policy.mode == DbMode::V17) && policy.expected.legacy) { detail = "V15/V16/V17 requires an exact db_instance_id"; return nullptr; }
    if (!policy.expected.legacy && !ValidDbInstanceId(policy.expected.id)) { detail = "malformed db_instance_id"; return nullptr; }
    if (policy.allowCreate && !(policy.mode == DbMode::V1 && policy.expected.legacy)) {
        detail = "create is allowed only in V1 with legacy identity";
        return nullptr;
    }
    if (target.schemas.size() != 1 || !ValidPgSchemaName(target.schemas[0])) { detail = "exactly one authoritative schema"; return nullptr; }
    if (!SameIdentity(policy.expected, target.identity)) { detail = "policy identity differs from the target"; return nullptr; }
    if (session.Mode() != deploy::LockMode::Shared && session.Mode() != deploy::LockMode::Exclusive) return nullptr;
    if (session.Target() != target) { detail = "target differs from the deployment session's target"; return nullptr; }
    const std::string& schema = target.schemas[0];
    const int64_t key = session.Key();
    const bool keyFence = !pg::testing::DeployKeyFenceDisabled();

    // 1. BIND (autocommit).
    std::string ci = BuildConninfo(target);
    {
        std::lock_guard<std::mutex> g(g_seamMu);
        if (g_conninfoOverride) ci = g_conninfoOverride(ci);
    }
    std::string err;
    auto c = pg::Conn::Open(ci, err);
    if (!c) { why = OpenRefusal::Io; detail = "cannot connect to PostgreSQL"; return nullptr; }
    if (!VerifyBinding(*c, target, session.Binding(), detail)) { why = OpenRefusal::Config; return nullptr; }
    if (!c->Run("SET default_transaction_isolation = 'read committed'")) { why = OpenRefusal::Io; detail = "session setup failed"; return nullptr; }
    auto io = [&](const char* d) { why = c->Healthy() ? why : OpenRefusal::Io; detail = d; return nullptr; };
    std::string v;
    // 2. K: session shared for the connection lifetime.
    if (keyFence) {
        if (!One(*c, "SELECT pg_try_advisory_lock_shared($1::int8)", {pg::Param::I(key)}, v)) { why = OpenRefusal::Io; return io("deploy key query failed"); }
        if (v != "t") { why = OpenRefusal::LockBusy; detail = "deployment key held exclusively"; return nullptr; }
    }
    // 3. S: session exclusive (bounded by lock_timeout = 3s).
    if (!c->Exec("SELECT pg_advisory_lock($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)}).Ok()) {
        why = c->Healthy() ? OpenRefusal::LockBusy : OpenRefusal::Io;
        detail = "schema serializer busy";
        return nullptr;
    }
    // 4. PRECHECK: READ ONLY READ COMMITTED, no DDL.
    if (!c->Run("BEGIN ISOLATION LEVEL READ COMMITTED READ ONLY")) { why = OpenRefusal::Io; return io("precheck BEGIN failed"); }
    PgProbe p;
    ProbeStatus ps = ProbeStateInTx(*c, schema, p);
    std::string inject;
    {
        std::lock_guard<std::mutex> g(g_seamMu);
        inject = g_injectSql;
    }
    if (ps == ProbeStatus::Ok && !inject.empty() && !c->Run(inject)) ps = ProbeStatus::Io;
    if (ps != ProbeStatus::Ok || !Commit(*c)) {
        Rollback(*c);
        why = OpenRefusal::Io;
        detail = inject.empty() ? "precheck failed" : "precheck failed: " + c->LastFailure().substr(0, 5);
        return nullptr;
    }
    // Decision (R3 §2.4, version-aware inventory, C1 verdict names).
    const DbMode mode = policy.mode;
    // Exact protected modes: V16 (16) and V17 (17); both read-only, REPEATABLE READ validated, never migrated.
    const bool exact = mode == DbMode::V16 || mode == DbMode::V17;
    const int exactVersion = mode == DbMode::V17 ? store::kPgParty17SchemaVersion : store::kPgExp16SchemaVersion;
    bool create = false;
    int from = 0;
    if (!p.versionTable) {
        if (p.identity != PgIdentityState::Absent || p.ownRelations != 0) { why = OpenRefusal::Config; detail = "schema is not empty but has no version table (foreign or broken)"; return nullptr; }
        if (!policy.allowCreate) { why = OpenRefusal::IdentityMissing; detail = "schema not initialized"; return nullptr; }
        create = true;
    } else {
        if (p.versionBad) { why = OpenRefusal::Config; detail = "corrupt schema version table"; return nullptr; }
        if (OpenRefusal r = VersionVerdict(mode, p.version); r != OpenRefusal::None) { why = r; detail = "schema version outside the cap"; return nullptr; }
        if (!p.missing.empty()) { why = OpenRefusal::Config; detail = "schema incomplete for its version: " + p.missing.front(); return nullptr; }
        if ((mode == DbMode::V15 || exact) && p.identity == PgIdentityState::Absent) { why = OpenRefusal::IdentityMissing; detail = "identity table missing"; return nullptr; }
        if (OpenRefusal r = IdentityVerdict(policy.expected, p); r != OpenRefusal::None) { why = r; detail = "identity refused"; return nullptr; }
        from = p.version;
    }
    {
        std::function<void(int)> h;
        {
            std::lock_guard<std::mutex> g(g_seamMu);
            h = g_afterPrecheck;
        }
        if (h) h(c->BackendPid());
    }
    // 5. MIGRATE (V1 only, up to 14), one transaction per step.
    if (create) {
        Step s = MigrationTx(*c, schema, key, true, 0, policy.expected, err);
        if (s != Step::Ok) { why = s == Step::Refused ? OpenRefusal::Config : OpenRefusal::Io; detail = err; return nullptr; }
        from = 0;
    }
    if (mode == DbMode::V1) {
        for (int ver = from; ver < kV1SchemaCap; ++ver) {
            Step s = MigrationTx(*c, schema, key, false, ver, policy.expected, err);
            if (s != Step::Ok) { why = s == Step::Refused ? OpenRefusal::Config : OpenRefusal::Io; detail = err; return nullptr; }
        }
    }
    // 6. FINAL GUARD: one RC guard transaction (xact shared K, xact shared S, version + identity).
    pg::CapFence fence;
    fence.deployKey = key;
    fence.schema = schema;
    fence.minVersion = mode == DbMode::V1 ? kV1SchemaCap : (exact ? exactVersion : kV15Schema);
    fence.maxVersion = fence.minVersion;
    fence.legacy = policy.expected.legacy;
    fence.id = policy.expected.id;
    {
        if (!c->Run(exact ? "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY" : "BEGIN ISOLATION LEVEL READ COMMITTED")) {
            why = OpenRefusal::Io; return io("guard BEGIN failed");
        }
        bool ok = true;
        if (keyFence) ok = One(*c, "SELECT pg_try_advisory_xact_lock_shared($1::int8)", {pg::Param::I(key)}, v) && v == "t";
        ok = ok && c->Exec("SELECT pg_advisory_xact_lock_shared($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)}).Ok();
        PgProbe g;
        ok = ok && ProbeStateInTx(*c, schema, g) == ProbeStatus::Ok && g.versionTable && !g.versionBad &&
             g.version == fence.minVersion && g.missing.empty() && IdentityVerdict(policy.expected, g) == OpenRefusal::None;
        if (ok && exact) ok = ValidateExactContractInTx(exactVersion, *c, detail);
        if (!ok || !Commit(*c)) { Rollback(*c); why = c->Healthy() ? OpenRefusal::Config : OpenRefusal::Io; detail = "final guard refused"; return nullptr; }
    }
    // 7. Release S (session); K stays for the connection lifetime.
    if (!One(*c, "SELECT pg_advisory_unlock($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)}, v) || v != "t") {
        why = OpenRefusal::Io;
        detail = "schema serializer release failed";
        return nullptr;  // closing the connection releases every session lock
    }
    // Install the fence + reconnect hook: Reset() re-verifies binding, re-acquires shared K, re-reads identity.
    pg::CapFenceInstaller::Install(*c, fence);
    const PgTarget tgt = target;
    const PgBinding b0 = session.Binding();
    c->SetOnConnect([tgt, b0, fence](pg::Conn& conn, std::string& e) {
        if (!VerifyBinding(conn, tgt, b0, e)) return false;
        if (!conn.Run("SET default_transaction_isolation = 'read committed'")) { e = "session setup failed"; return false; }
        std::string got;
        if (!pg::testing::DeployKeyFenceDisabled()) {
            if (!One(conn, "SELECT pg_try_advisory_lock_shared($1::int8)", {pg::Param::I(fence.deployKey)}, got) || got != "t") {
                e = "deployment key not re-acquired";
                return false;
            }
        }
        // v16 = any exact protected cap (16, or 17 for party17): serializer-protected readonly revalidation.
        const bool v16 = fence.minVersion == store::kPgExp16SchemaVersion || fence.minVersion == store::kPgParty17SchemaVersion;
        // Take serializer protection before the validation snapshot. Failure poisons/closes this connection,
        // releasing its session grants; successful reconnect explicitly releases S after the readonly commit.
        if (v16 && !conn.Exec("SELECT pg_advisory_lock_shared($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)}).Ok()) {
            e = "schema serializer recheck failed"; return false;
        }
        if (!conn.Run(v16 ? "BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY" : "BEGIN ISOLATION LEVEL READ COMMITTED READ ONLY")) {
            e = "identity recheck failed"; return false;
        }
        PgProbe pr;
        DbIdentity want = fence.legacy ? DbIdentity::Legacy() : DbIdentity::Exact(fence.id);
        bool ok = ProbeStateInTx(conn, fence.schema, pr) == ProbeStatus::Ok && IdentityVerdict(want, pr) == OpenRefusal::None;
        if (ok && v16) {
            ok = pr.versionTable && !pr.versionBad && pr.version == fence.minVersion && pr.missing.empty() &&
                 ValidateExactContractInTx(fence.minVersion, conn, e);
        }
        if (!Commit(conn)) { e = "identity recheck failed"; return false; }
        if (v16 && (!One(conn, "SELECT pg_advisory_unlock_shared($1::int8)", {pg::Param::I(pg::kSchemaSerializerKey)}, got) || got != "t")) {
            e = "schema serializer release failed"; return false;
        }
        if (!ok) e = "identity or schema/profile changed";
        return ok;
    });
    why = OpenRefusal::None;
    return c;
}

int PgMigrateV15(const std::string& targetSpec, std::string& detail)
{
    (void)targetSpec;  // deliberately not parsed or used: refused before any lock, connection, backup or write
    detail = "PG migrate-v15 unsupported: deferred pending restore acceptance";
    return kPgMigrateDeferredExit;
}

namespace pgcap_testing {
void SetAfterPrecheckHook(std::function<void(int)> hook) { std::lock_guard<std::mutex> g(g_seamMu); g_afterPrecheck = std::move(hook); }
void SetPrecheckInjectSql(std::string sql) { std::lock_guard<std::mutex> g(g_seamMu); g_injectSql = std::move(sql); }
void SetConninfoOverride(std::function<std::string(const std::string&)> f) { std::lock_guard<std::mutex> g(g_seamMu); g_conninfoOverride = std::move(f); }
bool MigrationStep(pg::Conn& c, const std::string& schema, int64_t deployKey, int expectVersion,
                   const DbIdentity& expectIdentity, std::string& error)
{
    return MigrationTx(c, schema, deployKey, false, expectVersion, expectIdentity, error) == Step::Ok;
}
}  // namespace pgcap_testing

}  // namespace mmo::persist
