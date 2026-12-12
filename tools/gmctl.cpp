// gmctl: GM extension provisioning and GM grants (owner: Claude lane). Trusted local operator CLI, not a network API.
//
//   gmctl provision --db URL --offline
//   gmctl grant <account_id> <1|2> --db URL --offline
//   gmctl revoke <account_id> --db URL --offline
//   gmctl show <account_id> --db URL
//
// URL: the game server's --db value (a SQLite path / sqlite:<path>, or postgres:<conninfo without password>;
// libpq takes the password from PGPASSWORD / PGPASSFILE, never argv).
// The gm_accounts / gm_extension tables (extension version persist::kGmExtensionVersion) exist ONLY after
// `provision`; no server ever creates them. Writes (provision / grant / revoke) must run while every map server on
// this database is stopped. For SQLite this is PROVEN: writes take the exclusive deployment lock (DeployLock.h),
// which every --gm-commands server holds shared; Busy -> refused. PostgreSQL: --offline is the operator's statement
// (no server holds the PG deployment lock on main yet; see .claude/proposals/gm-commands-impl.md).
// A grant takes effect at the account's next login (gm_level is read once per login).
// Exit: 0 ok, 1 store refused / failed, 2 usage.
#include "DeployLock.h"
#include "GameStore.h"
#include "StoreFactory.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

namespace {

bool ParseId(const char* s, int64_t& out)
{
    if (!s || !*s || std::strlen(s) > 18) return false;
    int64_t v = 0;
    for (const char* p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (*p - '0');
    }
    if (v <= 0) return false;
    out = v;
    return true;
}

int Usage()
{
    std::fprintf(stderr,
        "usage: gmctl provision --db URL --offline\n"
        "       gmctl grant <account_id> <1|2> --db URL --offline\n"
        "       gmctl revoke <account_id> --db URL --offline\n"
        "       gmctl show <account_id> --db URL\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) return Usage();
    const std::string op = argv[1];
    int positional = 0;
    if (op == "provision") positional = 0;
    else if (op == "grant") positional = 2;
    else if (op == "revoke" || op == "show") positional = 1;
    else return Usage();
    if (argc < 2 + positional) return Usage();
    int64_t account = 0;
    int level = 0;
    if (positional >= 1 && !ParseId(argv[2], account)) return Usage();
    if (op == "grant") {
        if (!std::strcmp(argv[3], "1")) level = 1;
        else if (!std::strcmp(argv[3], "2")) level = 2;
        else return Usage();
    }
    std::string db;
    bool offline = false;
    for (int i = 2 + positional; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--db") && i + 1 < argc && db.empty() && argv[i + 1][0]) db = argv[++i];
        else if (!std::strcmp(argv[i], "--offline") && !offline) offline = true;
        else return Usage();
    }
    if (db.empty()) return Usage();
    const bool write = op != "show";
    if (write && !offline) {
        std::fprintf(stderr, "gmctl: %s writes the database; stop every map server on it (or hold the deployment "
                             "barrier) and pass --offline\n", op.c_str());
        return 2;
    }
    const auto url = mmo::store::ParseBackendUrl(db);
    if (url.kind == mmo::store::BackendKind::Invalid) { std::fprintf(stderr, "gmctl: unsupported --db\n"); return 2; }
    if (url.kind == mmo::store::BackendKind::Sqlite) {
        std::error_code ec;
        if (!std::filesystem::exists(url.target, ec)) {  // never create an empty game database by accident
            std::fprintf(stderr, "gmctl: database file not found\n");
            return 1;
        }
    }
    // Offline proof (SQLite): writes take the EXCLUSIVE deployment lock before opening the store and keep it until
    // exit. Every --gm-commands server holds the SHARED lock for its lifetime, so Busy means a GM-enabled server
    // (or another offline tool) uses this database: refuse. Unsupported / Error also refuse (fail closed).
    std::unique_ptr<mmo::deploy::FileDeployLock> lock;
    if (write && url.kind == mmo::store::BackendKind::Sqlite) {
        mmo::deploy::LockStatus ls = mmo::deploy::LockStatus::Error;
        std::string lerr;
        lock = mmo::deploy::AcquireExclusive(url.target, ls, lerr);
        if (!lock) {
            std::fprintf(stderr, "gmctl: refusing to write: deployment lock %s%s%s\n", mmo::deploy::ToString(ls),
                         ls == mmo::deploy::LockStatus::Busy ? " (a server or tool holds this database; stop it)" : "",
                         lerr.empty() ? "" : (": " + lerr).c_str());
            return 1;
        }
    }
    std::string error;
    auto store = mmo::store::OpenGameStore(db, 1000, error);  // kdf unused: gmctl never hashes passwords
    if (!store) { std::fprintf(stderr, "gmctl: cannot open the game store: %s\n", error.c_str()); return 1; }

    using mmo::persist::Error;
    if (op == "provision") {
        auto r = store->ProvisionGmExtension();
        if (!r) { std::fprintf(stderr, "gmctl: provision failed: %s\n", mmo::persist::ToString(r.error())); return 1; }
        std::printf("gm extension version %d provisioned\n", mmo::persist::kGmExtensionVersion);
        return 0;
    }
    if (op == "show") {
        auto r = store->LoadGmLevel(account);
        if (!r) { std::fprintf(stderr, "gmctl: read failed: %s\n", mmo::persist::ToString(r.error())); return 1; }
        std::printf("account %lld gm_level %d\n", (long long)account, r.value());
        return 0;
    }
    auto r = store->SetGmLevel(account, op == "grant" ? level : 0);
    if (!r) {
        const Error e = r.error();
        std::fprintf(stderr, "gmctl: %s failed: %s%s\n", op.c_str(), mmo::persist::ToString(e),
                     e == Error::NotFound ? " (run gmctl provision first)" : e == Error::ForeignKey ? " (no such account)" : "");
        return 1;
    }
    std::printf("account %lld gm_level %d\n", (long long)account, op == "grant" ? level : 0);
    return 0;
}
