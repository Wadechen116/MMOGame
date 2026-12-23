// R-32: trusted exact-id open for the offline/operator tools on an IDENTIFIED v15 SQLite database (one that has an
// mmo_db_identity row after `MMOGameServer --upgrade-schema`). Same rule as MMOGameServer --db-instance-id:
//   no id -> capped Legacy15 (refuses the identified db), valid id -> capped V15 + Exact(id), malformed -> refused.
// Covered: OpenRegistryBackend (the registry opener used by MMORegistry and mmoctl), the real gmctl / mmoctl
// processes, and the MMORegistry CLI parse/config gate (its backend is opened lazily per authenticated request through
// the same OpenRegistryBackend call, covered directly here).
// Usage: r32_identified_v15_tools_tests <scratch dir> <MMOGameServer> <gmctl> <mmoctl> [<MMORegistry>]
#include "CappedOpen.h"
#include "Persistence.h"
#include "SchemaUpgrade.h"
#include "sqlite3.h"
#include "../../Server/Services/RegistryBackendFactory.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>

using namespace mmo;
using namespace mmo::persist;
namespace fs = std::filesystem;
using services::OpenRegistryBackend;
using services::RegistryBackendError;

static int g_fail = 0, g_pass = 0;
static void Check(bool ok, const std::string& name, const std::string& detail = {})
{
    if (ok) { ++g_pass; std::printf("PASS: %s\n", name.c_str()); }
    else { ++g_fail; std::printf("FAIL: %s %s\n", name.c_str(), detail.c_str()); }
    std::fflush(stdout);
}

static std::string g_dir;
static std::string P(const std::string& n) { return (fs::path(g_dir) / n).string(); }
static std::string ReadAll(const std::string& p)
{
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
static int RunCmd(const std::string& cmd)
{
#ifdef _WIN32
    return std::system(("\"" + cmd + "\"").c_str());
#else
    int rc = std::system(cmd.c_str());
    if (rc != -1 && WIFEXITED(rc)) rc = WEXITSTATUS(rc);
    return rc;
#endif
}
// Runs `"exe" args > log 2>&1`; returns the exit code, output in `out`.
static int Run(const std::string& exe, const std::string& args, const std::string& logName, std::string& out)
{
    const std::string log = P(logName);
    const int rc = RunCmd("\"" + exe + "\" " + args + " > \"" + log + "\" 2>&1");
    out = ReadAll(log);
    return rc;
}

static int RawUserVersion(const std::string& p)
{
    sqlite3* h = nullptr;
    int v = -1;
    if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, "PRAGMA user_version", -1, &s, nullptr) == SQLITE_OK && sqlite3_step(s) == SQLITE_ROW)
            v = sqlite3_column_int(s, 0);
        sqlite3_finalize(s);
    }
    sqlite3_close_v2(h);
    return v;
}
static std::string RawIdentity(const std::string& p)
{
    sqlite3* h = nullptr;
    std::string id = "<none>";
    if (sqlite3_open_v2(p.c_str(), &h, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(h, "SELECT db_instance_id FROM mmo_db_identity", -1, &s, nullptr) == SQLITE_OK &&
            sqlite3_step(s) == SQLITE_ROW)
            id = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        sqlite3_finalize(s);
    }
    sqlite3_close_v2(h);
    return id;
}
static std::string FileBytes(const std::string& p) { return ReadAll(p); }

static const char* kId = "r32-ident-0001";
static const char* kWrongId = "r32-ident-0002";
static const char* kMalformed = "bad id!";  // space and '!' are outside [A-Za-z0-9_-]
static const char* kShort = "short";        // < 8 chars

// v14 (with one account) -> real `MMOGameServer --upgrade-schema --db-instance-id kId` -> identified v15.
static bool MakeIdentifiedV15(const std::string& server, const std::string& db, const std::string& tag)
{
    {
        auto d = Database::OpenAtVersionForTest(db, 14);
        if (!d || d.value()->SchemaVersion() != 14) return false;
        AccountRepo acc(*d.value(), 1000);
        if (!acc.Create("r32_user", "password1")) return false;
    }
    std::string why;
    const std::string bk = P("bk_" + tag);
    if (!upgrade::CreatePrivateDirectory(bk, why)) return false;
    std::string out;
    const int rc = Run(server, "--upgrade-schema \"" + db + "\" --backup-dir \"" + bk + "\" --db-instance-id " + kId,
                       "upgrade_" + tag + ".log", out);
    return rc == 0 && RawUserVersion(db) == 15 && RawIdentity(db) == kId;
}

static void FactoryCases(const std::string& server)
{
    const std::string db = P("factory_ident.db");
    Check(MakeIdentifiedV15(server, db, "factory"), "factory: identified v15 fixture (upgrade-schema with id)");
    const std::string before = FileBytes(db);
    auto refused = [&](const std::optional<std::string>& id, RegistryBackendError want, const std::string& label) {
        std::string err;
        RegistryBackendError f = RegistryBackendError::None;
        auto b = OpenRegistryBackend(db, err, {}, &f, id);
        Check(!b && f == want, label, err);
        Check(FileBytes(db) == before, label + ": file unchanged");
    };
    refused(std::nullopt, RegistryBackendError::Refused, "factory: no id refuses the identified v15 (Legacy15)");
    refused(std::string(kWrongId), RegistryBackendError::Refused, "factory: wrong id refused");
    refused(std::string(kMalformed), RegistryBackendError::InvalidConfiguration, "factory: malformed id refused");
    refused(std::string(kShort), RegistryBackendError::InvalidConfiguration, "factory: too-short id refused");
    refused(std::string(), RegistryBackendError::InvalidConfiguration, "factory: empty id refused");
    {
        std::string err;
        RegistryBackendError f = RegistryBackendError::None;
        auto b = OpenRegistryBackend("postgres:host=127.0.0.1 port=1 dbname=x", err, {}, &f, std::string(kId));
        Check(!b && f == RegistryBackendError::InvalidConfiguration, "factory: postgres + id refused before connecting", err);
    }
    {
        std::string err;
        RegistryBackendError f = RegistryBackendError::None;
        auto b = OpenRegistryBackend(db, err, {}, &f, std::string(kId));
        Check(b != nullptr && f == RegistryBackendError::None, "factory: correct id opens (V15 Exact)", err);
        if (b) Check(b->Get()->SetPolicy(7, services::ControlRole::Map, true) == store::WErr::Ok,
                     "factory: write through the exact-id backend");
    }
    Check(RawUserVersion(db) == 15 && RawIdentity(db) == kId, "factory: schema/identity unchanged after use");
    // A legacy (unidentified) v15 still opens with no id and is refused with an id (never auto-matched).
    const std::string legacy = P("factory_legacy.db");
    {
        std::string err;
        RegistryBackendError f = RegistryBackendError::None;
        auto b = OpenRegistryBackend(legacy, err, {}, &f);
        Check(b != nullptr, "factory: no id still creates/opens a legacy v15", err);
    }
    {
        std::string err;
        RegistryBackendError f = RegistryBackendError::None;
        auto b = OpenRegistryBackend(legacy, err, {}, &f, std::string(kId));
        Check(!b && f == RegistryBackendError::Refused, "factory: id on an unidentified v15 refused", err);
    }
    {
        std::string err;
        RegistryBackendError f = RegistryBackendError::None;
        auto b = OpenRegistryBackend(P("factory_missing.db"), err, {}, &f, std::string(kId));
        Check(!b && !fs::exists(P("factory_missing.db")), "factory: id never creates a missing file", err);
    }
}

static void GmctlCases(const std::string& server, const std::string& gmctl)
{
    const std::string db = P("gmctl_ident.db");
    Check(MakeIdentifiedV15(server, db, "gmctl"), "gmctl: identified v15 fixture");
    const std::string q = "\"" + db + "\"";
    std::string out;
    const std::string before = FileBytes(db);
    int rc = Run(gmctl, "provision --db " + q + " --offline", "gm_noid.log", out);
    Check(rc == 1 && out.find("Legacy15") != std::string::npos, "gmctl: no id refused (exit 1)", out);
    rc = Run(gmctl, "provision --db " + q + " --db-instance-id " + kWrongId + " --offline", "gm_wrong.log", out);
    Check(rc == 1 && out.find("IdentityMismatch") != std::string::npos, "gmctl: wrong id refused (exit 1)", out);
    rc = Run(gmctl, "provision --db " + q + " --db-instance-id \"" + kMalformed + "\" --offline", "gm_bad.log", out);
    Check(rc == 2 && out.find("usage:") != std::string::npos, "gmctl: malformed id refused (exit 2)", out);
    rc = Run(gmctl, "provision --db " + q + " --db-instance-id " + kShort + " --offline", "gm_short.log", out);
    Check(rc == 2, "gmctl: too-short id refused (exit 2)", out);
    rc = Run(gmctl, "provision --db " + q + " --db-instance-id " + kId + " --db-instance-id " + kId + " --offline",
             "gm_dup.log", out);
    Check(rc == 2, "gmctl: duplicate --db-instance-id refused (exit 2)", out);
    rc = Run(gmctl, "show 1 --db " + q + " --db-instance-id " + kId, "gm_show_id.log", out);
    Check(rc == 2, "gmctl: --db-instance-id with show refused (exit 2)", out);
    rc = Run(gmctl, "provision --db \"postgres:host=127.0.0.1 port=1 dbname=x\" --db-instance-id " + std::string(kId) +
             " --offline", "gm_pg.log", out);
    Check(rc == 2, "gmctl: --db-instance-id with postgres refused (exit 2)", out);
    Check(FileBytes(db) == before, "gmctl: refusals left the file unchanged");
    rc = Run(gmctl, "provision --db " + q + " --db-instance-id " + kId + " --offline", "gm_ok.log", out);
    Check(rc == 0, "gmctl: correct id provisions (exit 0)", out);
    rc = Run(gmctl, "grant 1 2 --db " + q + " --db-instance-id " + kId + " --offline", "gm_grant.log", out);
    Check(rc == 0 && out.find("gm_level 2") != std::string::npos, "gmctl: correct id grants", out);
    rc = Run(gmctl, "show 1 --db " + q, "gm_show.log", out);
    Check(rc == 0 && out.find("gm_level 2") != std::string::npos, "gmctl: grant visible to show", out);
    rc = Run(gmctl, "revoke 1 --db " + q + " --offline", "gm_revoke_noid.log", out);
    Check(rc == 1, "gmctl: revoke without id still refused", out);
    rc = Run(gmctl, "revoke 1 --db " + q + " --db-instance-id " + kId + " --offline", "gm_revoke.log", out);
    Check(rc == 0 && out.find("gm_level 0") != std::string::npos, "gmctl: correct id revokes", out);
    Check(RawUserVersion(db) == 15 && RawIdentity(db) == kId, "gmctl: schema/identity unchanged");
    // The exclusive lock is still taken with an id: a held shared lock (a running server) -> Busy, refused.
    {
        std::unique_ptr<deploy::FileDeployLock> lock;
        OpenRefusal why = OpenRefusal::None;
        std::string detail;
        auto held = OpenCappedAcquire(db, CapPolicy{DbMode::V15, DbIdentity::Exact(kId), false}, lock, why, detail);
        Check(held != nullptr, "gmctl: test holds the shared deployment lock (V15 Exact)", detail);
        rc = Run(gmctl, "grant 1 1 --db " + q + " --db-instance-id " + kId + " --offline", "gm_busy.log", out);
        Check(rc == 1 && out.find("Busy") != std::string::npos, "gmctl: correct id but server holds lock -> Busy", out);
    }
}

static void MmoctlCases(const std::string& server, const std::string& mmoctl)
{
    const std::string db = P("mmoctl_ident.db");
    Check(MakeIdentifiedV15(server, db, "mmoctl"), "mmoctl: identified v15 fixture");
    const std::string base = "policy --db \"sqlite:" + db + "\" --node 5 --role map --enabled true";
    std::string out;
    const std::string before = FileBytes(db);
    int rc = Run(mmoctl, base, "mc_noid.log", out);
    Check(rc == 1 && out.find("OpenFailed") != std::string::npos, "mmoctl: no id refused (exit 1)", out);
    rc = Run(mmoctl, base + " --db-instance-id " + kWrongId, "mc_wrong.log", out);
    Check(rc == 1 && out.find("OpenFailed") != std::string::npos, "mmoctl: wrong id refused (exit 1)", out);
    rc = Run(mmoctl, base + " --db-instance-id \"" + kMalformed + "\"", "mc_bad.log", out);
    Check(rc == 2 && out.find("InvalidConfiguration") != std::string::npos, "mmoctl: malformed id refused (exit 2)", out);
    rc = Run(mmoctl, base + " --db-instance-id " + kShort, "mc_short.log", out);
    Check(rc == 2, "mmoctl: too-short id refused (exit 2)", out);
    rc = Run(mmoctl, base + " --db-instance-id " + kId + " --db-instance-id " + kId, "mc_dup.log", out);
    Check(rc == 2, "mmoctl: duplicate --db-instance-id refused (exit 2)", out);
    rc = Run(mmoctl, "policy --db \"postgres:host=127.0.0.1 port=1 dbname=x\" --node 5 --role map --enabled true "
             "--db-instance-id " + std::string(kId), "mc_pg.log", out);
    Check(rc == 2, "mmoctl: --db-instance-id with postgres refused (exit 2)", out);
    Check(FileBytes(db) == before, "mmoctl: refusals left the file unchanged");
    rc = Run(mmoctl, base + " --db-instance-id " + kId, "mc_ok.log", out);
    Check(rc == 0 && out.find("\"status\":\"Ok\"") != std::string::npos, "mmoctl: correct id policy Ok", out);
    rc = Run(mmoctl, "admit --db \"" + db + "\" --db-instance-id " + kId +
             " --node 5 --boot 1 --grant-id 1 --role map --ttl-ms 60000 --expected-epoch 0", "mc_admit.log", out);
    Check(rc == 0 && out.find("\"operation\":\"admit\"") != std::string::npos, "mmoctl: correct id admit runs", out);
    Check(RawUserVersion(db) == 15 && RawIdentity(db) == kId, "mmoctl: schema/identity unchanged");
}

static void RegistryCliCases(const std::string& registry)
{
    // All other flags valid but the TLS files do not exist: an accepted config gets past parsing and fails to
    // start (exit 1, no usage text); a rejected --db-instance-id is a usage/config error (exit 2).
    const std::string db = P("registry_cli.db");
    const std::string common = " --listen 127.0.0.1 --port 1 --node-id 1 --boot-id 1 --ca \"" + P("no_ca.pem") +
        "\" --cert \"" + P("no_cert.pem") + "\" --key \"" + P("no_key.pem") + "\" --peer 2:Map";
    std::string out;
    int rc = Run(registry, "--db \"" + db + "\" --db-instance-id \"" + kMalformed + "\"" + common, "rg_bad.log", out);
    Check(rc == 2 && out.find("Usage:") != std::string::npos, "MMORegistry: malformed id refused (exit 2)", out);
    rc = Run(registry, "--db \"" + db + "\" --db-instance-id " + kShort + common, "rg_short.log", out);
    Check(rc == 2, "MMORegistry: too-short id refused (exit 2)", out);
    rc = Run(registry, "--db \"" + db + "\" --db-instance-id " + kId + " --db-instance-id " + kId + common, "rg_dup.log", out);
    Check(rc == 2, "MMORegistry: duplicate id refused (exit 2)", out);
    rc = Run(registry, "--db \"postgres:host=127.0.0.1 port=1 dbname=x\" --db-instance-id " + std::string(kId) + common,
             "rg_pg.log", out);
    Check(rc == 2 && out.find("rejected") != std::string::npos, "MMORegistry: id with postgres rejected (exit 2)", out);
    rc = Run(registry, "--db \"" + db + "\" --db-instance-id " + kId + common, "rg_ok.log", out);
    Check(rc == 1 && out.find("Usage:") == std::string::npos, "MMORegistry: valid id parsed (fails later only on TLS)", out);
    rc = Run(registry, "--help", "rg_help.log", out);
    Check(rc == 0 && out.find("--db-instance-id") != std::string::npos, "MMORegistry: --help documents --db-instance-id", out);
    Check(!fs::exists(db), "MMORegistry: no database file touched by CLI parsing");
}

int main(int argc, char** argv)
{
    if (argc < 5) { std::fprintf(stderr, "usage: r32_identified_v15_tools_tests <dir> <server> <gmctl> <mmoctl> [<registry>]\n"); return 2; }
    g_dir = (fs::path(argv[1]) / "r32_tools").string();
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    FactoryCases(argv[2]);
    GmctlCases(argv[2], argv[3]);
    MmoctlCases(argv[2], argv[4]);
    if (argc >= 6) RegistryCliCases(argv[5]);
    else std::printf("SKIP: MMORegistry not built (MMO_BUILD_NODE_CHANNEL=OFF)\n");
    std::string out;
    Check(Run(argv[3], "", "gm_usage.log", out) == 2 && out.find("--db-instance-id") != std::string::npos,
          "gmctl: usage documents --db-instance-id", out);
    Check(Run(argv[4], "--help", "mc_help.log", out) == 0 && out.find("--db-instance-id") != std::string::npos,
          "mmoctl: --help documents --db-instance-id", out);
    std::printf("\n%d passed, %d failed\n", g_pass, g_fail);
    if (g_fail == 0) fs::remove_all(g_dir, ec);
    return g_fail == 0 ? 0 : 1;
}
