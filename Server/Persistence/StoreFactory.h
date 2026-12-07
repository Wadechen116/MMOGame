#pragma once
// Opens the configured IWorldStore backend (owner: Claude lane).
//   sqlite:<path> or a plain path   -> SQLite WorldStore (single PC / tests)
//   postgres:<libpq conninfo>       -> PostgreSQL (multi-PC); conninfo must not carry a password
// Unknown scheme or a backend not compiled in -> nullptr with an error (never a silent fallback).
#include "GameStore.h"
#include "IWorldStore.h"

#include <cctype>
#include <memory>
#include <string>

namespace mmo::store {

enum class BackendKind { Sqlite, Postgres, Invalid };

struct BackendUrl {
    BackendKind kind = BackendKind::Invalid;
    std::string target;  // file path or conninfo
};

inline BackendUrl ParseBackendUrl(const std::string& url)
{
    auto starts = [&](const char* p) { return url.rfind(p, 0) == 0; };
    if (starts("postgres:")) return {BackendKind::Postgres, url.substr(9)};
    if (starts("sqlite:")) return {url.size() > 7 ? BackendKind::Sqlite : BackendKind::Invalid, url.substr(7)};
    if (url.empty() || url.find("://") != std::string::npos) return {BackendKind::Invalid, {}};
    // "<letters>:" with 2+ letters is an unknown scheme (e.g. mysql:x), never a file path.
    // A single letter ("C:\x") is a Windows drive and stays a path.
    size_t n = 0;
    while (n < url.size() && std::isalpha(static_cast<unsigned char>(url[n]))) ++n;
    if (n >= 2 && n < url.size() && url[n] == ':') return {BackendKind::Invalid, {}};
    return {BackendKind::Sqlite, url};
}

// Conninfo text that is safe to log: drops any password=... pair.
// True when the conninfo carries a password key in any form (keyword pair or URI credentials).
bool ConninfoHasPassword(const std::string& conninfo);
std::string RedactConninfo(const std::string& conninfo);

std::unique_ptr<IWorldStore> OpenWorldStore(const std::string& url, std::string& error);
// Game data (accounts/characters/guilds) on the same url rules: SqliteGameStore or PgGameStore.
// kdfIterations: PBKDF2 work factor for new/rehashed passwords.
std::unique_ptr<persist::IGameStore> OpenGameStore(const std::string& url, uint32_t kdfIterations, std::string& error);

} // namespace mmo::store
