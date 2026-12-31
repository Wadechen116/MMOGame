#pragma once
// Lane twire (2026-12-30): DevelopmentTownV1 server-side town NPC / shop service (owner: Claude).
// Pure game-thread logic, no sockets: GameServer feeds it decoded-size C2S 81..84 bodies plus the authoritative player
// view and sends the returned frames in order. Wire = Shared/TownServicesWire.h (Codex contract, protocol 1 build 5).
//
// Authority kept here (docs/design/town-services-wire-v1.md "Caller must keep"):
//   - NPC map / distance (NpcRegistry::Check, server position only), per-session dialog context (u64, monotonic);
//   - request dedupe: a repeated requestId with identical body replays the first reply bytes (idempotent), with a
//     different body -> Conflict (buy/sell) / dropped (interact/close); bounded window kDedupeWindow per session;
//   - context fencing: buy/sell need the open dialog's exact (npcId, contextId); sell needs the slot's current
//     instance uid (expectedInstanceUid);
//   - currency: the requested currency must equal the catalog's (buy) / Gold (sell). Points sell is refused before any
//     transaction (ShopService::Sell settles gold only);
//   - atomic commit: ShopService runs on copies; wallet store commit must succeed before the inventory / gold change
//     is applied and before any success frame is produced.
// Wallet persistence seam: IWalletStore. The default SessionWalletStore keeps points in memory per character (process
// lifetime) and seeds gold from the legacy uint32 PlayerEntity::gold, which stays the persisted gold (the caller
// writes back the new gold). A DB-backed store is lane twpersist's work (Server/Persistence is not touched here).
// Instance uids: the legacy inventory has no item instance ids, so uids are session-scoped (assigned when a slot's
// item first appears, kept while the same item stays in the slot). They are never derived from catalog ids.
#include "TownTypes.h"
#include "../World/NpcRegistry.h"
#include <TownServicesWire.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <set>
#include <unordered_map>
#include <vector>

namespace mmo::items { struct Catalog; }

namespace mmo::town {

namespace tw = TownServicesWire;

struct OutFrame { uint16_t opcode = 0; std::vector<uint8_t> body; };
using OutFrames = std::vector<OutFrame>;

class IWalletStore {
public:
    virtual ~IWalletStore() = default;
    // World entry: the authoritative balance of the character. false = unavailable (town shop refuses Unavailable).
    virtual bool Load(int64_t characterId, uint32_t legacyGold, Wallet& out) = 0;
    // Called with the post-transaction balance BEFORE anything is applied or published. false = nothing changes.
    virtual bool Commit(int64_t characterId, const Wallet& next) = 0;

    // Lane twstore: idempotent shop operations. A store that keeps receipts (DbWalletStore) records every Buy / Sell
    // under `tag.opId` together with the wallet change in ONE transaction, so a retry after a crash (commit done, reply
    // lost) replays instead of charging again. The default (SessionWalletStore) keeps no receipts.
    struct OpTag {
        std::string opId;         // "tw1:<characterId>:<B|S>:<requestId>" (client request ids must be unique per character)
        uint16_t kind = 0;        // kOpKindBuy / kOpKindSell
        std::string fingerprint;  // canonical request fields WITHOUT contextId / instance uid (session-scoped)
        // Lane outbox (R-64): the legacy delivery of a committed Buy / Sell (TownOutbox.h codec + gold delta), set just
        // before CommitOp. A store with an outbox (DbWalletStore) records it with the receipt; others ignore it.
        std::string delivery;
        int64_t goldDelta = 0;
    };
    static constexpr uint16_t kOpKindBuy = 0x7401, kOpKindSell = 0x7402;
    enum class OpLookup : uint8_t { NotFound, Replay, Conflict, Error };
    enum class OpCommit : uint8_t { Ok, Replayed, Conflict, Failed };
    // Replay: the op already committed earlier; `slot` = the inventory slot it reported. Conflict: same opId, other body.
    virtual OpLookup Lookup(int64_t characterId, const OpTag& tag, int& slot)
    { (void)characterId; (void)tag; slot = -1; return OpLookup::NotFound; }
    // prev = the balance the plan started from. Ok = committed with its receipt; anything else = nothing changed.
    virtual OpCommit CommitOp(int64_t characterId, const Wallet& prev, const Wallet& next, const OpTag& tag, int slot)
    { (void)prev; (void)tag; (void)slot; return Commit(characterId, next) ? OpCommit::Ok : OpCommit::Failed; }
};

// Process-lifetime points (tests / non-SQLite dev). Town ON with SQLite uses DbWalletStore (Server/Town/DbWalletStore.h).
class SessionWalletStore final : public IWalletStore {
public:
    bool Load(int64_t characterId, uint32_t legacyGold, Wallet& out) override;
    bool Commit(int64_t characterId, const Wallet& next) override;
    void SetPoints(int64_t characterId, uint64_t points) { points_[characterId] = points; }  // dev / test grant
private:
    std::unordered_map<int64_t, uint64_t> points_;
};

struct PlayerView {
    int64_t characterId = 0;
    uint32_t map = 0;
    float x = 0, y = 0;
    bool alive = true;
};

enum class InteractOutcome : uint8_t { Opened, Replayed, Dropped, UnknownNpc, OutOfRange, Dead, NoService };

struct TownStats {
    uint64_t decodeDropped = 0, interactOpened = 0, interactRefused = 0, closed = 0, autoClosed = 0,
             buyOk = 0, sellOk = 0, txRefused = 0, replays = 0, conflicts = 0, spawns = 0, despawns = 0,
             receiptReplays = 0, receiptConflicts = 0, storeErrors = 0, replayUndelivered = 0;  // lane twstore
};

class TownWireService {
public:
    static constexpr size_t kDedupeWindow = 32;
    static constexpr uint64_t kLegacyGoldCap = 0xFFFFFFFFull;  // PlayerEntity::gold is uint32 until twpersist

    TownWireService();
    ~TownWireService();
    // Loads the shop catalog file into a service-owned Catalog (item_catalog_town.txt format). false + error text.
    bool LoadCatalog(const std::string& path, std::string& error);
    const mmo::items::Catalog* OwnedCatalog() const { return ownedCatalog_.get(); }
    // npcs / catalog / store must outlive the service. cellSize = the AOI cell (NPC view = the 3x3 cells around).
    bool Configure(const mmo::world::NpcRegistry* npcs, const mmo::items::Catalog* catalog, IWalletStore* store,
                   uint32_t localMap, float cellSize);
    bool Configured() const { return npcs_ != nullptr; }

    // World entry: fresh state (no dialog, nothing spawned, uids from the current inventory).
    void Open(uint32_t sid, const PlayerView& v, uint32_t legacyGold, const InventoryPort& inv);
    // Map change / disconnect / logout: closes the open dialog (a 1103 is appended when `out` is given) and forgets.
    void End(uint32_t sid, tw::CloseReason reason, OutFrames* out);
    bool Has(uint32_t sid) const { return sessions_.count(sid) != 0; }

    // Per tick: NPC AOI enter/leave (1100/1101, id order) and dialog auto-close (OutOfRange / Dead).
    void Observe(uint32_t sid, const PlayerView& v, OutFrames& out);

    // Gold authority is PlayerEntity::gold (legacy loot / quests change it outside the town service): the caller
    // re-syncs before every town request; a difference bumps the wallet revision. Points stay in the store.
    void SyncLegacyGold(uint32_t sid, uint32_t legacyGold);
    InteractOutcome Interact(uint32_t sid, const PlayerView& v, const void* body, size_t size, OutFrames& out);
    void CloseRequest(uint32_t sid, const void* body, size_t size, OutFrames& out);
    // legacyGold: PlayerEntity::gold, written on success. changedSlots: inventory slots changed (legacy 1017 resend).
    void Buy(uint32_t sid, const PlayerView& v, InventoryPort& inv, uint32_t& legacyGold, const void* body, size_t size,
             OutFrames& out, std::vector<int>& changedSlots);
    void Sell(uint32_t sid, const PlayerView& v, InventoryPort& inv, uint32_t& legacyGold, const void* body, size_t size,
              OutFrames& out, std::vector<int>& changedSlots);

    // Lane server6: DevelopmentTownV2 (protocol 1, build 6) session. Goddess / PetShop NPCs are published to such a
    // session only, as 1111 NpcSpawnV2 / 1112 DialogOpenV2 (Shared/TownAdvancedWire.h); every other frame keeps its V1
    // body. Default false: a V1 session's output is byte-identical to before.
    void SetAdvanced(uint32_t sid, bool advanced);
    // Lane server6: re-reads the store wallet (points) after an out-of-band commit (pet purchase); bumps the wallet
    // revision when the balance changed. false = no session / store unavailable.
    bool ReloadWallet(uint32_t sid, uint32_t legacyGold, Wallet& out, uint64_t& revision);

    const TownStats& Stats() const { return stats_; }
    // Test introspection.
    uint64_t OpenContext(uint32_t sid) const;
    uint32_t OpenNpc(uint32_t sid) const;
    uint64_t SlotUid(uint32_t sid, size_t slot) const;
    bool WalletOf(uint32_t sid, Wallet& out) const;
    const std::set<uint32_t>* Visible(uint32_t sid) const;

private:
    struct Cached { uint16_t opcode = 0; std::vector<uint8_t> body; OutFrames reply; };
    struct Sess {
        int64_t characterId = 0;
        bool walletOk = false;
        Wallet wallet{};
        uint64_t walletRevision = 1, inventoryRevision = 1;
        uint32_t dialogNpc = 0;
        uint64_t dialogContext = 0;
        std::set<uint32_t> visible;
        std::array<uint64_t, tw::kInventorySlots> uid{};
        std::array<SlotValue, tw::kInventorySlots> known{};
        std::deque<Cached> recent;
        bool advanced = false;  // lane server6 (DevelopmentTownV2 session)
    };
    enum class Dedupe { Fresh, Replayed, Conflict };
    Dedupe CheckDedupe(Sess& s, uint16_t opcode, uint64_t requestId, const void* body, size_t size, OutFrames& out);
    void Remember(Sess& s, uint16_t opcode, const void* body, size_t size, const OutFrames& reply);
    void RefreshUids(Sess& s, const InventoryPort& inv);
    bool InRange(const PlayerView& v, uint32_t npcId) const;
    void CloseDialog(Sess& s, tw::CloseReason reason, OutFrames* out);
    void PushResult(OutFrames& out, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op, tw::ResultCode code);
    void PushReplay(Sess& s, OutFrames& out, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op, int slot,
                    const InventoryPort& inv);
    // Receipt gate shared by Buy / Sell. NotFound = continue; Replay = `reply` holds the replay (caller remembers and
    // sends it); Conflict / Error = already refused through `refuse`.
    IWalletStore::OpLookup ReceiptGate(Sess& s, const IWalletStore::OpTag& tag, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op,
                     const InventoryPort& inv, OutFrames& reply, const std::function<void(tw::ResultCode)>& refuse,
                     uint32_t expectItem);  // Buy: the bought item id (replay needs it in the reported slot); Sell: 0
    void PushSuccess(Sess& s, OutFrames& out, uint64_t req, uint32_t npc, uint64_t ctx, tw::Operation op, int slot,
                     const InventoryPort& inv);
    static void Push(OutFrames& out, uint16_t opcode, const uint8_t* data, size_t n);
    bool BuildOffers();

    const mmo::world::NpcRegistry* npcs_ = nullptr;
    const mmo::items::Catalog* catalog_ = nullptr;
    std::unique_ptr<mmo::items::Catalog> ownedCatalog_;
    IWalletStore* store_ = nullptr;
    uint32_t map_ = 0;
    float cell_ = 16.0f;
    std::unordered_map<uint32_t, std::vector<tw::Offer>> offers_;  // shop table id (NpcKind 1..4) -> offers
    std::unordered_map<uint32_t, Sess> sessions_;
    uint64_t nextContext_ = 1, nextUid_ = 1;
    TownStats stats_;
};

}  // namespace mmo::town
