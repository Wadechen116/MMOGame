#pragma once
// Schema16 (Codex 041): the experience profile of a world store, chosen ONCE at open, never per request.
//   Legacy : existing behaviour (schema <= 15, u32 exp cap); the default; the Legacy CommitKill path is unchanged.
//   Exp16  : schema 16 + the exact approved mmo_exp_profile + the v16 world_kills / characters contract, validated
//            read-only at open; CommitKill normalizes with curve 16 and writes the world_kills after-values.
// Shared by the SQLite WorldStore and (on merge) PgWorldStore, which defines the same enum today: at merge time
// PgWorldStore.h must include this header instead of declaring its own.
namespace mmo::store {
enum class ExperienceProfile { Legacy, Exp16 };
}  // namespace mmo::store
