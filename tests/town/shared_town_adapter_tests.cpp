#include "SharedTownAdapter.h"
#include <iostream>
#include <stdexcept>
#include <string>
namespace a = TownSharedAdapter;
namespace l = mmo::items;
namespace r = TownItemRules;
static unsigned checks = 0;
void Check(bool value, const char* text) { ++checks; if (!value) throw std::runtime_error(text); }
#define CHECK(x) Check((x), #x)
bool Same(const r::Equipment& x,const r::Equipment& y) {
    for (std::size_t i=0;i<x.size();++i) {
        const auto& p=x[i]; const auto& q=y[i];
        if (p.instanceUid!=q.instanceUid || p.itemId!=q.itemId || p.quantity!=q.quantity ||
            p.enhance!=q.enhance || p.socketCount!=q.socketCount || p.gems!=q.gems || p.expiresAt!=q.expiresAt) return false;
    } return true;
}
r::ItemInstance Instance(std::uint32_t id,std::uint64_t uid) { r::ItemInstance v{};v.itemId=id;v.instanceUid=uid;v.quantity=1;return v; }
void Mappings() {
    for (std::size_t i=0;i<17;++i) {
        CHECK(l::ToSharedSlotId(a::kOwnerSlots[i])==i);
        ::EquipSlotId shared=::EquipSlotId::Invalid; CHECK(a::TryMapSlot(a::kOwnerSlots[i],shared));CHECK(shared==a::kCanonicalSlots[i]);
        l::EquipSlotId back=l::EquipSlotId::Count; CHECK(l::FromSharedSlotId(static_cast<std::uint8_t>(i),back)); CHECK(back==a::kOwnerSlots[i]);
        CHECK(a::TryMapSlotBack(shared,back)); CHECK(back==a::kOwnerSlots[i]);
    }
    for (unsigned i=17;i<256;++i) {
        ::EquipSlotId shared=::EquipSlotId::Mount; CHECK(!a::TryMapSlot(static_cast<l::EquipSlotId>(i),shared));CHECK(shared==::EquipSlotId::Mount);
        l::EquipSlotId back=l::EquipSlotId::Mount; CHECK(!l::FromSharedSlotId(static_cast<std::uint8_t>(i),back));CHECK(back==l::EquipSlotId::Mount);
        CHECK(!a::TryMapSlotBack(static_cast<::EquipSlotId>(i),back));CHECK(back==l::EquipSlotId::Mount);
    }
    constexpr unsigned types[]={255,0,0,0,3,0,0,0,0,0,0,0,0,0,2,1,8,7,9,10,15,11,13,12,14,16,4,4,20};
    constexpr unsigned weapons[]={0,1,2,12,3,4,5,6,7,8,9,13,10,11,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
    for (unsigned i=0;i<256;++i) {
        const auto sub=static_cast<l::ItemSubtype>(i); ItemType type=ItemType::Gem;WeaponClass weapon=WeaponClass::Dagger;
        const bool known=i>0 && i<29;
        CHECK(a::TryMapSubtype(sub,type,weapon)==known);
        if (!known) {CHECK(type==ItemType::Gem);CHECK(weapon==WeaponClass::Dagger);continue;}
        CHECK(l::ToSharedItemType(sub)==types[i]);CHECK(l::ToSharedWeaponClass(sub)==weapons[i]);
        CHECK(static_cast<unsigned>(type)==types[i]);CHECK(static_cast<unsigned>(weapon)==weapons[i]);
        if (weapon!=WeaponClass::None) {CHECK(l::AllowedClasses(sub)==r::AllowedClassMask(weapon));CHECK(l::IsTwoHanded(sub)==(r::ExpectedHands(weapon)==2));}
        for (std::size_t j=0;j<17;++j) CHECK(l::CanEquip(sub,a::kOwnerSlots[j])==r::SlotMatchesType(a::kCanonicalSlots[j],type));
    }
    for (unsigned i=0;i<256;++i) {
        CharacterClass cls=CharacterClass::Sniper; auto cat=CharacterClassMetadata::AttackCategory::Unknown;
        CHECK(a::TryMapClass(static_cast<l::ClassId>(i),cls)==(i<5));
        CHECK(a::TryClassCategory(static_cast<l::ClassId>(i),cat)==(i<5));
        if (i<5) {CHECK(l::ToSharedClass(static_cast<l::ClassId>(i))==i);CHECK(static_cast<unsigned>(cls)==i);CHECK(cat==CharacterClassMetadata::Category(i));}
        else {CHECK(cls==CharacterClass::Sniper);CHECK(cat==CharacterClassMetadata::AttackCategory::Unknown);}
    }
    auto cat=CharacterClassMetadata::AttackCategory::Unknown;
    CHECK(a::TryMapCategory(l::AttackCategory::Melee,cat));CHECK(cat==CharacterClassMetadata::AttackCategory::Melee);
    CHECK(a::TryMapCategory(l::AttackCategory::Ranged,cat));CHECK(cat==CharacterClassMetadata::AttackCategory::Ranged);
    CHECK(!a::TryMapCategory(static_cast<l::AttackCategory>(255),cat));CHECK(cat==CharacterClassMetadata::AttackCategory::Ranged);
    CHECK(l::LegacySlotToNew(0)==0);CHECK(l::LegacySlotToNew(1)==3);CHECK(l::LegacySlotToNew(2)==2);CHECK(l::LegacySlotToNew(3)==1);CHECK(l::LegacySlotToNew(4)==-1);CHECK(l::LegacySlotToNew(5)==-1);
}
void Wallets() {
    for (unsigned i=0;i<256;++i) {
        auto shared=r::Currency::Points;auto local=l::Currency::Points;
        CHECK(a::TryMapCurrency(static_cast<l::Currency>(i),shared)==(i<2));
        CHECK(a::TryMapCurrencyBack(static_cast<r::Currency>(i),local)==(i<2));
        if(i<2){CHECK(static_cast<unsigned>(shared)==i);CHECK(static_cast<unsigned>(local)==i);}else{CHECK(shared==r::Currency::Points);CHECK(local==l::Currency::Points);}
    }
    for (const auto value: {std::uint64_t{0},std::uint64_t{1},std::uint64_t{UINT32_MAX},std::uint64_t{UINT32_MAX}+1,r::kMaxBalance}) {
        r::CurrencyBalance shared{};mmo::town::Wallet out{};
        CHECK(a::TryExportWallet({value,value},shared));CHECK(shared.gold==value&&shared.points==value);
        CHECK(a::TryImportWallet(shared,out));CHECK(out.gold==value&&out.points==value);
    }
    r::CurrencyBalance shared{3,4};mmo::town::Wallet current{5,6};
    CHECK(!a::TryExportWallet({r::kMaxBalance+1,0},shared));CHECK(shared.gold==3&&shared.points==4);
    CHECK(!a::TryImportWallet({0,r::kMaxBalance+1},current));CHECK(current.gold==5&&current.points==6);
    a::LegacyWallet32 legacy{7,8};CHECK(a::TryExportLegacyWallet32({UINT32_MAX,UINT32_MAX},shared));CHECK(shared.gold==UINT32_MAX&&shared.points==UINT32_MAX);
    CHECK(a::TryImportLegacyWallet32(shared,legacy));CHECK(legacy.gold==UINT32_MAX&&legacy.points==UINT32_MAX);
    legacy={7,8};CHECK(!a::TryImportLegacyWallet32({std::uint64_t{UINT32_MAX}+1,0},legacy));CHECK(legacy.gold==7&&legacy.points==8);
    CHECK(!a::TryImportLegacyWallet32({0,std::uint64_t{UINT32_MAX}+1},legacy));CHECK(legacy.gold==7&&legacy.points==8);
    CHECK(!a::TryImportLegacyWallet32({101,0},legacy,100));CHECK(legacy.gold==7&&legacy.points==8);
    std::uint32_t gold=9;CHECK(a::TryExportLegacyGold32(UINT32_MAX,shared));CHECK(shared.gold==UINT32_MAX&&shared.points==0);
    CHECK(a::TryImportLegacyGold32(shared,gold));CHECK(gold==UINT32_MAX);
    gold=9;CHECK(!a::TryImportLegacyGold32({1,1},gold));CHECK(gold==9);CHECK(!a::TryImportLegacyGold32({101,0},gold,100));CHECK(gold==9);
    CHECK(!a::TryImportLegacyGold32({std::uint64_t{UINT32_MAX}+1,0},gold));CHECK(gold==9);
}
l::EquipState Full() {
    using S=l::ItemSubtype;
    const S subtypes[]={S::OneHandSword,S::Shield,S::Helmet,S::ChestArmor,S::Gloves,S::LegArmor,S::Boots,S::Belt,S::Necklace,S::Earring,S::Earring,S::Bracelet,S::Bracelet,S::Ring,S::Ring,S::Wings,S::MountItem};
    l::EquipState result{};for(std::size_t i=0;i<17;++i)result[i]={static_cast<std::uint32_t>(100+i/2),subtypes[i]};return result;
}
void Equipment() {
    auto state=Full();const auto before=state;unsigned calls=0;
    const a::InstanceResolver resolver=[&](l::EquipSlotId slot,std::uint32_t id,r::ItemInstance& out){++calls;out=Instance(id,UINT64_MAX-static_cast<unsigned>(slot));return true;};
    r::Equipment out{};out[0]=Instance(999,999);const auto sentinel=out;
    CHECK(!a::TryExportEquipment(state,out));CHECK(Same(out,sentinel));CHECK(!a::TryExportEquipment(state,a::InstanceResolver{},out));CHECK(Same(out,sentinel));
    CHECK(a::TryExportEquipment(state,resolver,out));CHECK(calls==17);CHECK(r::ValidEquipment(out));
    for(std::size_t i=0;i<17;++i){CHECK(out[i].itemId==state[i].itemId);CHECK(out[i].instanceUid==UINT64_MAX-i);CHECK(state[i].itemId==before[i].itemId&&state[i].subtype==before[i].subtype);}
    for(std::size_t i=17;i<20;++i)CHECK(r::EmptyItemInstance(out[i]));
    l::EquipState empty{};calls=0;CHECK(a::TryExportEquipment(empty,resolver,out));CHECK(calls==0);CHECK(Same(out,r::Equipment{}));
    // Every malformed resolver result is rejected transactionally, including failures at the final slot.
    for(unsigned fault=0;fault<9;++fault) {
        out=sentinel;
        a::InstanceResolver bad=[&](l::EquipSlotId slot,std::uint32_t id,r::ItemInstance& item){
            item=Instance(id,1000+static_cast<unsigned>(slot));
            if(slot!=l::EquipSlotId::Mount)return true;
            switch(fault){case 0:return false;case 1:item.itemId++;break;case 2:item.instanceUid=0;break;case 3:item.quantity=2;break;case 4:item.enhance=13;break;case 5:item.socketCount=5;break;case 6:item.gems[0]=1;break;case 7:item.expiresAt=r::kMaxBalance+1;break;case 8:item.instanceUid=1000;break;}
            return true;
        };
        CHECK(!a::TryExportEquipment(state,bad,out));CHECK(Same(out,sentinel));
    }
    for(unsigned fault=0;fault<5;++fault) {
        auto invalid=state;out=sentinel;
        switch(fault){case 0:invalid[2].subtype=l::ItemSubtype::Ring;break;case 1:invalid[2].itemId=0;break;case 2:invalid[2].subtype=l::ItemSubtype::None;break;case 3:invalid[2].subtype=static_cast<l::ItemSubtype>(255);break;case 4:invalid[0].subtype=l::ItemSubtype::TwoHandAxe;break;}
        CHECK(!a::TryExportEquipment(invalid,resolver,out));CHECK(Same(out,sentinel));
        CHECK(invalid[1].itemId==state[1].itemId); // Export never auto-unequips the shield.
    }
    out=sentinel;bool caught=false;
    try {a::TryExportEquipment(state,[](l::EquipSlotId slot,std::uint32_t id,r::ItemInstance& item){if(slot==l::EquipSlotId::Mount)throw std::runtime_error("resolver");item=Instance(id,1000+static_cast<unsigned>(slot));return true;},out);}catch(const std::runtime_error&){caught=true;}
    CHECK(caught);CHECK(Same(out,sentinel));
    l::EquipState single{};single[0]={42,l::ItemSubtype::Dagger};
    CHECK(a::TryExportEquipment(single,[](l::EquipSlotId,std::uint32_t id,r::ItemInstance& item){item=Instance(id,id);return true;},out));CHECK(out[0].instanceUid==42); // An explicit authoritative resolver may return numerically equal IDs.
    auto changing=state;
    CHECK(a::TryExportEquipment(changing,[&](l::EquipSlotId slot,std::uint32_t id,r::ItemInstance& item){changing={};item=Instance(id,1000+static_cast<unsigned>(slot));return true;},out));CHECK(out[16].itemId==state[16].itemId);
}
int main(){try{Mappings();Wallets();Equipment();std::cout<<"PASS "<<checks<<" checks\n";return 0;}catch(const std::exception& e){std::cerr<<"FAIL after "<<checks<<" checks: "<<e.what()<<'\n';return 1;}}
