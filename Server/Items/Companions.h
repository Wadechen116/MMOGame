#pragma once
// Lane comp 2026-12-31: companion (mount species + pet) catalog, pet ownership lifecycle and the persistence bridge.
// Pure logic; time injected (epoch ms); the only I/O is LoadCompanionCatalogFile. NO wire.
//
// Uses the Shared contract types (Shared/CompanionEffects.h) as-is; nothing there is redefined. Every effect
// magnitude in Server/Data/companion_catalog.txt is a PROPOSAL (tunable), not approved balance.
//
// Mount ownership stays with the existing model (Mounts.h MountState / TownItemStore town_mounts, keyed by mount SKU
// id); a companion "mount" entry only attaches species effects to a set of mount SKU ids. No instance uid is ever
// fabricated for a mount. Pets are owned as CompanionEffects::OwnedCompanion with a real uid (TownItemStore v2).
#include "CompanionEffects.h"
#include "Mounts.h"  // mmo::items::Currency (do not include ItemForge.h here)

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace mmo::persistence::town { struct OwnedPetRow; struct OpRequest; }

namespace mmo::items::companions {

namespace ce = ::CompanionEffects;

struct CompanionDef {
    ce::CatalogEntry entry;          // id / species / effects (validated with ce::ValidEntry)
    std::string name;                // original name, '_' shown as space
    std::vector<std::uint32_t> mountSkus;  // Mount only: MountCatalog ids of this species (>= 1)
    Currency currency = Currency::Gold;    // Pet only
    std::uint32_t price7 = 0, price30 = 0, pricePerm = 0;  // Pet only; 0 = tenure not offered
};

class CompanionCatalog {
public:
    const CompanionDef* Find(std::uint32_t id) const;
    const CompanionDef* MountSpeciesOfSku(std::uint32_t mountSkuId) const;  // nullptr: plain mount (speed only)
    const std::map<std::uint32_t, CompanionDef>& All() const { return byId_; }
    ce::Catalog SharedSnapshot() const;  // for ce::ValidCatalog cross-checks

private:
    friend bool ParseCompanionCatalog(const std::string&, CompanionCatalog&, std::string&);
    std::map<std::uint32_t, CompanionDef> byId_;
    std::map<std::uint32_t, std::uint32_t> skuToSpecies_;
};

// Strict line format ('#' comments / blank lines ignored, single-space or tab separated):
//   mount <id> <Name> skus=<a,b,...> [effect...]
//   pet   <id> <Name> <gold|points> <price7> <price30> <pricePerm> [effect...]
//   effect: <EffectKindName>=<value>/<chanceBasisPoints>/<skillId>   e.g. BlockChance=0/600/0, Defense=40/0/0
// EffectKindName = the CompanionEffects::EffectKind enumerator name. The finished catalog must pass
// ce::ValidCatalog (ids globally unique across species, species-applicable effects, exact field shapes, no duplicate
// kinds); each SKU belongs to at most one species; a pet offers at least one tenure. Any error -> false,
// error = "line N: reason", out untouched.
bool ParseCompanionCatalog(const std::string& text, CompanionCatalog& out, std::string& error);
bool LoadCompanionCatalogFile(const std::string& path, CompanionCatalog& out, std::string& error);
// Every SKU named by a mount species exists in the mount catalog.
bool ValidateAgainstMounts(const CompanionCatalog& c, const MountCatalog& mounts, std::string& error);
const char* EffectKindName(ce::EffectKind k);

// ---------------------------------------------------------------- pet ownership
enum class PetResult : std::uint8_t {
    Ok, UnknownPet, NotAPet, TenureNotOffered, AlreadyPermanent, BadClock, NotOwned, Expired, Dead, AlreadySummoned,
    NotSummoned, TooMany, BadUid
};
const char* PetResultText(PetResult r);
constexpr std::size_t kMaxOwnedPets = 64;  // PROPOSAL (bounded roster)

struct PurchasePlan {
    PetResult result = PetResult::UnknownPet;
    Currency currency = Currency::Gold;
    std::uint32_t price = 0;
    bool renewal = false;             // true: extends / upgrades the existing record (same uid)
    ce::OwnedCompanion record;        // the record after purchase
};

class PetRoster {
public:
    const std::vector<ce::OwnedCompanion>& Owned() const { return owned_; }
    std::uint64_t SummonedUid() const { return summoned_; }
    const ce::OwnedCompanion* Find(std::uint64_t uid) const;
    const ce::OwnedCompanion* Summoned(std::uint64_t nowMs) const;  // nullptr if none or expired

    // Buying a pet the character already holds renews it: rental + rental extends from max(now, expiry); rental +
    // permanent upgrades to permanent (same uid); permanent + anything -> AlreadyPermanent (never charged).
    // newUid is only consumed for a fresh record (caller allocates it via TownItemStore::AllocateUid).
    PurchasePlan PlanPurchase(const CompanionCatalog& cat, std::uint32_t petId, ce::Tenure tenure, std::uint64_t nowMs,
                              std::uint64_t newUid) const;
    PetResult Commit(const PurchasePlan& plan);  // after the store accepted the op

    PetResult Summon(std::uint64_t uid, std::uint64_t nowMs, bool alive);
    PetResult Dismiss();
    // Tick hook: auto-dismisses an expired summoned pet. Returns true if the summoned pet changed.
    bool Tick(std::uint64_t nowMs);

    // Persistence bridge.
    bool LoadFrom(const std::vector<persistence::town::OwnedPetRow>& rows);  // false on any invalid row
    static persistence::town::OwnedPetRow ToRow(const ce::OwnedCompanion& o, bool summoned);

private:
    std::vector<ce::OwnedCompanion> owned_;
    std::uint64_t summoned_ = 0;
};

// Builds the idempotent store op for a pet purchase (wallet charge + pet grant + receipt, one transaction).
constexpr std::uint16_t kOpKindPetPurchase = 0x0C01;  // PROPOSAL op kind (TownItemStore receipts are caller-defined)
bool BuildPetPurchaseOp(const PurchasePlan& plan, std::uint64_t characterId, const std::string& opId,
                        std::int64_t nowMs, persistence::town::OpRequest& out);

}  // namespace mmo::items::companions
