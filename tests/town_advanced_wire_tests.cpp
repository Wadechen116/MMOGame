// Keep the Qt keyword macros enabled while importing every new header.
#define slots Q_SLOTS_like
#define signals Q_SIGNALS_like
#define emit Q_EMIT_like
#define Q_SLOTS_like
#define Q_SIGNALS_like
#define Q_EMIT_like
#include "TownAdvancedWire.h"
#include "TownAdvancedProfile.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>
namespace w=TownAdvancedWire;namespace p=TownAdvancedProfile;namespace ce=CompanionEffects;
static unsigned long long checks=0;
#define CHECK(x) do{++checks;if(!(x)){std::fprintf(stderr,"FAIL advanced wire line %d: %s\n",__LINE__,#x);std::exit(1);}}while(false)
static w::Name Name(const char* s){w::Name n{};CHECK(TownServicesWire::MakeName(s,n));return n;}
static w::NpcSpawnV2 Npc(){w::NpcSpawnV2 n;n.npcId=1011;n.mapId=3;n.x=50;n.y=44;n.services=w::Goddess;n.name=Name("Blessing Goddess Aurelia");n.facing=90;return n;}
static ce::OwnedCompanion Owned(std::uint64_t uid=0xf100000000000001ULL,std::uint32_t id=70001){return{uid,id,ce::CompanionKind::Pet,ce::Tenure::Permanent,0};}
static w::PetRoster Roster(){return{0xf200000000000001ULL,123456,0xf100000000000001ULL,{Owned()}};}
static w::CatalogEntry Entry(std::uint32_t id=70001)
{
 w::CatalogEntry e;e.catalogId=id;e.name=Name("Ember Fox");e.price7=10;e.price30=20;e.pricePermanent=30;
 e.effects={{ce::EffectKind::AutoLoot,3000,0,0},{ce::EffectKind::MagicProc,0,100,17}};return e;
}
static w::PetCatalog Catalog(){return{1012,0xf300000000000001ULL,5,{Entry()}};}

template<class T,std::size_t N>void Fixed(const T& v,const w::Body<N>& golden={})
{
 w::Body<N> bytes{};CHECK(w::Encode(v,bytes));CHECK(bytes[0]==2);
 if(golden[0])CHECK(bytes==golden);
 T out{};CHECK(w::Decode(bytes.data(),bytes.size(),out));w::Body<N> encoded{};CHECK(w::Encode(out,encoded));CHECK(encoded==bytes);
 std::vector<std::uint8_t> shifted(N+2,0);std::copy(bytes.begin(),bytes.end(),shifted.begin()+1);CHECK(w::Decode(shifted.data()+1,N,out));
 for(std::size_t n=0;n<N;++n){CHECK(!w::Decode(bytes.data(),n,out));CHECK(w::Encode(out,encoded));CHECK(encoded==bytes);}
 CHECK(!w::Decode(nullptr,N,out));CHECK(!w::Decode(bytes.data(),N+1,out));
 auto wrong=bytes;wrong[0]=1;CHECK(!w::Decode(wrong.data(),N,out));wrong[0]=3;CHECK(!w::Decode(wrong.data(),N,out));
 CHECK(w::Encode(out,encoded));CHECK(encoded==bytes);
}
template<class T,std::size_t N>void Reject(const T& bad,const T& good)
{
 w::Body<N> out{};CHECK(w::Encode(good,out));const auto before=out;CHECK(!w::Encode(bad,out));CHECK(out==before);
}
template<class T>void Variable(const T& good)
{
 std::vector<std::uint8_t> bytes;CHECK(w::Encode(good,bytes));const auto original=bytes;T out{};CHECK(w::Decode(bytes.data(),bytes.size(),out));
 std::vector<std::uint8_t> encoded;CHECK(w::Encode(out,encoded));CHECK(encoded==bytes);
 std::vector<std::uint8_t> shifted(bytes.size()+1);std::copy(bytes.begin(),bytes.end(),shifted.begin()+1);CHECK(w::Decode(shifted.data()+1,bytes.size(),out));
 for(std::size_t n=0;n<bytes.size();++n){CHECK(!w::Decode(bytes.data(),n,out));CHECK(w::Encode(out,encoded));CHECK(encoded==bytes);}
 CHECK(!w::Decode(nullptr,bytes.size(),out));bytes.push_back(0);CHECK(!w::Decode(bytes.data(),bytes.size(),out));
 bytes.pop_back();bytes[0]=1;CHECK(!w::Decode(bytes.data(),bytes.size(),out));CHECK(w::Encode(out,encoded));CHECK(encoded==original);
}
template<class T>void RejectVariable(const T& bad,const T& good)
{
 std::vector<std::uint8_t> bytes;CHECK(w::Encode(good,bytes));const auto before=bytes;CHECK(!w::Encode(bad,bytes));CHECK(bytes==before);
}
void RoundTripsAndGolden()
{
 const w::GoddessRestore request{0x0102030405060708ULL,0x1122,0x1112131415161718ULL};
 const w::GoddessRestoreBody golden{{2,8,7,6,5,4,3,2,1,0x22,0x11,0,0,0x18,0x17,0x16,0x15,0x14,0x13,0x12,0x11}};
 Fixed<w::GoddessRestore,w::kGoddessRestoreSize>(request,golden);
 Fixed<w::GoddessResult,w::kGoddessResultSize>({request.requestId,1011,request.contextId,w::GoddessCode::Ok,7,30000});
 const w::PetBuy buy{request.requestId,1012,request.contextId,70001,ce::Tenure::SevenDays,TownItemRules::Currency::Points};
 Fixed<w::PetBuy,w::kPetBuySize>(buy);w::PetBuyBody bb{};CHECK(w::Encode(buy,bb));CHECK(bb[25]==7&&bb[26]==1);
 Fixed<w::PetSummon,w::kPetSummonSize>({request.requestId,99,0xffffffffffffffffULL});
 Fixed<w::PetDismiss,w::kPetDismissSize>({request.requestId,99,0xffffffffffffffffULL});
 Fixed<w::NpcSpawnV2,w::kNpcSpawnV2Size>(Npc());
 Fixed<w::DialogOpenV2,w::kDialogOpenV2Size>({request.requestId,1011,9,w::Goddess,0});
 w::PetResult result{request.requestId,w::PetOperation::Buy,w::PetCode::Ok,1012,9,70001,0xffffffffffffffffULL,10,11,{TownItemRules::kMaxBalance,0x100000001ULL}};
 Fixed<w::PetResult,w::kPetResultSize>(result);
 result={1,w::PetOperation::Summon,w::PetCode::Ok,0,0,0,99,5,0,{}};Fixed<w::PetResult,w::kPetResultSize>(result);
 result.operation=w::PetOperation::Dismiss;Fixed<w::PetResult,w::kPetResultSize>(result);
 result.code=w::PetCode::NotOwned;result.rosterRevision=0;Fixed<w::PetResult,w::kPetResultSize>(result);
 auto roster=Roster();Variable(roster);std::vector<std::uint8_t> rb;CHECK(w::Encode(roster,rb));CHECK(rb.size()==47&&rb[25]==1&&rb[26]==1&&rb[33]==0xf1&&rb[38]==0);
 roster.pets.clear();roster.activeUid=0;Variable(roster);
 auto catalog=Catalog();Variable(catalog);std::vector<std::uint8_t> cb;CHECK(w::Encode(catalog,cb));CHECK(cb.size()==115&&cb[21]==1&&cb[84]==2&&cb[85]==9);
 catalog.entries.clear();Variable(catalog);
 auto old=TownServicesWire::NpcSpawn{};old.npcId=1011;old.mapId=3;old.x=50;old.y=44;old.services=TownServicesWire::Shop;old.shopTableId=1;old.name=Name("Merchant");
 TownServicesWire::NpcSpawnBody oldBytes{};CHECK(TownServicesWire::Encode(old,oldBytes));w::NpcSpawnV2 newer{};CHECK(!w::Decode(oldBytes.data(),oldBytes.size(),newer));
 w::NpcSpawnV2Body newBytes{};CHECK(w::Encode(Npc(),newBytes));CHECK(!TownServicesWire::Decode(newBytes.data(),newBytes.size(),old));
 CHECK(TownServicesWire::kKnownServices==63&&TownServicesWire::kVersion==1);
}
void RefusalAndEnums()
{
 const w::PetBuy good{1,1012,2,70001,ce::Tenure::Permanent,TownItemRules::Currency::Gold};
 for(unsigned raw=0;raw<256;++raw){auto v=good;v.tenure=static_cast<ce::Tenure>(raw);CHECK(w::Valid(v)==(raw==0||raw==7||raw==30));v=good;v.currency=static_cast<TownItemRules::Currency>(raw);CHECK(w::Valid(v)==(raw<2));}
 auto bad=good;bad.requestId=0;Reject<w::PetBuy,w::kPetBuySize>(bad,good);bad=good;bad.npcId=65536;Reject<w::PetBuy,w::kPetBuySize>(bad,good);bad=good;bad.contextId=0;Reject<w::PetBuy,w::kPetBuySize>(bad,good);bad=good;bad.catalogId=0;Reject<w::PetBuy,w::kPetBuySize>(bad,good);
 auto npc=Npc();const auto valid=npc;
 for(std::uint32_t mask=0;mask<1024;++mask){npc=valid;npc.services=mask;npc.shopTableId=(mask&1)?1:0;CHECK(w::Valid(npc)==(mask>0&&mask<=255));CHECK(TownServicesWire::ValidServiceMask(mask)==(mask>0&&mask<=63));}
 for(unsigned kind=0;kind<256;++kind)CHECK(w::ServicesFromNpcKind(kind)==(kind==10?64u:kind==11?128u:TownServicesWire::ServicesFromNpcKind(kind)));
 for(float value:{-0.0f,-1.0f,65536.0f,(std::numeric_limits<float>::infinity)(),(std::numeric_limits<float>::quiet_NaN)()}){npc=valid;npc.x=value;Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);}
 npc=valid;npc.radius=0.99f;Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);npc=valid;npc.radius=8.01f;Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);
 npc=valid;npc.facing=360;Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);npc=valid;npc.name[32]='X';Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);
 npc=valid;npc.name[0]='\n';Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);npc=valid;npc.shopTableId=1;Reject<w::NpcSpawnV2,w::kNpcSpawnV2Size>(npc,valid);
 w::GoddessResult g{1,1011,2,w::GoddessCode::Ok,0,0};
 for(unsigned raw=0;raw<256;++raw){g.code=static_cast<w::GoddessCode>(raw);CHECK(w::Valid(g)==(raw<=14));}
 g.code=w::GoddessCode::Ok;g.clearedAilments=128;CHECK(w::Valid(g));g.clearedAilments=256;CHECK(!w::Valid(g));g.clearedAilments=1;g.code=w::GoddessCode::Dead;CHECK(!w::Valid(g));g.clearedAilments=0;g.retryAfterMs=1;CHECK(!w::Valid(g));g.code=w::GoddessCode::OnCooldown;CHECK(w::Valid(g));g.code=w::GoddessCode::InCombat;CHECK(w::Valid(g));
 w::PetResult result{1,w::PetOperation::Buy,w::PetCode::Ok,1012,2,70001,1,1,1,{1,2}};
 for(unsigned raw=0;raw<256;++raw){auto v=result;v.operation=static_cast<w::PetOperation>(raw);CHECK(w::Valid(v)==(raw==1));v=result;v.code=static_cast<w::PetCode>(raw);CHECK(w::Valid(v)==(raw==0));v.instanceUid=v.rosterRevision=v.walletRevision=0;v.balance={};CHECK(w::Valid(v)==(raw>=1&&raw<=20));}
 auto invalid=result;invalid.balance.gold=TownItemRules::kMaxBalance+1;Reject<w::PetResult,w::kPetResultSize>(invalid,result);
 invalid=result;invalid.rosterRevision=0;Reject<w::PetResult,w::kPetResultSize>(invalid,result);invalid=result;invalid.walletRevision=0;Reject<w::PetResult,w::kPetResultSize>(invalid,result);
 invalid=result;invalid.instanceUid=0;Reject<w::PetResult,w::kPetResultSize>(invalid,result);
}
void RostersAndCatalogs()
{
 const auto good=Roster();auto r=good;r.pets.push_back(r.pets.front());RejectVariable(r,good);r=good;r.pets.push_back(Owned(2,good.pets[0].catalogId));RejectVariable(r,good);
 r=good;r.activeUid=99;RejectVariable(r,good);r=good;r.pets[0].tenure=ce::Tenure::SevenDays;r.pets[0].expiresAtMs=r.serverEpochMs;RejectVariable(r,good);r.pets[0].expiresAtMs=r.serverEpochMs+1;CHECK(w::Valid(r));
 r.pets[0].expiresAtMs=0;RejectVariable(r,good);r=good;r.serverEpochMs=ce::kMaximumEpochMs+1;RejectVariable(r,good);r=good;r.pets[0].kind=ce::CompanionKind::Mount;RejectVariable(r,good);
 r={1,0,0,{}};for(std::uint32_t i=1;i<=64;++i)r.pets.push_back(Owned(i,i));Variable(r);std::vector<std::uint8_t> duplicateBytes;CHECK(w::Encode(r,duplicateBytes));
 auto savedRoster=good;std::copy(duplicateBytes.begin()+26,duplicateBytes.begin()+34,duplicateBytes.begin()+47);
 CHECK(!w::Decode(duplicateBytes.data(),duplicateBytes.size(),savedRoster));
 std::vector<std::uint8_t> savedBytes,expectedBytes;CHECK(w::Encode(savedRoster,savedBytes));CHECK(w::Encode(good,expectedBytes));CHECK(savedBytes==expectedBytes);
 r.pets.push_back(Owned(65,65));RejectVariable(r,good);
 auto catalog=Catalog();const auto original=catalog;catalog.entries.push_back(catalog.entries.front());RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].price7=catalog.entries[0].price30=catalog.entries[0].pricePermanent=0;RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].price7=TownItemRules::kMaxBalance;CHECK(w::Valid(catalog));catalog.entries[0].price7++;RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].effects.push_back(catalog.entries[0].effects.front());RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].effects[0]={ce::EffectKind::Defense,1,0,0};RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].effects[1].skillId=0;RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].effects[1].chanceBasisPoints=10001;RejectVariable(catalog,original);
 catalog=original;catalog.entries[0].effects[0].value=ce::kMaximumValue+1;RejectVariable(catalog,original);
 catalog=original;const unsigned char invalidNameByte=0xff;std::memcpy(&catalog.entries[0].name[0],&invalidNameByte,1);RejectVariable(catalog,original);
 catalog.entries.clear();for(std::uint32_t i=1;i<=64;++i){auto e=Entry(i);e.effects.clear();for(unsigned effect=9;effect<=14;++effect)e.effects.push_back({static_cast<ce::EffectKind>(effect),effect==14?0u:1u,static_cast<std::uint16_t>(effect==14?1u:0u),effect==14?17u:0u});catalog.entries.push_back(e);}Variable(catalog);
 catalog.entries.push_back(Entry(65));RejectVariable(catalog,original);
 // Canonical byte mutations must reject without changing a previously decoded view.
 std::vector<std::uint8_t> bytes;CHECK(w::Encode(original,bytes));auto out=original;auto before=bytes;
 bytes[21]=65;CHECK(!w::Decode(bytes.data(),bytes.size(),out));CHECK(w::Encode(out,bytes));CHECK(bytes==before);
 bytes[84]=0;CHECK(!w::Decode(bytes.data(),bytes.size(),out));CHECK(w::Encode(out,bytes));CHECK(bytes==before);
 CHECK(w::Encode(good,bytes));auto outRoster=good;before=bytes;bytes[25]=65;CHECK(!w::Decode(bytes.data(),bytes.size(),outRoster));CHECK(w::Encode(outRoster,bytes));CHECK(bytes==before);
}
void Profiles()
{
 const auto enabled=p::Profile::DevelopmentTownV2;
 CHECK(p::LocalEnabled(enabled,6));CHECK(!p::LocalEnabled(p::Profile::Disabled,6));
 for(unsigned raw=0;raw<256;++raw)for(std::uint32_t build:{0u,1u,2u,3u,4u,5u,6u,7u,0xffffffffu}) {
  const auto profile=static_cast<p::Profile>(raw);CHECK(p::LocalEnabled(profile,build)==(raw==1&&build==6));
  CHECK(p::SessionAccepted(profile,build,1,6)==(raw==1&&build==6));CHECK(!p::SessionAccepted(profile,build,2,6));CHECK(!p::SessionAccepted(profile,build,1,5));
 }
 const std::array<std::pair<unsigned,std::size_t>,8> client{{{81,13},{82,21},{83,30},{84,35},{85,21},{86,27},{87,25},{88,25}}};
 for(unsigned op=0;op<65536;++op)for(std::size_t size:{0u,1u,13u,21u,25u,27u,30u,35u,64u,67u}) {
  const bool wanted=std::find(client.begin(),client.end(),std::make_pair(op,size))!=client.end();
  CHECK(p::AllowsClientFrame(enabled,6,static_cast<std::uint16_t>(op),size)==wanted);
  CHECK(!p::AllowsClientFrame(enabled,5,static_cast<std::uint16_t>(op),size));
 }
 for(unsigned op=0;op<65536;++op)for(std::size_t size:{0u,5u,14u,22u,25u,26u,29u,30u,64u,67u,98u,849u,1370u,19414u,1048577u}) {
  bool wanted=op>=1001&&op<=1048&&size<=1048576;
  switch(op) {
  case 1100:wanted=size==64;break;case 1101:wanted=size==5;break;
  case 1102:wanted=size==29;break;case 1103:wanted=size==14;break;
  case 1104:wanted=size>=22&&size<=4246&&(size-22)%66==0;break;
  case 1105:wanted=size==98;break;case 1106:wanted=size==25;break;case 1107:wanted=size==849;break;
  case 1108:wanted=size==30;break;case 1109:wanted=size>=26&&size<=1370&&(size-26)%21==0;break;
  case 1110:wanted=size>=22&&size<=19414;break;case 1111:wanted=size==64;break;
  case 1112:wanted=size==29;break;case 1113:wanted=size==67;break;default:break;
  }
  CHECK(p::AllowsServerFrame(enabled,6,static_cast<std::uint16_t>(op),size)==wanted);
  CHECK(!p::AllowsServerFrame(p::Profile::Disabled,6,static_cast<std::uint16_t>(op),size));
 }
 CHECK(p::AllowsServerFrame(enabled,6,1108,30));CHECK(!p::AllowsServerFrame(enabled,6,1108,31));
 CHECK(p::AllowsServerFrame(enabled,6,1109,26));CHECK(p::AllowsServerFrame(enabled,6,1109,1370));CHECK(!p::AllowsServerFrame(enabled,6,1109,27));
 CHECK(p::AllowsServerFrame(enabled,6,1110,w::kPetCatalogMaxSize));CHECK(!p::AllowsServerFrame(enabled,6,1110,w::kPetCatalogMaxSize+1));
 CHECK(p::AllowsServerFrame(enabled,6,1111,64));CHECK(p::AllowsServerFrame(enabled,6,1112,29));CHECK(p::AllowsServerFrame(enabled,6,1113,67));CHECK(!p::AllowsServerFrame(enabled,6,1114,1));
 for(unsigned op:{1049u,1050u,1051u,1052u,1053u,1060u})CHECK(!p::AllowsServerFrame(enabled,6,static_cast<std::uint16_t>(op),30));
 CHECK(!p::AllowsServerFrame(enabled,6,1001,1024u*1024u+1));
 CHECK(!TownFeatureProfile::AllowsClientFrame(TownFeatureProfile::Profile::DevelopmentTownV1,5,85,21));
 CHECK(!TownFeatureProfile::AllowsServerFrame(TownFeatureProfile::Profile::DevelopmentTownV1,5,1111,64));
}
int main()
{
#ifndef slots
#error Do not undefine Qt keywords in shared headers
#endif
 RoundTripsAndGolden();RefusalAndEnums();RostersAndCatalogs();Profiles();
 std::printf("PASS town_advanced_wire_tests: %llu checks\n",checks);
}
