// Lane outbox (2026-12-31, risk R-64): marks town outbox entries delivered INSIDE the caller's open transaction.
//
// Why header-only: the legacy character snapshot (CharacterRepo::Save, mmo_persistence) must flip the delivered flag of
// every town Buy / Sell whose delivery it carries in the SAME transaction as the gold + inventory rows, so a snapshot
// can never land without its marks (or the marks without the snapshot). mmo_persistence does not link the town store
// library, so the one SQL statement lives here and both sides include it. The table itself is owned by TownItemStore
// (schema v3, Server/Persistence/TownItemStore.cpp); this helper never creates or alters it.
#pragma once
#include "sqlite3.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mmo::persistence::town {

constexpr std::size_t kMaxOutboxMarksPerSave = 256;  // bounded: one snapshot carries at most this many marks

enum class OutboxMarkResult : std::uint8_t { Ok, Io, Unknown };

// Precondition: a transaction (or savepoint) is open on `h`. Every opId must name an outbox row of `characterId`
// (already delivered is fine: idempotent). Unknown (no such row / other owner / no table) -> the caller rolls back.
inline OutboxMarkResult MarkTownOutboxDeliveredIn(sqlite3* h, std::int64_t characterId,
                                                  const std::vector<std::string>& opIds)
{
    if (opIds.empty()) return OutboxMarkResult::Ok;
    if (!h || characterId <= 0 || opIds.size() > kMaxOutboxMarksPerSave) return OutboxMarkResult::Unknown;
    sqlite3_stmt* s = nullptr;
    if (sqlite3_prepare_v2(h, "UPDATE town_outbox SET delivered = 1 WHERE op_id = ?1 AND character_id = ?2", -1, &s,
                           nullptr) != SQLITE_OK) {
        sqlite3_finalize(s);
        return OutboxMarkResult::Unknown;  // table absent (town store never attached): never silently skip
    }
    OutboxMarkResult r = OutboxMarkResult::Ok;
    for (const auto& id : opIds) {
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
        if (id.empty() || id.size() > 64) { r = OutboxMarkResult::Unknown; break; }
        sqlite3_bind_text(s, 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(s, 2, characterId);
        if (sqlite3_step(s) != SQLITE_DONE) { r = OutboxMarkResult::Io; break; }
        if (sqlite3_changes(h) != 1) { r = OutboxMarkResult::Unknown; break; }
    }
    sqlite3_finalize(s);
    return r;
}

}  // namespace mmo::persistence::town
