#pragma once
// Registration enforcement shared by every lease-granting store (owner: Claude lane).
// When StoreOptions::requireRegistration is ON, region-lease Acquire/Renew (WorldStore, PgWorldStore) and
// character-lease Acquire/Renew (SqliteGameStore, PgGameStore) first check, INSIDE their write transaction and as
// its first row access, that the caller's boot is the ACTIVE registration of an enabled Map node:
//   registry_nodes.active_boot == boot, registry_nodes.role == Map, registration_epoch > 0,
//   registry_node_policy.enabled AND authorized_role == Map.
// SQLite: BEGIN IMMEDIATE already serializes against Register, one statement reads both rows.
// PostgreSQL: lock the registry_nodes row FOR SHARE (held to commit; lock order registry_nodes first, see
// RegistryStoreCommon.h), then read the policy in a NEW statement so a change committed during the lock wait is
// visible. Register (RevokeBoot) and SetPolicy(disable) hold that row exclusively, so a retired boot can never
// (re)gain a lease after they commit, even before the old lease's TTL.
#include "IWorldStore.h"

#include <cstdint>

struct sqlite3;
namespace mmo::pg { class Conn; }

namespace mmo::store {

namespace registration {

constexpr int64_t kRoleMap = 3;  // services::ControlRole::Map as stored

enum class Check { Ok, Refused, Io };

struct Snapshot {
    bool node = false, policy = false;
    uint64_t activeBoot = 0;
    int64_t role = 0, registrationEpoch = 0;
    bool enabled = false;
    int64_t authorizedRole = 0;
};

// The single decision both engines use.
inline bool Allowed(const Snapshot& s, const NodeIdentity& who)
{
    return s.node && s.policy && who.node != 0 && who.boot != 0 && s.activeBoot == who.boot && s.role == kRoleMap &&
           s.registrationEpoch > 0 && s.enabled && s.authorizedRole == kRoleMap;
}

// Engine helpers (defined in WorldStore.cpp / PgWorldStore.cpp). Must run inside the caller's write transaction,
// before any other row is touched.
Check CheckSqlite(sqlite3* db, const NodeIdentity& who);
Check CheckPg(mmo::pg::Conn& c, const NodeIdentity& who);  // PostgreSQL builds only

} // namespace registration
} // namespace mmo::store
