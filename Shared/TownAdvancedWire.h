#pragma once
#include "TownServicesWire.h"
#include "CompanionEffects.h"
#include <array>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

// DevelopmentTownV2 body syntax only. This header authenticates no session,
// restores no vitals, allocates no pet identity and rolls no gameplay effects.
namespace TownAdvancedWire {
namespace v1 = TownServicesWire;
namespace ce = CompanionEffects;
inline constexpr std::uint8_t kVersion = 2;
inline constexpr std::uint32_t Goddess = 64, Pet = 128, kKnownServices = 255;
// Known negative-status identities; the authority separately decides which are cleansable.
inline constexpr std::uint32_t kKnownAilments = 255;
inline constexpr std::size_t kMaxPets = 64, kMaxCatalogEntries = 64;
inline constexpr std::uint16_t kGoddessRestoreOpcode = 85, kPetBuyOpcode = 86,
    kPetSummonOpcode = 87, kPetDismissOpcode = 88;
inline constexpr std::uint16_t kGoddessResultOpcode = 1108, kPetRosterOpcode = 1109,
    kPetCatalogOpcode = 1110, kNpcSpawnV2Opcode = 1111, kDialogOpenV2Opcode = 1112,
    kPetResultOpcode = 1113;
inline constexpr std::size_t kGoddessRestoreSize = 21, kGoddessResultSize = 30,
    kPetBuySize = 27, kPetSummonSize = 25, kPetDismissSize = 25,
    kNpcSpawnV2Size = 64, kDialogOpenV2Size = 29, kPetResultSize = 67,
    kPetRosterHeaderSize = 26, kPetRecordSize = 21,
    kPetCatalogHeaderSize = 22, kCatalogEntryBaseSize = 63, kEffectSize = 15;
inline constexpr std::size_t kPetRosterMaxSize = kPetRosterHeaderSize + kMaxPets*kPetRecordSize;
inline constexpr std::size_t kPetCatalogMaxSize = kPetCatalogHeaderSize +
    kMaxCatalogEntries*(kCatalogEntryBaseSize + ce::kMaximumEffects*kEffectSize);
static_assert(v1::kKnownServices == 63 && ce::kMaximumEffects == 16,
              "V2 keeps the existing V1 service and companion descriptor contracts pinned");
using Name = v1::Name;
using v1::MakeName;
using v1::ValidName;
template<std::size_t N> using Body = v1::Body<N>;
using GoddessRestoreBody = Body<kGoddessRestoreSize>;
using GoddessResultBody = Body<kGoddessResultSize>;
using PetBuyBody = Body<kPetBuySize>;
using PetSummonBody = Body<kPetSummonSize>;
using PetDismissBody = Body<kPetDismissSize>;
using NpcSpawnV2Body = Body<kNpcSpawnV2Size>;
using DialogOpenV2Body = Body<kDialogOpenV2Size>;
using PetResultBody = Body<kPetResultSize>;

// Explicit wire identities. Server-local result enums must be mapped by name,
// not cast: the pet outcome set also includes transport/service refusals.
enum class GoddessCode : std::uint8_t {
    Ok=0, UnknownNpc=1, NotGoddess=2, WrongMap=3, OutOfRange=4, BadPosition=5,
    Dead=6, InCombat=7, OnCooldown=8, NothingToRestore=9, NotEnoughGold=10, BadState=11,
    Stale=12, Conflict=13, Unavailable=14
};
enum class PetOperation : std::uint8_t { Buy=1, Summon=2, Dismiss=3 };
enum class PetCode : std::uint8_t {
    Ok=0, UnknownPet=1, NotAPet=2, TenureNotOffered=3, AlreadyPermanent=4,
    BadClock=5, NotOwned=6, Expired=7, Dead=8, AlreadySummoned=9, NotSummoned=10,
    TooMany=11, BadUid=12, Forbidden=13, Conflict=14, Stale=15,
    InsufficientGold=16, InsufficientPoints=17, UnknownNpc=18, OutOfRange=19, Unavailable=20
};
struct GoddessRestore { std::uint64_t requestId=0;std::uint32_t npcId=0;std::uint64_t contextId=0; };
struct GoddessResult {
    std::uint64_t requestId=0;std::uint32_t npcId=0;std::uint64_t contextId=0;
    GoddessCode code=GoddessCode::BadState;
    std::uint32_t clearedAilments=0, retryAfterMs=0;
};
struct PetBuy {
    std::uint64_t requestId=0;std::uint32_t npcId=0;std::uint64_t contextId=0;
    std::uint32_t catalogId=0;ce::Tenure tenure=ce::Tenure::Permanent;
    TownItemRules::Currency currency=TownItemRules::Currency::Gold;
};
struct PetSummon { std::uint64_t requestId=0, expectedRosterRevision=0, instanceUid=0; };
struct PetDismiss { std::uint64_t requestId=0, expectedRosterRevision=0, instanceUid=0; };
struct NpcSpawnV2 {
    std::uint32_t npcId=0,mapId=0;float x=0,y=0;
    std::uint32_t services=0,shopTableId=0;Name name{};
    std::uint16_t facing=0;float radius=3;
};
struct DialogOpenV2 {
    std::uint64_t requestId=0;std::uint32_t npcId=0;std::uint64_t contextId=0;
    std::uint32_t services=0,shopTableId=0;
};
struct PetRoster {
    std::uint64_t revision=0, serverEpochMs=0, activeUid=0;
    std::vector<ce::OwnedCompanion> pets;
};
struct CatalogEntry {
    std::uint32_t catalogId=0;Name name{};
    TownItemRules::Currency currency=TownItemRules::Currency::Gold;
    std::uint64_t price7=0,price30=0,pricePermanent=0;
    std::vector<ce::Effect> effects;
};
struct PetCatalog {
    std::uint32_t npcId=0;std::uint64_t contextId=0, revision=0;
    std::vector<CatalogEntry> entries;
};
struct PetResult {
    std::uint64_t requestId=0;
    PetOperation operation=PetOperation::Buy;PetCode code=PetCode::Unavailable;
    std::uint32_t npcId=0;std::uint64_t contextId=0;
    std::uint32_t catalogId=0;std::uint64_t instanceUid=0;
    std::uint64_t rosterRevision=0,walletRevision=0;
    TownItemRules::CurrencyBalance balance{};
};
constexpr std::uint32_t ServicesFromNpcKind(std::uint32_t kind) noexcept
{ return kind==10 ? Goddess : kind==11 ? Pet : v1::ServicesFromNpcKind(kind); }
constexpr bool ValidServiceMask(std::uint32_t mask) noexcept
{ return mask!=0 && !(mask&~kKnownServices); }
constexpr bool ValidTable(std::uint32_t services,std::uint32_t table) noexcept
{ return ValidServiceMask(services) && ((services&v1::Shop) ? table!=0 : table==0); }
inline bool Valid(const GoddessRestore& v) noexcept
{ return v.requestId && v1::ValidNpcId(v.npcId) && v.contextId; }
inline bool Valid(const GoddessResult& v) noexcept
{
    if(!v.requestId || !v1::ValidNpcId(v.npcId) || !v.contextId ||
       static_cast<std::uint8_t>(v.code)>14 || (v.clearedAilments&~kKnownAilments))return false;
    if(v.code!=GoddessCode::Ok && v.clearedAilments)return false;
    return !v.retryAfterMs || v.code==GoddessCode::Ok ||
        v.code==GoddessCode::OnCooldown || v.code==GoddessCode::InCombat;
}
inline bool Valid(const PetBuy& v) noexcept
{ return v.requestId && v1::ValidNpcId(v.npcId) && v.contextId && v.catalogId && ce::Valid(v.tenure) &&
    TownItemRules::ValidCurrency(static_cast<std::uint8_t>(v.currency)); }
inline bool Valid(const PetSummon& v) noexcept
{ return v.requestId && v.expectedRosterRevision && v.instanceUid; }
inline bool Valid(const PetDismiss& v) noexcept
{ return v.requestId && v.expectedRosterRevision && v.instanceUid; }
inline bool Valid(const NpcSpawnV2& v) noexcept
{ return v1::ValidNpcId(v.npcId) && v1::ValidNpcId(v.mapId) && v1::ValidCoordinate(v.x) &&
    v1::ValidCoordinate(v.y) && ValidTable(v.services,v.shopTableId) && v1::ValidName(v.name) &&
    v.facing<=359 && std::isfinite(v.radius) && v.radius>=1 && v.radius<=8; }
inline bool Valid(const DialogOpenV2& v) noexcept
{ return v.requestId && v1::ValidNpcId(v.npcId) && v.contextId && ValidTable(v.services,v.shopTableId); }
inline bool Valid(const PetRoster& v) noexcept
{
    if(!v.revision || v.serverEpochMs>ce::kMaximumEpochMs || v.pets.size()>kMaxPets)return false;
    bool activeFound=v.activeUid==0;
    for(std::size_t i=0;i<v.pets.size();++i) {
        const auto& pet=v.pets[i];
        if(pet.kind!=ce::CompanionKind::Pet || !ce::ValidOwnership(pet))return false;
        for(std::size_t j=0;j<i;++j)
            if(v.pets[j].instanceUid==pet.instanceUid || v.pets[j].catalogId==pet.catalogId)return false;
        if(pet.instanceUid==v.activeUid) { if(!ce::IsActive(pet,v.serverEpochMs))return false;activeFound=true; }
    }
    return activeFound;
}
inline bool Valid(const CatalogEntry& v) noexcept
{
    if(!v.catalogId || !v1::ValidName(v.name) || !TownItemRules::ValidCurrency(static_cast<std::uint8_t>(v.currency)) ||
       (!v.price7&&!v.price30&&!v.pricePermanent) || v.price7>TownItemRules::kMaxBalance ||
       v.price30>TownItemRules::kMaxBalance || v.pricePermanent>TownItemRules::kMaxBalance)return false;
    if(v.effects.size()>ce::kMaximumEffects)return false;
    std::uint32_t seen=0;
    for(const auto& effect:v.effects) {
        if(!ce::ValidEffect(ce::CompanionKind::Pet,effect))return false;
        const auto bit=std::uint32_t{1}<<static_cast<std::uint8_t>(effect.kind);
        if(seen&bit)return false;
        seen|=bit;
    }
    return true;
}
inline bool Valid(const PetCatalog& v) noexcept
{
    if(!v1::ValidNpcId(v.npcId) || !v.contextId || !v.revision || v.entries.size()>kMaxCatalogEntries)return false;
    for(std::size_t i=0;i<v.entries.size();++i) {
        if(!Valid(v.entries[i]))return false;
        for(std::size_t j=0;j<i;++j)if(v.entries[j].catalogId==v.entries[i].catalogId)return false;
    }
    return true;
}
inline bool Valid(const PetResult& v) noexcept
{
    const auto op=static_cast<std::uint8_t>(v.operation);
    if(!v.requestId || op<1 || op>3 || static_cast<std::uint8_t>(v.code)>20 || !TownItemRules::ValidBalance(v.balance))return false;
    const bool buy=v.operation==PetOperation::Buy,ok=v.code==PetCode::Ok;
    if(buy) { if(!v1::ValidNpcId(v.npcId) || !v.contextId || !v.catalogId)return false; }
    else if(v.npcId || v.contextId || v.catalogId || !v.instanceUid)return false;
    if(!ok)return !v.rosterRevision && !v.walletRevision && !v.balance.gold && !v.balance.points && (!buy || !v.instanceUid);
    return v.instanceUid && v.rosterRevision && (buy ? v.walletRevision!=0 :
        (!v.walletRevision&&!v.balance.gold&&!v.balance.points));
}
namespace detail {
// Reuse the pinned V1 explicit-LE byte primitives; no host structure is copied.
using Writer=v1::detail::Writer;using Reader=v1::detail::Reader;
inline void Put(Writer& w,const GoddessRestore& v){w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);}
inline void Get(Reader& r,GoddessRestore& v){v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();}
inline void Put(Writer& w,const GoddessResult& v){w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U8(static_cast<std::uint8_t>(v.code));w.U32(v.clearedAilments);w.U32(v.retryAfterMs);}
inline void Get(Reader& r,GoddessResult& v){v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.code=static_cast<GoddessCode>(r.U8());v.clearedAilments=r.U32();v.retryAfterMs=r.U32();}
inline void Put(Writer& w,const PetBuy& v){w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U32(v.catalogId);w.U8(static_cast<std::uint8_t>(v.tenure));w.U8(static_cast<std::uint8_t>(v.currency));}
inline void Get(Reader& r,PetBuy& v){v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.catalogId=r.U32();v.tenure=static_cast<ce::Tenure>(r.U8());v.currency=static_cast<TownItemRules::Currency>(r.U8());}
template<class T>inline void PutAction(Writer& w,const T& v){w.U64(v.requestId);w.U64(v.expectedRosterRevision);w.U64(v.instanceUid);}
template<class T>inline void GetAction(Reader& r,T& v){v.requestId=r.U64();v.expectedRosterRevision=r.U64();v.instanceUid=r.U64();}
inline void Put(Writer& w,const PetSummon& v){PutAction(w,v);}inline void Get(Reader& r,PetSummon& v){GetAction(r,v);}
inline void Put(Writer& w,const PetDismiss& v){PutAction(w,v);}inline void Get(Reader& r,PetDismiss& v){GetAction(r,v);}
inline void Put(Writer& w,const NpcSpawnV2& v){w.U32(v.npcId);w.U32(v.mapId);w.Float(v.x);w.Float(v.y);w.U32(v.services);w.U32(v.shopTableId);w.Text(v.name);w.U16(v.facing);w.Float(v.radius);}
inline void Get(Reader& r,NpcSpawnV2& v){v.npcId=r.U32();v.mapId=r.U32();v.x=r.Float();v.y=r.Float();v.services=r.U32();v.shopTableId=r.U32();v.name=r.Text();v.facing=r.U16();v.radius=r.Float();}
inline void Put(Writer& w,const DialogOpenV2& v){w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U32(v.services);w.U32(v.shopTableId);}
inline void Get(Reader& r,DialogOpenV2& v){v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.services=r.U32();v.shopTableId=r.U32();}
inline void Put(Writer& w,const PetResult& v){w.U64(v.requestId);w.U8(static_cast<std::uint8_t>(v.operation));w.U8(static_cast<std::uint8_t>(v.code));w.U32(v.npcId);w.U64(v.contextId);w.U32(v.catalogId);w.U64(v.instanceUid);w.U64(v.rosterRevision);w.U64(v.walletRevision);w.U64(v.balance.gold);w.U64(v.balance.points);}
inline void Get(Reader& r,PetResult& v){v.requestId=r.U64();v.operation=static_cast<PetOperation>(r.U8());v.code=static_cast<PetCode>(r.U8());v.npcId=r.U32();v.contextId=r.U64();v.catalogId=r.U32();v.instanceUid=r.U64();v.rosterRevision=r.U64();v.walletRevision=r.U64();v.balance.gold=r.U64();v.balance.points=r.U64();}
inline void Put(Writer& w,const ce::OwnedCompanion& v){w.U64(v.instanceUid);w.U32(v.catalogId);w.U8(static_cast<std::uint8_t>(v.tenure));w.U64(v.expiresAtMs);}
inline void Get(Reader& r,ce::OwnedCompanion& v){v.kind=ce::CompanionKind::Pet;v.instanceUid=r.U64();v.catalogId=r.U32();v.tenure=static_cast<ce::Tenure>(r.U8());v.expiresAtMs=r.U64();}
inline void Put(Writer& w,const ce::Effect& v){w.U8(static_cast<std::uint8_t>(v.kind));w.U64(v.value);w.U16(v.chanceBasisPoints);w.U32(v.skillId);}
inline void Get(Reader& r,ce::Effect& v){v.kind=static_cast<ce::EffectKind>(r.U8());v.value=r.U64();v.chanceBasisPoints=r.U16();v.skillId=r.U32();}
template<class T>struct Size;
#define MMO_TOWN_ADV_SIZE(T,N) template<>struct Size<T>{static constexpr std::size_t value=N;}
MMO_TOWN_ADV_SIZE(GoddessRestore,kGoddessRestoreSize);MMO_TOWN_ADV_SIZE(GoddessResult,kGoddessResultSize);
MMO_TOWN_ADV_SIZE(PetBuy,kPetBuySize);MMO_TOWN_ADV_SIZE(PetSummon,kPetSummonSize);MMO_TOWN_ADV_SIZE(PetDismiss,kPetDismissSize);
MMO_TOWN_ADV_SIZE(NpcSpawnV2,kNpcSpawnV2Size);MMO_TOWN_ADV_SIZE(DialogOpenV2,kDialogOpenV2Size);MMO_TOWN_ADV_SIZE(PetResult,kPetResultSize);
#undef MMO_TOWN_ADV_SIZE
} // namespace detail

template<class T>bool Encode(const T& value,Body<detail::Size<T>::value>& out)
{
    if(!Valid(value))return false;
    Body<detail::Size<T>::value> candidate{};detail::Writer w{candidate.data(),candidate.size()};w.U8(kVersion);detail::Put(w,value);
    if(!w.Done())return false;
    out=candidate;return true;
}
template<class T>bool Decode(const void* data,std::size_t size,T& out)
{
    if(!data || size!=detail::Size<T>::value)return false;
    detail::Reader r{static_cast<const std::uint8_t*>(data),size};if(r.U8()!=kVersion)return false;
    T candidate{};detail::Get(r,candidate);if(!r.Done()||!Valid(candidate))return false;
    out=std::move(candidate);return true;
}
inline bool Encode(const PetRoster& value,std::vector<std::uint8_t>& out)
{
    if(!Valid(value))return false;
    std::vector<std::uint8_t> candidate(kPetRosterHeaderSize+value.pets.size()*kPetRecordSize);
    detail::Writer w{candidate.data(),candidate.size()};w.U8(kVersion);w.U64(value.revision);w.U64(value.serverEpochMs);w.U64(value.activeUid);w.U8(static_cast<std::uint8_t>(value.pets.size()));
    for(const auto& pet:value.pets)detail::Put(w,pet);
    if(!w.Done())return false;
    out=std::move(candidate);return true;
}
inline bool Decode(const void* data,std::size_t size,PetRoster& out)
{
    if(!data||size<kPetRosterHeaderSize||size>kPetRosterMaxSize)return false;
    detail::Reader r{static_cast<const std::uint8_t*>(data),size};if(r.U8()!=kVersion)return false;
    PetRoster candidate;candidate.revision=r.U64();candidate.serverEpochMs=r.U64();candidate.activeUid=r.U64();const auto count=r.U8();
    if(std::size_t(count)>kMaxPets||size!=kPetRosterHeaderSize+std::size_t(count)*kPetRecordSize)return false;
    candidate.pets.resize(count);for(auto& pet:candidate.pets)detail::Get(r,pet);
    if(!r.Done()||!Valid(candidate))return false;
    out=std::move(candidate);return true;
}
inline bool Encode(const PetCatalog& value,std::vector<std::uint8_t>& out)
{
    if(!Valid(value))return false;
    std::size_t size=kPetCatalogHeaderSize;for(const auto& entry:value.entries)size+=kCatalogEntryBaseSize+entry.effects.size()*kEffectSize;
    std::vector<std::uint8_t> candidate(size);detail::Writer w{candidate.data(),candidate.size()};w.U8(kVersion);w.U32(value.npcId);w.U64(value.contextId);w.U64(value.revision);w.U8(static_cast<std::uint8_t>(value.entries.size()));
    for(const auto& entry:value.entries){w.U32(entry.catalogId);w.Text(entry.name);w.U8(static_cast<std::uint8_t>(entry.currency));w.U64(entry.price7);w.U64(entry.price30);w.U64(entry.pricePermanent);w.U8(static_cast<std::uint8_t>(entry.effects.size()));for(const auto& effect:entry.effects)detail::Put(w,effect);}
    if(!w.Done())return false;
    out=std::move(candidate);return true;
}
inline bool Decode(const void* data,std::size_t size,PetCatalog& out)
{
    if(!data||size<kPetCatalogHeaderSize||size>kPetCatalogMaxSize)return false;
    detail::Reader r{static_cast<const std::uint8_t*>(data),size};if(r.U8()!=kVersion)return false;
    PetCatalog candidate;candidate.npcId=r.U32();candidate.contextId=r.U64();candidate.revision=r.U64();const auto count=r.U8();if(std::size_t(count)>kMaxCatalogEntries)return false;
    for(std::size_t i=0;i<count;++i){CatalogEntry entry;entry.catalogId=r.U32();entry.name=r.Text();entry.currency=static_cast<TownItemRules::Currency>(r.U8());entry.price7=r.U64();entry.price30=r.U64();entry.pricePermanent=r.U64();const auto effects=r.U8();if(std::size_t(effects)>ce::kMaximumEffects)return false;entry.effects.resize(effects);for(auto& effect:entry.effects)detail::Get(r,effect);candidate.entries.push_back(std::move(entry));}
    if(!r.Done()||!Valid(candidate))return false;
    out=std::move(candidate);return true;
}
} // namespace TownAdvancedWire
