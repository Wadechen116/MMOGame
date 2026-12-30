#pragma once

#include "GameTypes.h"
#include "TownItemRules.h"
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string_view>
#include <vector>
#include <utility>

// DevelopmentTownV1 body syntax only. Importing this file enables no packet,
// authenticates no session and spends no money. The caller owns Hello, central
// feature latching, active-world/NPC context, request deduplication and commits.
namespace TownServicesWire {
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kNameBytes = 33, kMaxOffers = 64, kInventorySlots = 50;
inline constexpr std::uint32_t kMaxQuantity = 1000000;
inline constexpr std::uint32_t NpcFeature = 1, ShopFeature = 2, WalletFeature = 4,
                               EquipmentFeature = 8, SniperFeature = 16;
inline constexpr std::uint32_t kKnownFeatures = 31;
inline constexpr std::uint32_t Shop = 1, Enhance = 2, Socket = 4, Mount = 8,
                               Teleport = 16, Warehouse = 32, kKnownServices = 63;
inline constexpr std::uint16_t kCapabilitiesOpcode = 80, kInteractOpcode = 81,
    kCloseRequestOpcode = 82, kBuyOpcode = 83, kSellOpcode = 84;
inline constexpr std::uint16_t kNpcSpawnOpcode = 1100, kNpcDespawnOpcode = 1101,
    kDialogOpenOpcode = 1102, kDialogCloseOpcode = 1103, kShopListOpcode = 1104,
    kServiceResultOpcode = 1105, kWalletOpcode = 1106, kEquipmentOpcode = 1107;
inline constexpr std::size_t kCapabilitiesSize = 5, kInteractSize = 13,
    kCloseRequestSize = 21, kBuySize = 30, kSellSize = 35, kNpcSpawnSize = 64,
    kNpcDespawnSize = 5, kDialogOpenSize = 29, kDialogCloseSize = 14,
    kShopListHeaderSize = 22, kOfferSize = 66, kItemInstanceSize = 42,
    kServiceResultSize = 98, kWalletSize = 25, kEquipmentSize = 849;
static_assert(TownItemRules::kStorageSlots == 20 && TownItemRules::kActiveSlots == 17 &&
              TownItemRules::kLegacySlots == 6 && TownItemRules::kKnownClassMask == 31,
              "DevelopmentTownV1 pins storage/class metadata; extensions need review");
static_assert(TownItemRules::ItemInstance{}.gems.size() == 4,
              "DevelopmentTownV1 pins four encoded gem positions");
using Name = std::array<char,kNameBytes>;
template<std::size_t N> using Body = std::array<std::uint8_t,N>;
using CapabilitiesBody = Body<kCapabilitiesSize>;
using InteractBody = Body<kInteractSize>;
using CloseRequestBody = Body<kCloseRequestSize>;
using BuyBody = Body<kBuySize>;
using SellBody = Body<kSellSize>;
using NpcSpawnBody = Body<kNpcSpawnSize>;
using NpcDespawnBody = Body<kNpcDespawnSize>;
using DialogOpenBody = Body<kDialogOpenSize>;
using DialogCloseBody = Body<kDialogCloseSize>;
using ServiceResultBody = Body<kServiceResultSize>;
using WalletBody = Body<kWalletSize>;
using EquipmentBody = Body<kEquipmentSize>;

enum class CloseReason : std::uint8_t {
    PlayerClosed = 1, OutOfRange = 2, WorldChanged = 3, Dead = 4,
    Disconnected = 5, Replaced = 6, Unavailable = 7
};
enum class Operation : std::uint8_t { Buy = 1, Sell = 2 };
enum class ResultCode : std::uint8_t {
    Ok = 0, InvalidRequest = 1, OutOfRange = 2, Unavailable = 3,
    InsufficientGold = 4, InsufficientPoints = 5, InventoryFull = 6,
    Forbidden = 7, Cooldown = 8, Conflict = 9, Stale = 10,
    NotFound = 11, LimitExceeded = 12
};
struct Capabilities { std::uint32_t features = 0; };
struct Interact { std::uint64_t requestId = 0; std::uint32_t npcId = 0; };
struct CloseRequest { std::uint64_t requestId = 0; std::uint32_t npcId = 0; std::uint64_t contextId = 0; };
struct Buy {
    std::uint64_t requestId = 0; std::uint32_t npcId = 0; std::uint64_t contextId = 0;
    std::uint32_t itemId = 0, quantity = 0;
    TownItemRules::Currency currency = TownItemRules::Currency::Gold;
};
struct Sell {
    std::uint64_t requestId = 0; std::uint32_t npcId = 0; std::uint64_t contextId = 0;
    std::uint8_t inventorySlot = 255; std::uint64_t expectedInstanceUid = 0;
    std::uint32_t quantity = 0;
    // Requested settlement currency must match the server catalog; never overrides it.
    TownItemRules::Currency currency = TownItemRules::Currency::Gold;
};
struct NpcSpawn {
    std::uint32_t npcId = 0, mapId = 0; float x = 0, y = 0;
    std::uint32_t services = 0, shopTableId = 0; Name name{};
    std::uint16_t facing = 0; float radius = 3;
};
struct NpcDespawn { std::uint32_t npcId = 0; };
struct DialogOpen {
    std::uint64_t requestId = 0; std::uint32_t npcId = 0; std::uint64_t contextId = 0;
    std::uint32_t services = 0, shopTableId = 0;
};
struct DialogClose {
    std::uint32_t npcId = 0; std::uint64_t contextId = 0;
    CloseReason reason = CloseReason::PlayerClosed;
};
struct Offer {
    std::uint32_t itemId = 0; Name name{};
    ItemType itemType = ItemType::Material; WeaponClass weaponClass = WeaponClass::None;
    std::uint16_t requiredLevel = 0; std::uint32_t classMask = 0, quantityLimit = 0;
    std::uint64_t goldPrice = 0, pointPrice = 0;
    std::uint8_t currencies = 0; // bit0 Gold, bit1 Points; zero is invalid.
};
struct ShopList {
    std::uint32_t npcId = 0; std::uint64_t contextId = 0, revision = 0;
    std::vector<Offer> offers;
};
struct Wallet {
    std::uint64_t revision = 0;
    TownItemRules::CurrencyBalance balance{};
};
struct Equipment {
    std::uint64_t revision = 0;
    TownItemRules::Equipment entries{};
};
struct ServiceResult {
    std::uint64_t requestId = 0; std::uint32_t npcId = 0; std::uint64_t contextId = 0;
    Operation operation = Operation::Buy; ResultCode code = ResultCode::InvalidRequest;
    std::uint64_t inventoryRevision = 0, walletRevision = 0;
    TownItemRules::CurrencyBalance balance{};
    std::uint8_t inventorySlot = 255;
    TownItemRules::ItemInstance item{};
};

inline bool ValidName(const Name& name) noexcept
{
    bool ended = false;
    if (!name[0]) return false;
    for (const char raw : name) {
        const auto ch = static_cast<unsigned char>(raw);
        if (ended) { if (ch) return false; }
        else if (!ch) ended = true;
        else if (ch < 32 || ch > 126) return false;
    }
    return ended;
}
inline bool MakeName(std::string_view text,Name& out) noexcept
{
    if (text.empty() || text.size() >= kNameBytes) return false;
    Name candidate{};
    for (std::size_t i = 0; i < text.size(); ++i) candidate[i] = text[i];
    if (!ValidName(candidate)) return false;
    out = candidate; return true;
}
// Server-local NpcKind is a discriminant, never a service bitmask.
constexpr std::uint32_t ServicesFromNpcKind(std::uint32_t kind) noexcept
{
    return kind >= 1 && kind <= 4 ? Shop : kind == 5 ? Enhance : kind == 6 ? Socket :
        kind == 7 ? Mount : kind == 8 ? Teleport : kind == 9 ? Warehouse : 0;
}
inline bool ValidServiceMask(std::uint32_t mask) noexcept
{ return mask != 0 && !(mask & ~kKnownServices); }
inline bool ValidTable(std::uint32_t services,std::uint32_t table) noexcept
{ return ValidServiceMask(services) && ((services & Shop) ? table != 0 : table == 0); }
inline bool ValidCoordinate(float value) noexcept
{ return std::isfinite(value) && !std::signbit(value) && value < 65536.0f; }
constexpr bool ValidNpcId(std::uint32_t value) noexcept { return value != 0 && value <= 65535; }
inline bool EmptyItem(const TownItemRules::ItemInstance& item) noexcept
{
    if (item.instanceUid || item.itemId || item.quantity || item.enhance || item.socketCount || item.expiresAt) return false;
    for (const auto gem : item.gems) if (gem) return false;
    return true;
}
inline bool Valid(const Capabilities& v) noexcept { return v.features && !(v.features & ~kKnownFeatures); }
inline bool HasFeature(const Capabilities& v,std::uint32_t bit) noexcept
{ return Valid(v) && bit && !(bit & (bit-1)) && !(bit & ~kKnownFeatures) && (v.features & bit); }
inline bool Valid(const Interact& v) noexcept { return v.requestId && ValidNpcId(v.npcId); }
inline bool Valid(const CloseRequest& v) noexcept { return v.requestId && ValidNpcId(v.npcId) && v.contextId; }
inline bool Valid(const Buy& v) noexcept
{
    const auto currency = static_cast<std::uint8_t>(v.currency);
    return v.requestId && ValidNpcId(v.npcId) && v.contextId && v.itemId && v.quantity && v.quantity <= kMaxQuantity && currency <= 1;
}
inline bool Valid(const Sell& v) noexcept
{ return v.requestId && ValidNpcId(v.npcId) && v.contextId && v.inventorySlot < kInventorySlots && v.expectedInstanceUid && v.quantity && v.quantity <= kMaxQuantity && static_cast<std::uint8_t>(v.currency) <= 1; }
inline bool Valid(const NpcSpawn& v) noexcept
{ return ValidNpcId(v.npcId) && ValidNpcId(v.mapId) && ValidCoordinate(v.x) && ValidCoordinate(v.y) &&
    ValidTable(v.services,v.shopTableId) && ValidName(v.name) && v.facing <= 359 &&
    std::isfinite(v.radius) && v.radius >= 1 && v.radius <= 8; }
inline bool Valid(const NpcDespawn& v) noexcept { return ValidNpcId(v.npcId); }
inline bool Valid(const DialogOpen& v) noexcept
{ return v.requestId && ValidNpcId(v.npcId) && v.contextId && ValidTable(v.services,v.shopTableId); }
inline bool Valid(const DialogClose& v) noexcept
{ return ValidNpcId(v.npcId) && v.contextId && static_cast<std::uint8_t>(v.reason) >= 1 && static_cast<std::uint8_t>(v.reason) <= 7; }
inline bool Valid(const Offer& v) noexcept
{
    const auto type = static_cast<unsigned>(v.itemType);
    const auto weapon = static_cast<unsigned>(v.weaponClass);
    if (!v.itemId || !ValidName(v.name) || type > 20 || weapon > 13 ||
        v.requiredLevel < 1 || v.requiredLevel > 1000 || (v.classMask & ~std::uint32_t(31)) ||
        !v.quantityLimit || v.quantityLimit > kMaxQuantity ||
        !v.currencies || (v.currencies & ~std::uint8_t(3)) ||
        (!(v.currencies & 1) && v.goldPrice) || (!(v.currencies & 2) && v.pointPrice) ||
        v.goldPrice > std::uint64_t((std::numeric_limits<std::int64_t>::max)()) ||
        v.pointPrice > std::uint64_t((std::numeric_limits<std::int64_t>::max)())) return false;
    return TownItemRules::ValidItemMetadata({v.itemType,v.weaponClass,
        TownItemRules::ExpectedHands(v.weaponClass),v.classMask,v.requiredLevel});
}
inline bool Valid(const ShopList& v) noexcept
{
    if (!ValidNpcId(v.npcId) || !v.contextId || !v.revision || v.offers.size() > kMaxOffers) return false;
    for (std::size_t i = 0; i < v.offers.size(); ++i) {
        if (!Valid(v.offers[i])) return false;
        for (std::size_t j = 0; j < i; ++j) if (v.offers[i].itemId == v.offers[j].itemId) return false;
    }
    return true;
}
inline bool Valid(const Wallet& v) noexcept { return v.revision && TownItemRules::ValidBalance(v.balance); }
inline bool Valid(const Equipment& v) noexcept { return v.revision && TownItemRules::ValidEquipment(v.entries); }
inline bool Valid(const ServiceResult& v) noexcept
{
    const auto op = static_cast<std::uint8_t>(v.operation), code = static_cast<std::uint8_t>(v.code);
    if (!v.requestId || !ValidNpcId(v.npcId) || !v.contextId || op < 1 || op > 2 || code > 12) return false;
    if (v.code != ResultCode::Ok)
        return !v.inventoryRevision && !v.walletRevision && !v.balance.gold && !v.balance.points && v.inventorySlot == 255 && EmptyItem(v.item);
    return v.inventoryRevision && v.walletRevision && v.inventorySlot < kInventorySlots &&
        TownItemRules::ValidBalance(v.balance) && TownItemRules::ValidItemInstance(v.item) &&
        (v.operation != Operation::Buy || !EmptyItem(v.item));
}

namespace detail {
struct Writer {
    std::uint8_t* data; std::size_t size, at = 0; bool ok = true;
    void U8(std::uint8_t v) { if(at>=size){ok=false;return;}data[at++] = v; }
    void U16(std::uint16_t v) { for (unsigned i=0;i<2;++i) U8(std::uint8_t(v>>(8*i))); }
    void U32(std::uint32_t v) { for (unsigned i=0;i<4;++i) U8(std::uint8_t(v>>(8*i))); }
    void U64(std::uint64_t v) { for (unsigned i=0;i<8;++i) U8(std::uint8_t(v>>(8*i))); }
    void Float(float v) { static_assert(sizeof(float)==4 && std::numeric_limits<float>::is_iec559,"town requires IEEE binary32"); std::uint32_t bits=0;std::memcpy(&bits,&v,4);U32(bits); }
    void Text(const Name& v) { for (char ch:v) U8(static_cast<std::uint8_t>(ch)); }
    bool Done() const { return ok && at == size; }
};
struct Reader {
    const std::uint8_t* data; std::size_t size, at = 0; bool ok = true;
    std::uint8_t U8() { if(at>=size){ok=false;return 0;}return data[at++]; }
    std::uint16_t U16() { std::uint16_t v=0;for(unsigned i=0;i<2;++i)v|=std::uint16_t(U8())<<(8*i);return v; }
    std::uint32_t U32() { std::uint32_t v=0;for(unsigned i=0;i<4;++i)v|=std::uint32_t(U8())<<(8*i);return v; }
    std::uint64_t U64() { std::uint64_t v=0;for(unsigned i=0;i<8;++i)v|=std::uint64_t(U8())<<(8*i);return v; }
    float Float() { const auto bits=U32();float v=0;std::memcpy(&v,&bits,4);return v; }
    Name Text() { Name v{};for(char& ch:v)ch=static_cast<char>(U8());return v; }
    bool Done() const { return ok && at == size; }
};
inline void Put(Writer& w,const Capabilities& v) { w.U32(v.features); }
inline void Get(Reader& r,Capabilities& v) { v.features=r.U32(); }
inline void Put(Writer& w,const Interact& v) { w.U64(v.requestId);w.U32(v.npcId); }
inline void Get(Reader& r,Interact& v) { v.requestId=r.U64();v.npcId=r.U32(); }
inline void Put(Writer& w,const CloseRequest& v) { w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId); }
inline void Get(Reader& r,CloseRequest& v) { v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64(); }
inline void Put(Writer& w,const Buy& v) { w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U32(v.itemId);w.U32(v.quantity);w.U8(static_cast<std::uint8_t>(v.currency)); }
inline void Get(Reader& r,Buy& v) { v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.itemId=r.U32();v.quantity=r.U32();v.currency=static_cast<TownItemRules::Currency>(r.U8()); }
inline void Put(Writer& w,const Sell& v) { w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U8(v.inventorySlot);w.U64(v.expectedInstanceUid);w.U32(v.quantity);w.U8(static_cast<std::uint8_t>(v.currency)); }
inline void Get(Reader& r,Sell& v) { v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.inventorySlot=r.U8();v.expectedInstanceUid=r.U64();v.quantity=r.U32();v.currency=static_cast<TownItemRules::Currency>(r.U8()); }
inline void Put(Writer& w,const NpcSpawn& v) { w.U32(v.npcId);w.U32(v.mapId);w.Float(v.x);w.Float(v.y);w.U32(v.services);w.U32(v.shopTableId);w.Text(v.name);w.U16(v.facing);w.Float(v.radius); }
inline void Get(Reader& r,NpcSpawn& v) { v.npcId=r.U32();v.mapId=r.U32();v.x=r.Float();v.y=r.Float();v.services=r.U32();v.shopTableId=r.U32();v.name=r.Text();v.facing=r.U16();v.radius=r.Float(); }
inline void Put(Writer& w,const NpcDespawn& v) { w.U32(v.npcId); }
inline void Get(Reader& r,NpcDespawn& v) { v.npcId=r.U32(); }
inline void Put(Writer& w,const DialogOpen& v) { w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U32(v.services);w.U32(v.shopTableId); }
inline void Get(Reader& r,DialogOpen& v) { v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.services=r.U32();v.shopTableId=r.U32(); }
inline void Put(Writer& w,const DialogClose& v) { w.U32(v.npcId);w.U64(v.contextId);w.U8(static_cast<std::uint8_t>(v.reason)); }
inline void Get(Reader& r,DialogClose& v) { v.npcId=r.U32();v.contextId=r.U64();v.reason=static_cast<CloseReason>(r.U8()); }
inline void Put(Writer& w,const Offer& v) { w.U32(v.itemId);w.Text(v.name);w.U8(static_cast<std::uint8_t>(v.itemType));w.U8(static_cast<std::uint8_t>(v.weaponClass));w.U16(v.requiredLevel);w.U32(v.classMask);w.U32(v.quantityLimit);w.U64(v.goldPrice);w.U64(v.pointPrice);w.U8(v.currencies); }
inline void Get(Reader& r,Offer& v) { v.itemId=r.U32();v.name=r.Text();v.itemType=static_cast<ItemType>(r.U8());v.weaponClass=static_cast<WeaponClass>(r.U8());v.requiredLevel=r.U16();v.classMask=r.U32();v.quantityLimit=r.U32();v.goldPrice=r.U64();v.pointPrice=r.U64();v.currencies=r.U8(); }
inline void Put(Writer& w,const TownItemRules::ItemInstance& v) { w.U64(v.instanceUid);w.U32(v.itemId);w.U32(v.quantity);w.U8(v.enhance);w.U8(v.socketCount);for(const auto g:v.gems)w.U32(g);w.U64(v.expiresAt); }
inline void Get(Reader& r,TownItemRules::ItemInstance& v) { v.instanceUid=r.U64();v.itemId=r.U32();v.quantity=r.U32();v.enhance=r.U8();v.socketCount=r.U8();for(auto& g:v.gems)g=r.U32();v.expiresAt=r.U64(); }
inline void Put(Writer& w,const Wallet& v) { w.U64(v.revision);w.U64(v.balance.gold);w.U64(v.balance.points); }
inline void Get(Reader& r,Wallet& v) { v.revision=r.U64();v.balance.gold=r.U64();v.balance.points=r.U64(); }
inline void Put(Writer& w,const Equipment& v) { w.U64(v.revision);for(const auto& item:v.entries)Put(w,item); }
inline void Get(Reader& r,Equipment& v) { v.revision=r.U64();for(auto& item:v.entries)Get(r,item); }
inline void Put(Writer& w,const ServiceResult& v) { w.U64(v.requestId);w.U32(v.npcId);w.U64(v.contextId);w.U8(static_cast<std::uint8_t>(v.operation));w.U8(static_cast<std::uint8_t>(v.code));w.U64(v.inventoryRevision);w.U64(v.walletRevision);w.U64(v.balance.gold);w.U64(v.balance.points);w.U8(v.inventorySlot);Put(w,v.item); }
inline void Get(Reader& r,ServiceResult& v) { v.requestId=r.U64();v.npcId=r.U32();v.contextId=r.U64();v.operation=static_cast<Operation>(r.U8());v.code=static_cast<ResultCode>(r.U8());v.inventoryRevision=r.U64();v.walletRevision=r.U64();v.balance.gold=r.U64();v.balance.points=r.U64();v.inventorySlot=r.U8();Get(r,v.item); }

template<class T,std::size_t N> inline bool EncodeFixed(const T& value,Body<N>& out)
{
    if (!Valid(value)) return false;
    Body<N> candidate{};Writer w{candidate.data(),candidate.size()};w.U8(kVersion);Put(w,value);
    if (!w.Done()) return false;
    out=candidate;return true;
}
template<class T,std::size_t N> inline bool DecodeFixed(const void* data,std::size_t size,T& out)
{
    if (!data || size!=N) return false;
    Reader r{static_cast<const std::uint8_t*>(data),size};if(r.U8()!=kVersion)return false;
    T candidate{};Get(r,candidate);if(!r.Done()||!Valid(candidate))return false;
    out=candidate;return true;
}
} // namespace detail

#define MMO_TOWN_CODEC(Name,Size) \
inline bool Encode(const Name& value,Body<Size>& out) { return detail::EncodeFixed(value,out); } \
inline bool Decode(const void* data,std::size_t size,Name& out) { return detail::DecodeFixed<Name,Size>(data,size,out); }
MMO_TOWN_CODEC(Capabilities,kCapabilitiesSize)
MMO_TOWN_CODEC(Interact,kInteractSize)
MMO_TOWN_CODEC(CloseRequest,kCloseRequestSize)
MMO_TOWN_CODEC(Buy,kBuySize)
MMO_TOWN_CODEC(Sell,kSellSize)
MMO_TOWN_CODEC(NpcSpawn,kNpcSpawnSize)
MMO_TOWN_CODEC(NpcDespawn,kNpcDespawnSize)
MMO_TOWN_CODEC(DialogOpen,kDialogOpenSize)
MMO_TOWN_CODEC(DialogClose,kDialogCloseSize)
MMO_TOWN_CODEC(ServiceResult,kServiceResultSize)
MMO_TOWN_CODEC(Wallet,kWalletSize)
MMO_TOWN_CODEC(Equipment,kEquipmentSize)
#undef MMO_TOWN_CODEC

inline bool Encode(const ShopList& value,std::vector<std::uint8_t>& out)
{
    if(!Valid(value))return false;
    std::vector<std::uint8_t> candidate(kShopListHeaderSize+value.offers.size()*kOfferSize);
    detail::Writer w{candidate.data(),candidate.size()};w.U8(kVersion);w.U32(value.npcId);w.U64(value.contextId);w.U64(value.revision);w.U8(static_cast<std::uint8_t>(value.offers.size()));
    for(const auto& offer:value.offers)detail::Put(w,offer);
    if(!w.Done())return false;
    out=std::move(candidate);return true;
}
inline bool Decode(const void* data,std::size_t size,ShopList& out)
{
    if(!data||size<kShopListHeaderSize||size>kShopListHeaderSize+kMaxOffers*kOfferSize)return false;
    detail::Reader r{static_cast<const std::uint8_t*>(data),size};if(r.U8()!=kVersion)return false;
    ShopList candidate;candidate.npcId=r.U32();candidate.contextId=r.U64();candidate.revision=r.U64();const auto count=r.U8();
    if(count>kMaxOffers||size!=kShopListHeaderSize+std::size_t(count)*kOfferSize)return false;
    candidate.offers.resize(count);for(auto& offer:candidate.offers)detail::Get(r,offer);
    if(!r.Done()||!Valid(candidate))return false;
    out=std::move(candidate);return true;
}
} // namespace TownServicesWire
