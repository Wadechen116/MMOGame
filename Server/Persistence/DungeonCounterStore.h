// Dungeon instance counters persistence (owner: Claude). Lane dcount 2026-12-30. UNWIRED: GameServer calls it later.
// Spec: docs/design/dungeon-instances.md §2.1 (instance_counters single row, next = next + 1, 1..2^31-1, never reused,
//       exhaustion -> InstanceExhausted) and the catalog daily quotas (DungeonInstance.h Config::dailyEntries,
//       DungeonCatalog.h quota 0..254).
//
// Self-contained schema with its own version marker (mmo_dungeon_counters_meta), so it does not move the global
// user_version chain (production pin, offline exp16/party17 seams):
//   v1: instance_counters(k = 1, next_seq)
//   v2: + dungeon_entry_counters(character_id, template_map, difficulty, day_index, entries, clears, updated_ms)
// The store never opens a database file: it BORROWS a connection the server already obtained through the capped opener
// (CappedOpen.h OpenCapped -> persist::Database). Attach() creates or upgrades (v0 -> v2, v1 -> v2) in ONE BEGIN
// IMMEDIATE transaction; repeat Attach is a no-op. The caller keeps ownership and must outlive the attachment.
// Every row read is validated; any out-of-range / wrong-typed row is refused as Corrupt (nothing is clamped).
// Counters never wrap: overflow and exhaustion are explicit errors. The PostgreSQL DDL is sql/dungeon_counters_pg.sql.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct sqlite3;

namespace mmo::persistence::dungeon {

constexpr int kDungeonCounterSchemaVersion = 2;
constexpr std::uint32_t kMaxInstanceSeq = 0x7FFFFFFFu;      // 2^31-1; next_seq may reach kMaxInstanceSeq + 1 (= exhausted)
constexpr std::uint32_t kMaxCounterValue = 65535u;         // per (character, dungeon, difficulty, day)
constexpr std::uint32_t kMaxTemplateMap = 65535u;
constexpr std::uint8_t kDifficultyCount = 4;
constexpr std::uint32_t kMaxDayIndex = 106751991u;          // INT64_MAX ms / 86400000 (UTC day index)
constexpr std::size_t kMaxRowsPerCharacter = 4096;          // bounded load
constexpr std::size_t kMaxPurgeBatch = 500;                 // design §7 cleanup batches <= 500

enum class DcStatus : std::uint8_t {
    Ok, NotOpen, Io, Corrupt, SchemaTooNew, InvalidInput, Exhausted, CounterOverflow, NotMonotonic, TooManyRows
};
const char* DcStatusText(DcStatus s);

struct EntryCounterKey {
    std::uint64_t characterId = 0;   // 1..INT64_MAX
    std::uint32_t templateMap = 0;   // 1..65535
    std::uint8_t difficulty = 0;     // 0..3 (world::dungeon::Difficulty)
    std::uint32_t dayIndex = 0;      // UTC ms / 86400000
};

struct EntryCounterRow {
    EntryCounterKey key;
    std::uint32_t entries = 0;       // 0..kMaxCounterValue
    std::uint32_t clears = 0;        // 0..entries
    std::int64_t updatedMs = 0;      // >= 0
};

bool ValidKey(const EntryCounterKey& k);
bool ValidRow(const EntryCounterRow& r);

class DungeonCounterStore {
public:
    DungeonCounterStore() = default;
    ~DungeonCounterStore() = default;
    DungeonCounterStore(const DungeonCounterStore&) = delete;
    DungeonCounterStore& operator=(const DungeonCounterStore&) = delete;

    // Attaches to a borrowed, already-open connection (never closed by the store), creates/upgrades the schema, then
    // validates every stored row. On any failure the store stays detached. nullptr -> InvalidInput.
    DcStatus Attach(sqlite3* borrowed);
    void Detach() { db_ = nullptr; }   // does NOT close the borrowed connection
    bool IsOpen() const { return db_ != nullptr; }
    int SchemaVersion(DcStatus* st = nullptr) const;  // 0 when the meta table is absent

    // --- instance_counters (global instance_seq) ---
    DcStatus LoadNextSeq(std::uint32_t& next) const;           // 1 on a fresh DB
    DcStatus AllocateSeq(std::uint32_t& seq);                  // txn: seq = next; next = next + 1; Exhausted past 2^31-1
    DcStatus SaveNextSeq(std::uint32_t next);                  // monotonic only (never reuse): NotMonotonic if lower

    // --- dungeon_entry_counters ---
    DcStatus LoadCounter(const EntryCounterKey& k, EntryCounterRow& out, bool& found) const;
    DcStatus LoadCharacter(std::uint64_t characterId, std::uint32_t dayIndex, std::vector<EntryCounterRow>& out) const;
    DcStatus SaveCounter(const EntryCounterRow& r);            // upsert; refuses decreasing entries/clears (NotMonotonic)
    // Atomic add (one transaction). Refuses overflow and clears > entries without writing.
    DcStatus Increment(const EntryCounterKey& k, std::uint32_t addEntries, std::uint32_t addClears, std::int64_t nowMs,
                       EntryCounterRow& out);
    // Deletes at most maxRows rows with day_index < beforeDay (bounded cleanup).
    DcStatus PurgeBefore(std::uint32_t beforeDay, std::size_t maxRows, std::size_t& deleted);

private:
    DcStatus Upgrade_();
    DcStatus VerifyAll_() const;
    sqlite3* db_ = nullptr;  // borrowed, not owned
};

}  // namespace mmo::persistence::dungeon
