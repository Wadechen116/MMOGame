#pragma once
// Lane server6 (2026-12-31): DevelopmentTownV2 (protocol 1, build 6; Shared/TownAdvancedWire.h, Codex wire) server
// services: Blessing Goddess restore (C2S 85 -> S2C 1108) and pets (C2S 86/87/88 -> S2C 1109/1110/1113).
// Pure game-thread logic, no sockets: GameServer feeds decoded-size bodies plus the authoritative player state and
// sends the returned frames in order. Only ever reached from an exact (1,6) session (GameServer::TownAdvSession).
//
// Authority kept here:
//   - Goddess: dialog context fence (the open 1112 dialog's exact npc/context), then GoddessService::Bless (NPC kind,
//     map, range, dead, in combat, 30 s cooldown, nothing to restore; every number a PROPOSAL). The caller applies
//     the returned HP/MP itself (authoritative vitals path); 1108 is a correlated notification only.
//   - Pets: buy needs the open PetShop dialog context + range; summon/dismiss need the exact roster revision and the
//     authenticated owner's roster. Every success commits to TownItemStore BEFORE any frame is produced.
//   - Request dedupe: per session a bounded window replays the first reply for an identical body (a different body
//     with the same request id -> Conflict); a pet buy is ALSO idempotent across sessions / restarts through a
//     TownItemStore receipt (opId "tw2:<char>:PB:<requestId>"), so a retry never charges twice.
//
// GOLD AUTHORITY DECISION (lane server6): the legacy PlayerEntity::gold is the only gold authority and
// town_wallets.gold is always 0, so Companions::BuildPetPurchaseOp's goldDelta would debit a shadow wallet. Pet currency
// is therefore restricted to POINTS: a gold-priced catalog pet is not offered in 1110 and a buy of it is refused
// (Unavailable) before any store access; a request currency other than Points is refused (Forbidden). The built op is
// re-checked (goldDelta must be 0) before ApplyOp. Gold pets need a single transaction over the character row and the
// town store, which the two separate connections cannot give today.
#include "GoddessService.h"
#include "TownWireService.h"  // OutFrame(s)
#include "../Items/Companions.h"
#include <TownAdvancedWire.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <unordered_map>
#include <vector>

namespace mmo::persistence::town { class TownItemStore; }

namespace mmo::town {

struct AdvStats {
    uint64_t dropped = 0, goddessOk = 0, goddessRefused = 0, petBuyOk = 0, petRefused = 0, petReceiptReplays = 0,
             summonOk = 0, dismissOk = 0, replays = 0, conflicts = 0, rosterSent = 0, storeErrors = 0;
};

struct AdvPlayer {
    uint32_t map = 0;
    float x = 0, y = 0;
    bool alive = true;
};

class TownAdvancedService {
public:
    static constexpr size_t kDedupeWindow = 32;
    // Wallet after a points commit: legacy gold + store points, with the town wallet revision (TownWireService).
    using WalletReload = std::function<bool(Wallet&, uint64_t&)>;

    // npcs / catalog / store must outlive the service.
    bool Configure(const mmo::world::NpcRegistry* npcs, const mmo::items::companions::CompanionCatalog* catalog,
                   mmo::persistence::town::TownItemStore* store, uint32_t localMap);
    bool Configured() const { return npcs_ != nullptr; }

    // World entry: loads the persisted roster and appends the 1109 snapshot. End: forgets the session.
    void Open(uint32_t sid, int64_t characterId, uint64_t nowMs, OutFrames& out);
    void End(uint32_t sid) { sessions_.erase(sid); }
    bool Has(uint32_t sid) const { return sessions_.count(sid) != 0; }

    // C2S 85. `subject` = authoritative state; openNpc/openCtx = the session's open dialog (TownWireService).
    // On Ok, `applied` holds the outcome the caller must apply (hp / mp); otherwise applied->result != Ok.
    void Restore(uint32_t sid, const GoddessSubject& subject, uint32_t openNpc, uint64_t openCtx, const void* body,
                 size_t size, uint64_t nowMs, OutFrames& out, GoddessOutcome& applied);
    // C2S 86 / 87 / 88.
    void Buy(uint32_t sid, const AdvPlayer& p, uint32_t openNpc, uint64_t openCtx, const void* body, size_t size,
             uint64_t nowMs, const WalletReload& wallet, OutFrames& out);
    void Summon(uint32_t sid, bool alive, const void* body, size_t size, uint64_t nowMs, OutFrames& out);
    void Dismiss(uint32_t sid, const void* body, size_t size, uint64_t nowMs, OutFrames& out);
    // After a PetShop 1112: the 1110 catalog (points pets only).
    void AppendCatalog(uint32_t npcId, uint64_t contextId, OutFrames& out) const;
    // Per tick: auto-dismisses an expired summoned pet (persisted) and appends the new roster.
    void Tick(uint32_t sid, uint64_t nowMs, OutFrames& out);

    const AdvStats& Stats() const { return stats_; }
    // Test introspection.
    uint64_t RosterRevision(uint32_t sid) const;
    const mmo::items::companions::PetRoster* Roster(uint32_t sid) const;

private:
    struct Cached { uint16_t opcode = 0; std::vector<uint8_t> body; OutFrames reply; };
    struct Sess {
        int64_t characterId = 0;
        bool rosterOk = false;
        mmo::items::companions::PetRoster roster;
        uint64_t rosterRevision = 1;
        std::deque<Cached> recent;
    };
    enum class Dedupe { Fresh, Replayed, Conflict };
    Dedupe CheckDedupe(Sess& s, uint16_t opcode, uint64_t requestId, const void* body, size_t size, OutFrames& out);
    void Remember(Sess& s, uint16_t opcode, const void* body, size_t size, const OutFrames& reply);
    bool PushRoster(const Sess& s, uint64_t nowMs, OutFrames& out);
    static void Push(OutFrames& out, uint16_t opcode, const uint8_t* data, size_t n);

    const mmo::world::NpcRegistry* npcs_ = nullptr;
    const mmo::items::companions::CompanionCatalog* catalog_ = nullptr;
    mmo::persistence::town::TownItemStore* store_ = nullptr;
    uint32_t map_ = 0;
    GoddessService goddess_;
    std::unordered_map<uint32_t, Sess> sessions_;
    AdvStats stats_;
};

}  // namespace mmo::town
