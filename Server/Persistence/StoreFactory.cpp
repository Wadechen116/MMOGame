#include "StoreFactory.h"

#include "SqliteGameStore.h"
#include "WorldStore.h"
#ifdef MMO_HAVE_POSTGRES
#include "PgGameStore.h"
#include "PgWorldStore.h"
#endif

#include <algorithm>
#include <cctype>

namespace mmo::store {

namespace {

// SQLite store that owns its database connection.
class OwnedSqliteStore final : public IWorldStore {
public:
    explicit OwnedSqliteStore(std::unique_ptr<persist::Database> db) : db_(std::move(db)), s_(*db_) {}
    WResult<Lease> Acquire(const RegionKey& r, const NodeIdentity& w, uint32_t t) override { return s_.Acquire(r, w, t); }
    WResult<Lease> Renew(const Fence& f, uint32_t t) override { return s_.Renew(f, t); }
    WResult<persist::Unit> Release(const Fence& f) override { return s_.Release(f); }
    WResult<uint64_t> Append(const Fence& f, const RequestId& q, uint64_t s, std::vector<Event> e,
                             const std::vector<EntityState>& u) override { return s_.Append(f, q, s, std::move(e), u); }
    WResult<KillOutcome> CommitKill(const Fence& f, uint64_t s, const KillRequest& k) override { return s_.CommitKill(f, s, k); }
    WResult<PickupOutcome> CommitPickup(const Fence& f, uint64_t s, const PickupRequest& p) override { return s_.CommitPickup(f, s, p); }
    WResult<RegionSnapshot> LoadRegion(const RegionKey& r) override { return s_.LoadRegion(r); }
    WResult<std::vector<Event>> ReadEvents(const RegionKey& r, uint64_t a, uint32_t m) override { return s_.ReadEvents(r, a, m); }
private:
    std::unique_ptr<persist::Database> db_;
    WorldStore s_;
};

} // namespace

std::string RedactConninfo(const std::string& conninfo)
{
    // URI form (scheme://user:secret@host/db?password=...): credentials can hide in several places, so log
    // only the scheme. The factory refuses URI conninfo anyway; this keeps logs safe if one is ever printed.
    if (size_t p = conninfo.find("://"); p != std::string::npos) return conninfo.substr(0, p) + "://***";
    // conninfo is "key=value key='quoted value' ..."; drop the password pair, keep everything else.
    std::string out;
    size_t i = 0;
    while (i < conninfo.size()) {
        while (i < conninfo.size() && std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
        size_t start = i;
        while (i < conninfo.size() && conninfo[i] != '=' && !std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
        std::string key = conninfo.substr(start, i - start);
        while (i < conninfo.size() && std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
        if (i < conninfo.size() && conninfo[i] == '=') {
            ++i;
            while (i < conninfo.size() && std::isspace(static_cast<unsigned char>(conninfo[i]))) ++i;
            if (i < conninfo.size() && conninfo[i] == '\'') {
                ++i;
                while (i < conninfo.size() && conninfo[i] != '\'') i += (conninfo[i] == '\\' && i + 1 < conninfo.size()) ? 2 : 1;
                ++i;
            } else {
                // libpq allows backslash-escaped characters (including spaces) in unquoted values.
                while (i < conninfo.size() && !std::isspace(static_cast<unsigned char>(conninfo[i])))
                    i += (conninfo[i] == '\\' && i + 1 < conninfo.size()) ? 2 : 1;
            }
        }
        std::string lower;
        for (char ch : key) lower.push_back(char(std::tolower(static_cast<unsigned char>(ch))));
        if (key.empty()) continue;
        if (!out.empty()) out.push_back(' ');
        out += (lower == "password") ? "password=***" : conninfo.substr(start, std::min(i, conninfo.size()) - start);
    }
    return out;
}

bool ConninfoHasPassword(const std::string& conninfo)
{
    std::string lower;
    for (char ch : conninfo) lower.push_back(char(std::tolower(static_cast<unsigned char>(ch))));
    // URI forms (postgresql://user:pw@host) are refused outright: the factory accepts keyword conninfo only.
    if (lower.find("://") != std::string::npos) return true;
    // Any "password" keyword, however spaced or quoted, counts; scanning raw text avoids parser disagreements.
    return lower.find("password") != std::string::npos;
}

std::unique_ptr<IWorldStore> OpenWorldStore(const std::string& url, std::string& error)
{
    const BackendUrl b = ParseBackendUrl(url);
    switch (b.kind) {
    case BackendKind::Sqlite: {
        auto db = persist::Database::Open(b.target);
        if (!db) {
            error = std::string("cannot open SQLite database: ") + persist::ToString(db.error());
            return nullptr;
        }
        return std::make_unique<OwnedSqliteStore>(std::move(db.value()));
    }
    case BackendKind::Postgres:
#ifdef MMO_HAVE_POSTGRES
        if (ConninfoHasPassword(b.target)) {
            error = "postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)";
            return nullptr;
        }
        return PgWorldStore::Open(b.target, error);
#else
        error = "this build has no PostgreSQL backend (configure with libpq / MMO_WITH_POSTGRES=ON)";
        return nullptr;
#endif
    case BackendKind::Invalid:
        break;
    }
    error = "unknown backend url (expected a file path, sqlite:<path> or postgres:<conninfo>)";
    return nullptr;
}

std::unique_ptr<persist::IGameStore> OpenGameStore(const std::string& url, uint32_t kdfIterations, std::string& error)
{
    const BackendUrl b = ParseBackendUrl(url);
    switch (b.kind) {
    case BackendKind::Sqlite: {
        auto st = persist::SqliteGameStore::Open(b.target, kdfIterations);
        if (!st) {
            error = std::string("cannot open SQLite database: ") + persist::ToString(st.error());
            return nullptr;
        }
        return std::move(st.value());
    }
    case BackendKind::Postgres:
#ifdef MMO_HAVE_POSTGRES
        if (ConninfoHasPassword(b.target)) {
            error = "postgres conninfo must not contain a password (use PGPASSWORD or PGPASSFILE)";
            return nullptr;
        }
        return PgGameStore::Open(b.target, kdfIterations, error);
#else
        (void)kdfIterations;
        error = "this build has no PostgreSQL backend (configure with libpq / MMO_WITH_POSTGRES=ON)";
        return nullptr;
#endif
    case BackendKind::Invalid:
        break;
    }
    error = "unknown backend url (expected a file path, sqlite:<path> or postgres:<conninfo>)";
    return nullptr;
}

} // namespace mmo::store
