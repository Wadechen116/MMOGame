// Town item model persistence (owner: Claude). Lane twpersist 2026-12-30. UNWIRED: nothing opens it until GameServer
// code explicitly attaches it (see build-reports/twpersist/RESULT.md for the wiring API).
//
// Persists: 64-bit wallet (gold + points), 20-slot equipment storage (17 active, ids = items::EquipSlotId), item
// instances (uid, enhancement, broken, sockets/gems, rental expiry), owned mounts (permanent or expiring), lossless
// legacy-equipment overflow, and an idempotency receipt table for forge/shop operations.
//
// Self-contained schema with its own version marker (mmo_town_items_meta); the main PRAGMA user_version (production
// pin, exp16/party17 upgrade seams) is never read or written. The store BORROWS a connection obtained through the capped
// opener (CappedOpen.h OpenCapped -> persist::Database) and never opens or closes a database itself.
// Attach() creates the schema (v0 -> v1) in ONE BEGIN IMMEDIATE transaction, refuses a newer version (SchemaTooNew),
// is a no-op when repeated, then validates every stored row (Corrupt on any bad row; nothing is clamped).
// Every multi-row change is one transaction. The PostgreSQL DDL is sql/town_items_pg.sql.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct sqlite3;

namespace mmo::persistence::town {

// v1: lane twpersist. v2 (lane comp 2026-12-31): + town_pets (pet ownership, tenure, summoned flag); v1 -> v2 in
// one BEGIN IMMEDIATE transaction (CREATE TABLE + version bump), v0 -> v2 directly.
// v3 (lane outbox 2026-12-31, risk R-64): + town_outbox (one row per Buy / Sell receipt whose legacy delivery, gold +
// inventory, still has to reach the character snapshot; `delivered` flips in the snapshot's own transaction,
// TownOutboxMark.h). v2 -> v3 in one BEGIN IMMEDIATE transaction; any failure rolls back to v2 unchanged.
constexpr int kTownItemsSchemaVersion = 3;
constexpr std::size_t kMaxOutboxDeliveryLen = 1024;
constexpr int kEquipStorageSlots = 20;      // storage width (Shared MAX_EQUIP_SLOTS planned 20)
constexpr int kEquipActiveSlots = 17;       // items::kEquipSlotCount; slots 17..19 are reserved and must stay empty
constexpr int kLegacyEquipSlots = 6;        // legacy Shared MAX_EQUIP_SLOTS
constexpr std::uint8_t kMaxEnhanceLevel = 30;
constexpr std::uint8_t kMaxSockets = 4;      // items::kMaxSocketsAbsolute
constexpr std::uint8_t kForgeCategoryCount = 4;  // items::ForgeCategory::Count
constexpr std::int64_t kMaxBalance = INT64_MAX;
constexpr std::size_t kMaxOpIdLen = 64;
constexpr std::size_t kMaxPayloadLen = 1024;
constexpr std::size_t kMaxRowsPerCharacter = 4096;   // bounded loads (instances, mounts)
constexpr std::size_t kMaxOpChanges = 64;            // bounded op size

enum class TwStatus : std::uint8_t {
    Ok, NotOpen, Io, Corrupt, SchemaTooNew, InvalidInput, Overflow, InsufficientFunds, NotFound, Conflict,
    AlreadyMigrated, TooManyRows
};
const char* TwStatusText(TwStatus s);

// Legacy equip slot -> new slot (0->MainHand 0, 1->Chest 3, 2->Head 2, 3->OffHand 1). Slots 4/5: -1 (never guessed).
int LegacySlotToActive(int legacySlot);

struct Wallet { std::int64_t gold = 0; std::int64_t points = 0; };   // both 0..INT64_MAX

struct ItemInstance {
    std::uint64_t uid = 0;             // 1..INT64_MAX, globally unique
    std::uint64_t characterId = 0;     // owner, 1..INT64_MAX
    std::uint32_t itemId = 0;          // catalog id, >= 1
    std::uint8_t category = 0;         // items::ForgeCategory 0..3
    std::uint8_t enhanceLevel = 0;     // 0..kMaxEnhanceLevel
    bool broken = false;
    std::uint8_t socketCount = 0;      // 0..kMaxSockets
    std::array<std::uint32_t, kMaxSockets> gems{};  // 0 = empty; sockets >= socketCount must be 0
    std::int64_t expiresAtMs = 0;      // 0 = no expiry (rental mounts / timed items), else > 0
};
bool ValidInstance(const ItemInstance& i);

struct EquipEntry { std::uint32_t itemId = 0; std::uint64_t uid = 0; };   // itemId 0 = empty; uid 0 = plain item
using EquipArray = std::array<EquipEntry, kEquipActiveSlots>;

struct OwnedMountRow { std::uint32_t mountId = 0; std::int64_t expiresAtMs = 0; };   // 0 = permanent

// Pet ownership (v2). uid comes from AllocateUid (shared monotonic counter). tenureDays 0/7/30 =
// CompanionEffects::Tenure; permanent <=> expiresAtMs == 0. At most one summoned pet per character.
struct OwnedPetRow {
    std::uint64_t uid = 0;
    std::uint32_t catalogId = 0;
    std::uint8_t tenureDays = 0;
    std::int64_t expiresAtMs = 0;
    bool summoned = false;
};
bool ValidPetRow(const OwnedPetRow& p);

struct LegacyOverflowRow { std::uint64_t characterId = 0; int legacySlot = 0; std::uint32_t itemId = 0; std::int64_t migratedMs = 0; };

// Result recorded with an operation receipt and returned verbatim on every replay.
struct OpResult {
    std::int32_t code = 0;             // caller-defined (e.g. items::EnhanceResult)
    Wallet walletAfter;
    std::string payload;               // caller-defined, <= kMaxPayloadLen bytes (e.g. "level=9 broken=0")
};

// One atomic, idempotent change set. Applied all-or-nothing together with its receipt.
struct OpRequest {
    std::string opId;                  // 1..kMaxOpIdLen bytes, unique per logical request (client req id + char id)
    std::uint64_t characterId = 0;
    std::uint16_t kind = 0;            // caller-defined op kind (enhance, drill, buy, ...); must match on replay
    std::int64_t goldDelta = 0;        // negative = charge
    std::int64_t pointsDelta = 0;
    std::vector<ItemInstance> upserts;       // must belong to characterId
    std::vector<std::uint64_t> deletes;      // instance uids owned by characterId (e.g. +8 break destroy); unequipped
    std::vector<OwnedMountRow> mountGrants;  // durationMs semantics: expiresAtMs = absolute; 0 = permanent
    std::vector<OwnedPetRow> petGrants;      // v2: upsert by uid (owner change -> Conflict); `summoned` ignored, kept as stored
    std::int32_t resultCode = 0;
    std::string payload;
    std::int64_t nowMs = 0;
    // v3 outbox (lane outbox): when set, an undelivered town_outbox row is written in the SAME transaction as the
    // receipt. outboxDelivery: caller-defined (<= kMaxOutboxDeliveryLen, Server/Town/TownOutbox.h codec);
    // outboxGoldDelta: the legacy gold change the delivery carries (gold is NOT in town_wallets).
    bool outbox = false;
    std::int64_t outboxGoldDelta = 0;
    std::string outboxDelivery;
};

// One outbox row (v3). seq: per-database commit order (1, 2, ...), the replay order.
struct OutboxEntry {
    std::string opId;
    std::uint64_t characterId = 0;
    std::int64_t seq = 0;
    std::uint16_t kind = 0;
    std::int64_t goldDelta = 0;
    std::string delivery;
    bool delivered = false;
    std::int64_t createdMs = 0;
};

class TownItemStore {
public:
    TownItemStore() = default;
    TownItemStore(const TownItemStore&) = delete;
    TownItemStore& operator=(const TownItemStore&) = delete;

    TwStatus Attach(sqlite3* borrowed);
    void Detach() { db_ = nullptr; }
    bool IsOpen() const { return db_ != nullptr; }
    int SchemaVersion(TwStatus* st = nullptr) const;

    // Wallet (absent row = zero wallet).
    TwStatus LoadWallet(std::uint64_t characterId, Wallet& out) const;
    TwStatus SaveWallet(std::uint64_t characterId, const Wallet& w);

    // Item instances.
    TwStatus LoadInstance(std::uint64_t uid, ItemInstance& out, bool& found) const;
    TwStatus LoadInstances(std::uint64_t characterId, std::vector<ItemInstance>& out) const;
    TwStatus SaveInstance(const ItemInstance& i);      // upsert; refuses an owner change (Conflict)
    TwStatus AllocateUid(std::uint64_t& uid);           // txn; monotonic, never reused

    // Equipment: whole-array replace in one transaction. Equipped uids must be owned by the character.
    TwStatus LoadEquipment(std::uint64_t characterId, EquipArray& out) const;
    TwStatus SaveEquipment(std::uint64_t characterId, const EquipArray& eq);

    // Mounts. GrantMount: permanent wins; a timed grant extends from max(now, expiry); overflow refused.
    TwStatus LoadMounts(std::uint64_t characterId, std::vector<OwnedMountRow>& out) const;
    TwStatus GrantMount(std::uint64_t characterId, std::uint32_t mountId, std::int64_t durationMs, std::int64_t nowMs,
                        OwnedMountRow& out);

    // Pets (v2). SetSummonedPet: uid 0 = dismiss all; otherwise exactly that owned pet becomes the only summoned one
    // (NotFound if not owned). Activity / expiry is policy (Server/Items/Companions.h), not checked here.
    TwStatus LoadPets(std::uint64_t characterId, std::vector<OwnedPetRow>& out) const;
    TwStatus SetSummonedPet(std::uint64_t characterId, std::uint64_t uid);

    // Legacy migration: reads the main-schema `equipment` rows of one character (read-only, never modified) and writes
    // slots 0..3 into town equipment, slots 4/5 (and anything >= 6) losslessly into town_legacy_equip_overflow.
    // One transaction; a second call returns AlreadyMigrated and changes nothing.
    TwStatus MigrateLegacyEquipment(std::uint64_t characterId, std::int64_t nowMs);
    TwStatus LoadLegacyOverflow(std::uint64_t characterId, std::vector<LegacyOverflowRow>& out) const;

    // Idempotent operations. LookupReceipt before rolling any RNG: when found, use the stored result, do not re-roll.
    // ApplyOp: if opId already has a receipt -> replayed = true, `out` = stored result, nothing charged (Conflict if
    // the receipt belongs to another character/kind). Otherwise applies every change + receipt in one transaction.
    TwStatus LookupReceipt(const std::string& opId, std::uint64_t characterId, std::uint16_t kind, OpResult& out,
                           bool& found) const;
    TwStatus ApplyOp(const OpRequest& req, OpResult& out, bool& replayed);

    // Outbox (v3). ListUndeliveredOutbox: the character's rows with delivered = 0, seq ascending, bounded
    // (kMaxRowsPerCharacter -> TooManyRows, nothing returned). LoadOutboxEntry: one row by op id.
    // MarkOutboxDelivered: own transaction, all-or-nothing (NotFound if any id is not this character's row); the live
    // server never calls it: it marks inside the character snapshot transaction (CharacterRecord::townDeliveredOps).
    TwStatus ListUndeliveredOutbox(std::uint64_t characterId, std::vector<OutboxEntry>& out) const;
    TwStatus LoadOutboxEntry(const std::string& opId, OutboxEntry& out, bool& found) const;
    TwStatus MarkOutboxDelivered(std::uint64_t characterId, const std::vector<std::string>& opIds);

private:
    TwStatus Upgrade_();
    TwStatus VerifyAll_() const;
    sqlite3* db_ = nullptr;  // borrowed, never closed
};

}  // namespace mmo::persistence::town
