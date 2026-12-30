// Keep Qt-style keyword expansion active throughout the translation unit.
#define Q_SLOTS_like
#define slots Q_SLOTS_like
#include "TownServicesWire.h"
#include "TownFeatureProfile.h"
#include "Protocol.h"
#include "Constants.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace {
using namespace TownServicesWire;
unsigned checks=0;
void Check(bool v,int line) { ++checks;if(!v){std::fprintf(stderr,"FAIL town wire line %d\n",line);std::exit(1);} }
#define CHECK(v) Check(bool(v),__LINE__)

Name Text(const char* value) { Name name{};CHECK(MakeName(value,name));return name; }
TownItemRules::ItemInstance Item(std::uint64_t id=7)
{ TownItemRules::ItemInstance v{};v.instanceUid=id;v.itemId=100;v.quantity=1;return v; }
Offer Goods(std::uint32_t id=100)
{
    Offer v;v.itemId=id;v.name=Text("Town sword");v.itemType=ItemType::Weapon;
    v.weaponClass=WeaponClass::OneHandSword;v.requiredLevel=1;v.classMask=9;
    v.quantityLimit=1;v.goldPrice=200;v.currencies=1;return v;
}
Equipment Gear()
{
    Equipment v;v.revision=5;
    for(std::size_t i=0;i<TownItemRules::kActiveSlots;++i)v.entries[i]=Item(100+i);
    return v;
}
ServiceResult GoodResult()
{
    ServiceResult v;v.requestId=0x0102030405060708ULL;v.npcId=3001;v.contextId=9;
    v.operation=Operation::Buy;v.code=ResultCode::Ok;v.inventoryRevision=7;v.walletRevision=8;
    v.balance={1000,17};v.inventorySlot=0;v.item=Item();return v;
}

template<class T,std::size_t N> void Round(const T& value)
{
    Body<N> bytes{};CHECK(Encode(value,bytes));CHECK(bytes[0]==1);
    T decoded{};CHECK(Decode(bytes.data(),bytes.size(),decoded));
    Body<N> encoded{};CHECK(Encode(decoded,encoded));CHECK(encoded==bytes);
    std::vector<std::uint8_t> unaligned(N+1,0xa5);std::copy(bytes.begin(),bytes.end(),unaligned.begin()+1);
    CHECK(Decode(unaligned.data()+1,N,decoded));CHECK(Encode(decoded,encoded));CHECK(encoded==bytes);
    for(std::size_t length=0;length<N;++length) {
        CHECK(!Decode(bytes.data(),length,decoded));CHECK(Encode(decoded,encoded));CHECK(encoded==bytes);
    }
    CHECK(!Decode(nullptr,N,decoded));CHECK(Encode(decoded,encoded));CHECK(encoded==bytes);
    unaligned.assign(bytes.begin(),bytes.end());unaligned.push_back(0);
    CHECK(!Decode(unaligned.data(),unaligned.size(),decoded));CHECK(Encode(decoded,encoded));CHECK(encoded==bytes);
    for(const std::uint8_t version:{std::uint8_t(0),std::uint8_t(2),std::uint8_t(255)}) {
        auto bad=bytes;bad[0]=version;CHECK(!Decode(bad.data(),N,decoded));
        CHECK(Encode(decoded,encoded));CHECK(encoded==bytes);
    }
    // Every accepted byte mutation must have one canonical encoding. Invalid
    // mutations must leave the prior decoded object intact.
    for(std::size_t i=0;i<N;++i) {
        auto bad=bytes;bad[i]^=0xff;decoded=value;
        if(Decode(bad.data(),N,decoded)) { CHECK(Encode(decoded,encoded));CHECK(encoded==bad); }
        else { CHECK(Encode(decoded,encoded));CHECK(encoded==bytes); }
    }
}

template<class T,std::size_t N> void Reject(const T& invalid,const T& valid)
{
    Body<N> bytes{};CHECK(Encode(valid,bytes));const auto original=bytes;
    CHECK(!Encode(invalid,bytes));CHECK(bytes==original);
}

void SizesAndGolden()
{
    #ifndef slots
    #error Town headers must preserve the caller Qt slots macro
    #endif
    static_assert(kNpcSpawnSize==64&&kNameBytes==33&&kOfferSize==66&&kSellSize==35);
    static_assert(kEquipmentSize==1+8+20*42&&kServiceResultSize==98);
    CHECK(MAX_EQUIP_SLOTS==6); // No legacy storage or packed protocol expansion.
    CHECK(sizeof(S2C_EquipUpdate)==41&&sizeof(S2C_PlayerEnter)==83);
    Capabilities cap{kKnownFeatures};CapabilitiesBody capBytes{};CHECK(Encode(cap,capBytes));
    const CapabilitiesBody capGolden{{1,31,0,0,0}};CHECK(capBytes==capGolden);
    Interact interact{0x0102030405060708ULL,0x3344};InteractBody bytes{};CHECK(Encode(interact,bytes));
    const InteractBody golden{{1,8,7,6,5,4,3,2,1,0x44,0x33,0,0}};CHECK(bytes==golden);
    NpcSpawn npc; npc.npcId=3001;npc.mapId=3;npc.x=440;npc.y=460;npc.facing=359;npc.radius=8;npc.services=Shop;npc.shopTableId=7;npc.name=Text("Armsmaster Kael");
    NpcSpawnBody n{};CHECK(Encode(npc,n));
    const std::array<std::uint8_t,25> prefix{{1,0xb9,0x0b,0,0,3,0,0,0,0,0,0xdc,0x43,0,0,0xe6,0x43,1,0,0,0,7,0,0,0}};
    CHECK(std::equal(prefix.begin(),prefix.end(),n.begin()));CHECK(n[25]=='A'&&n[57]==0&&n[58]==0x67&&n[59]==1&&n[60]==0&&n[61]==0&&n[62]==0&&n[63]==0x41);
    Wallet wallet{0x0102030405060708ULL,{0x11223344,0x55667788}};WalletBody w{};CHECK(Encode(wallet,w));
    CHECK(w[1]==8&&w[8]==1&&w[9]==0x44&&w[12]==0x11&&w[17]==0x88&&w[20]==0x55&&w[24]==0);
    Sell sell{1,2,3,4,5,6,TownItemRules::Currency::Points};SellBody sb{};CHECK(Encode(sell,sb));
    const SellBody sellGolden{{1,1,0,0,0,0,0,0,0,2,0,0,0,3,0,0,0,0,0,0,0,4,5,0,0,0,0,0,0,0,6,0,0,0,1}};CHECK(sb==sellGolden);
    auto result=GoodResult();ServiceResultBody r{};CHECK(Encode(result,r));
    CHECK(r[21]==1&&r[22]==0&&r[23]==7&&r[31]==8&&r[55]==0&&r[56]==7&&r[64]==100&&r[68]==1);
    Body<1> tooShort{{0xa5}};CHECK(!TownServicesWire::detail::EncodeFixed(wallet,tooShort));CHECK(tooShort[0]==0xa5);
    Wallet untouched=wallet;const Body<1> shortInput{{1}};CHECK((!TownServicesWire::detail::DecodeFixed<Wallet,1>(shortInput.data(),shortInput.size(),untouched)));CHECK(untouched.revision==wallet.revision&&untouched.balance.gold==wallet.balance.gold);
    Round<Capabilities,kCapabilitiesSize>(cap);Round<Interact,kInteractSize>(interact);
    Round<CloseRequest,kCloseRequestSize>({1,3001,9});
    Round<Buy,kBuySize>({1,3001,9,100,1,TownItemRules::Currency::Points});
    Round<Sell,kSellSize>({1,3001,9,49,7,1,TownItemRules::Currency::Points});
    Round<NpcSpawn,kNpcSpawnSize>(npc);Round<NpcDespawn,kNpcDespawnSize>({3001});
    Round<DialogOpen,kDialogOpenSize>({1,3001,9,Shop,7});
    Round<DialogClose,kDialogCloseSize>({3001,9,CloseReason::WorldChanged});
    Round<Wallet,kWalletSize>(wallet);Round<Equipment,kEquipmentSize>(Gear());
    Round<ServiceResult,kServiceResultSize>(result);
    result.code=ResultCode::InsufficientGold;result.inventoryRevision=result.walletRevision=0;result.balance={};result.inventorySlot=255;result.item={};
    Round<ServiceResult,kServiceResultSize>(result);
}

void BoundsAndEnums()
{
    for(std::uint32_t mask=0;mask<128;++mask) {
        CHECK(Valid(Capabilities{mask})==(mask>0&&mask<=31));
        CHECK(ValidServiceMask(mask)==(mask>0&&mask<=63));
    }
    for(std::uint32_t bit=0;bit<64;++bit)
        CHECK(HasFeature({31},bit)==(bit==1||bit==2||bit==4||bit==8||bit==16));
    CHECK(!HasFeature({32},1));
    for(std::uint32_t kind=0;kind<256;++kind) {
        const auto expected=kind>=1&&kind<=4?Shop:kind==5?Enhance:kind==6?Socket:kind==7?Mount:kind==8?Teleport:kind==9?Warehouse:0;
        CHECK(ServicesFromNpcKind(kind)==expected);
    }
    CHECK(ServicesFromNpcKind((std::numeric_limits<std::uint32_t>::max)())==0);
    Name name=Text("Before");const auto prior=name;
    CHECK(!MakeName("",name)&&name==prior);CHECK(!MakeName(std::string_view("bad\0name",8),name)&&name==prior);
    CHECK(!MakeName("\xc3\xa9",name)&&name==prior);CHECK(!MakeName("newline\n",name)&&name==prior);
    CHECK(MakeName("12345678901234567890123456789012",name));CHECK(ValidName(name)&&name[32]==0);
    CHECK(!MakeName("123456789012345678901234567890123",name));
    auto badName=name;badName[32]='x';CHECK(!ValidName(badName));badName=Text("A");badName[2]='B';CHECK(!ValidName(badName));
    NpcSpawn npc{1,3,0,65535.5f,Shop,1,Text("NPC")};CHECK(Valid(npc));
    for(float coordinate:{-1.0f,-0.0f,65536.0f,(std::numeric_limits<float>::infinity)(),-(std::numeric_limits<float>::infinity)(),(std::numeric_limits<float>::quiet_NaN)()}) {
        auto bad=npc;bad.x=coordinate;Reject<NpcSpawn,kNpcSpawnSize>(bad,npc);bad=npc;bad.y=coordinate;Reject<NpcSpawn,kNpcSpawnSize>(bad,npc);
    }
    for(const auto facing:{std::uint16_t(0),std::uint16_t(359),std::uint16_t(360),std::uint16_t(65535)}) {auto v=npc;v.facing=facing;CHECK(Valid(v)==(facing<=359));}
    for(const float radius:{0.0f,0.99f,1.0f,3.5f,8.0f,8.01f,(std::numeric_limits<float>::quiet_NaN)()}) {auto v=npc;v.radius=radius;CHECK(Valid(v)==(std::isfinite(radius)&&radius>=1&&radius<=8));}
    for(const auto id:{std::uint32_t(0),std::uint32_t(1),std::uint32_t(65535),std::uint32_t(65536),(std::numeric_limits<std::uint32_t>::max)()}) {auto v=npc;v.npcId=id;CHECK(Valid(v)==(id>=1&&id<=65535));v=npc;v.mapId=id;CHECK(Valid(v)==(id>=1&&id<=65535));}
    CHECK(!ValidTable(Shop,0)&&!ValidTable(Enhance,1)&&ValidTable(Enhance,0));
    CHECK(!Valid(Interact{0,1})&&!Valid(Interact{1,0}));CHECK(!Valid(CloseRequest{1,1,0}));
    Buy buy{1,1,1,1,1,TownItemRules::Currency::Gold};
    auto b=buy;b.quantity=0;Reject<Buy,kBuySize>(b,buy);b=buy;b.quantity=kMaxQuantity+1;Reject<Buy,kBuySize>(b,buy);
    b=buy;b.currency=static_cast<TownItemRules::Currency>(2);Reject<Buy,kBuySize>(b,buy);
    CHECK(Valid(Buy{1,1,1,1,kMaxQuantity,TownItemRules::Currency::Points}));
    CHECK(!Valid(Sell{1,1,1,50,1,1})&&!Valid(Sell{1,1,1,0,0,1}));
    for(unsigned value=0;value<256;++value) {
        Sell sell{1,1,1,0,1,1,static_cast<TownItemRules::Currency>(value)};CHECK(Valid(sell)==(value<=1));
        if(value>1)Reject<Sell,kSellSize>(sell,Sell{1,1,1,0,1,1});
        CHECK(Valid(DialogClose{1,1,static_cast<CloseReason>(value)})==(value>=1&&value<=7));
        auto result=GoodResult();result.operation=static_cast<Operation>(value);CHECK(Valid(result)==(value==1||value==2));
        result=GoodResult();result.code=static_cast<ResultCode>(value);CHECK(Valid(result)==(value==0));
        result=GoodResult();result.code=static_cast<ResultCode>(value);result.inventoryRevision=result.walletRevision=0;result.balance={};result.inventorySlot=255;result.item={};
        CHECK(Valid(result)==(value>=1&&value<=12));
    }
    Wallet wallet{1,{TownItemRules::kMaxBalance,TownItemRules::kMaxBalance}};CHECK(Valid(wallet));
    auto invalid=wallet;invalid.balance.gold++;Reject<Wallet,kWalletSize>(invalid,wallet);invalid=wallet;invalid.balance.points++;Reject<Wallet,kWalletSize>(invalid,wallet);
    invalid=wallet;invalid.revision=0;Reject<Wallet,kWalletSize>(invalid,wallet);
    auto gear=Gear(),bad=gear;bad.entries[17]=Item(99);Reject<Equipment,kEquipmentSize>(bad,gear);
    bad=gear;bad.entries[1].instanceUid=bad.entries[0].instanceUid;Reject<Equipment,kEquipmentSize>(bad,gear);
    bad=gear;bad.entries[0].quantity=2;Reject<Equipment,kEquipmentSize>(bad,gear);
    bad=gear;bad.entries[0].socketCount=1;bad.entries[0].gems[1]=1;Reject<Equipment,kEquipmentSize>(bad,gear);
    auto result=GoodResult(),badResult=result;badResult.item={};Reject<ServiceResult,kServiceResultSize>(badResult,result);
    result.operation=Operation::Sell;result.item={};CHECK(Valid(result));
}

void Shops()
{
    ShopList list{3001,7,9,{Goods()}};std::vector<std::uint8_t> body;CHECK(Encode(list,body));CHECK(body.size()==88&&body[21]==1&&body[22]==100&&body[87]==1);
    ShopList decoded;CHECK(Decode(body.data(),body.size(),decoded));CHECK(decoded.offers.size()==1&&decoded.offers[0].goldPrice==200);
    const auto canonical=body;
    for(std::size_t length=0;length<body.size();++length) {
        CHECK(!Decode(body.data(),length,decoded));std::vector<std::uint8_t> current;CHECK(Encode(decoded,current)&&current==canonical);
    }
    for(std::size_t index=0;index<body.size();++index) {
        auto mutated=body;mutated[index]^=0xff;decoded=list;
        if(Decode(mutated.data(),mutated.size(),decoded)) { std::vector<std::uint8_t> current;CHECK(Encode(decoded,current)&&current==mutated); }
        else { std::vector<std::uint8_t> current;CHECK(Encode(decoded,current)&&current==canonical); }
    }
    auto extra=body;extra.push_back(0);CHECK(!Decode(extra.data(),extra.size(),decoded));
    std::vector<std::uint8_t> unaligned(body.size()+1);std::copy(body.begin(),body.end(),unaligned.begin()+1);CHECK(Decode(unaligned.data()+1,body.size(),decoded));
    list.offers.clear();CHECK(Encode(list,body)&&body.size()==22&&body[21]==0);CHECK(Decode(body.data(),body.size(),decoded)&&decoded.offers.empty());
    for(std::uint32_t i=0;i<64;++i)list.offers.push_back(Goods(100+i));
    CHECK(Encode(list,body)&&body.size()==4246);CHECK(Decode(body.data(),body.size(),decoded)&&decoded.offers.size()==64);
    const auto maxBody=body;list.offers.push_back(Goods(999));CHECK(!Encode(list,body)&&body==maxBody);
    auto malformed=maxBody;malformed[21]=65;CHECK(!Decode(malformed.data(),malformed.size(),decoded));
    list.offers.pop_back();list.offers[1].itemId=list.offers[0].itemId;CHECK(!Encode(list,body)&&body==maxBody);
    auto offer=Goods();offer.classMask=16;CHECK(!Valid(offer));offer=Goods();offer.weaponClass=WeaponClass::SingleGun;offer.classMask=16;CHECK(Valid(offer));
    offer=Goods();offer.itemType=ItemType::Potion;offer.weaponClass=WeaponClass::None;offer.classMask=0;CHECK(Valid(offer));
    offer=Goods();offer.requiredLevel=0;CHECK(!Valid(offer));offer.requiredLevel=1001;CHECK(!Valid(offer));
    offer=Goods();offer.goldPrice=TownItemRules::kMaxBalance+1;CHECK(!Valid(offer));
    offer=Goods();offer.pointPrice=TownItemRules::kMaxBalance+1;CHECK(!Valid(offer));
    offer=Goods();offer.weaponClass=static_cast<WeaponClass>(14);CHECK(!Valid(offer));
    offer=Goods();offer.itemType=static_cast<ItemType>(21);CHECK(!Valid(offer));
    for(unsigned mask=0;mask<256;++mask) {
        offer=Goods();offer.goldPrice=offer.pointPrice=0;offer.currencies=static_cast<std::uint8_t>(mask);
        CHECK(Valid(offer)==(mask>=1&&mask<=3));
    }
    offer=Goods();offer.currencies=2;CHECK(!Valid(offer));offer.goldPrice=0;offer.pointPrice=200;CHECK(Valid(offer));
    offer.currencies=1;CHECK(!Valid(offer));offer.currencies=3;CHECK(Valid(offer));
    offer.goldPrice=offer.pointPrice=0;CHECK(Valid(offer));
    list={3001,7,9,{Goods()}};CHECK(Encode(list,body));
    for(const std::uint8_t mask:{std::uint8_t(0),std::uint8_t(2),std::uint8_t(4),std::uint8_t(255)}) {
        auto bad=body;bad.back()=mask;CHECK(!Decode(bad.data(),bad.size(),decoded));
    }
}

void Profiles()
{
    using namespace TownFeatureProfile;
    struct FrameCase { std::uint16_t first; std::size_t second; };
    for(const auto profile:{Profile::Disabled,Profile::DevelopmentTownV1,static_cast<Profile>(2)})
        for(std::uint32_t build=0;build<=7;++build) {
            const bool local=profile==Profile::DevelopmentTownV1&&build==5;
            CHECK(LocalEnabled(profile,build)==local);
            for(std::uint32_t accepted=0;accepted<=7;++accepted)for(std::uint32_t protocol=0;protocol<=2;++protocol)
                CHECK(SessionAccepted(profile,build,protocol,accepted)==(local&&protocol==1&&accepted==5));
            const std::array<FrameCase,5> clients{{{80,5},{81,13},{82,21},{83,30},{84,35}}};
            for(const auto& entry:clients) {
                CHECK(AllowsClientFrame(profile,build,entry.first,entry.second)==local);
                CHECK(!AllowsClientFrame(profile,build,entry.first,entry.second-1));CHECK(!AllowsClientFrame(profile,build,entry.first,entry.second+1));
            }
            for(std::uint16_t opcode=85;opcode<=95;++opcode)CHECK(!AllowsClientFrame(profile,build,opcode,5));
            const std::array<FrameCase,7> servers{{{1100,64},{1101,5},{1102,29},{1103,14},{1105,98},{1106,25},{1107,849}}};
            for(const auto& entry:servers) {
                CHECK(AllowsServerFrame(profile,build,entry.first,entry.second)==local);
                CHECK(!AllowsServerFrame(profile,build,entry.first,entry.second-1));CHECK(!AllowsServerFrame(profile,build,entry.first,entry.second+1));
            }
            for(std::size_t count=0;count<=65;++count)CHECK(AllowsServerFrame(profile,build,1104,22+count*66)==(local&&count<=64));
            CHECK(!AllowsServerFrame(profile,build,1104,23));
            for(std::uint16_t opcode=1108;opcode<=1114;++opcode)CHECK(!AllowsServerFrame(profile,build,opcode,5));
            CHECK(!AllowsClientFrame(profile,build,55,5)&&!AllowsClientFrame(profile,build,56,24)&&!AllowsClientFrame(profile,build,59,12));
            CHECK(!AllowsServerFrame(profile,build,1060,12)&&!AllowsServerFrame(profile,build,1064,32));
        }
    CHECK(!LocalEnabled(Profile::DevelopmentTownV1,(std::numeric_limits<std::uint32_t>::max)()));
}
} // namespace
int main()
{
    SizesAndGolden();BoundsAndEnums();Shops();Profiles();
    std::printf("PASS town_services_wire_tests: %u checks\n",checks);return 0;
}
