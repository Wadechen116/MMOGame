// Match the Qt keyword environment without undefining the caller's macros.
#define Q_SLOTS_like
#define slots Q_SLOTS_like
#define signals Q_SLOTS_like
#define emit Q_SLOTS_like
#include "CharacterCombatCatalog.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <iomanip>
#include <sstream>
#include <set>
#include <string>

namespace C = CharacterCombatCatalog;
namespace M = CharacterClassMetadata;
namespace {
unsigned long long checks = 0;
void Check(bool ok,int line) { ++checks;if(!ok){std::fprintf(stderr,"FAIL combat catalog line %d\n",line);std::exit(1);} }
#define CHECK(value) Check(bool(value),__LINE__)
bool Same(const C::SkillRecord& a,const C::SkillRecord& b)
{
    return a.classId==b.classId&&a.slot==b.slot&&a.id==b.id&&a.name==b.name&&a.type==b.type&&
        a.mpCost==b.mpCost&&a.cooldownMs==b.cooldownMs&&a.damagePercent==b.damagePercent&&
        a.rangeMilliTiles==b.rangeMilliTiles&&a.developmentProposal==b.developmentProposal;
}
bool Same(const C::Ranges& a,const C::Ranges& b)
{ return a.attackMilliTiles==b.attackMilliTiles&&a.castMilliTiles==b.castMilliTiles&&a.developmentProposal==b.developmentProposal; }
SkillType Type(const std::string& name)
{
    if(name=="Attack")return SkillType::Attack;
    if(name=="Heal")return SkillType::Heal;
    if(name=="Buff")return SkillType::Buff;
    if(name=="Debuff")return SkillType::Debuff;
    CHECK(name=="Ultimate");return SkillType::Ultimate;
}
void OwnerLegacySnapshot(const char* path)
{
    std::ifstream file(path,std::ios::binary);CHECK(file.good());
    const std::string text((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
    const std::array<const char*,4> names{{"warriorSkills","mageSkills","archerSkills","assassinSkills"}};
    unsigned count=0;
    for(std::uint32_t classId=0;classId<4;++classId){
        const auto begin=text.find(std::string("SkillData ")+names[classId]+"[] = {");CHECK(begin!=std::string::npos);
        const auto end=text.find("};",begin);CHECK(end!=std::string::npos);
        const auto block=text.substr(begin,end-begin);unsigned slot=0;
        std::istringstream lines(block);std::string line;
        while(std::getline(lines,line)){
            std::istringstream row(line);row>>std::ws;if(row.peek()!='{')continue;
            const auto delimiter=[&row](char expected){char value=0;return bool(row>>value)&&value==expected;};
            unsigned id=0,mp=0,cooldown=0,damage=0;float ownerRange=0;std::string name,type;
            CHECK(delimiter('{'));CHECK(bool(row>>id));CHECK(delimiter(','));
            CHECK(bool(row>>std::quoted(name)));CHECK(name.size()<32);CHECK(delimiter(','));
            CHECK(bool(std::getline(row,type,',')));
            const auto first=type.find_first_not_of(" \t"),last=type.find_last_not_of(" \t");
            CHECK(first!=std::string::npos);type=type.substr(first,last-first+1);
            constexpr const char* prefix="(uint8_t)SkillType::";CHECK(type.rfind(prefix,0)==0);type.erase(0,std::strlen(prefix));
            CHECK(bool(row>>mp));CHECK(delimiter(','));CHECK(bool(row>>cooldown));CHECK(delimiter(','));
            CHECK(bool(row>>damage));CHECK(delimiter(','));CHECK(bool(row>>ownerRange));
            if(row.peek()=='f'){row.get();}
            CHECK(delimiter('}'));CHECK(delimiter(','));row>>std::ws;CHECK(row.eof());
            CHECK(slot<4);C::SkillRecord value;CHECK(C::TryGetSkill(classId,slot,C::Policy::Legacy,value));
            CHECK(value.id==id);CHECK(std::string(value.name)==name);CHECK(value.type==Type(type));
            CHECK(value.mpCost==mp);CHECK(value.cooldownMs==cooldown);CHECK(value.damagePercent==damage);
            CHECK(value.rangeMilliTiles==static_cast<double>(ownerRange)*1000.0);
            CHECK(static_cast<float>(value.rangeMilliTiles)/1000.0f==ownerRange);
            CHECK(!value.developmentProposal);++slot;++count;
        }
        CHECK(slot==4);
    }
    CHECK(count==16);
}
void LookupsAndAdmission()
{
    CHECK(C::LegacySkillCount==16&&C::SkillCount==20);std::set<std::uint32_t> ids;
    for(std::uint32_t c=0;c<5;++c)for(std::uint32_t slot=0;slot<4;++slot){
        C::SkillRecord value;CHECK(C::TryGetSkill(c,slot,C::Policy::DevelopmentProposal,value));
        CHECK(C::ValidRecord(value));CHECK(ids.insert(value.id).second);CHECK(value.id==M::SkillId(c,slot));
        CHECK(std::string(value.name)==M::SkillName(c,slot));CHECK(value.developmentProposal==(c==4));
        C::SkillRecord byId;CHECK(C::TryGetSkillById(value.id,C::Policy::DevelopmentProposal,byId));CHECK(Same(value,byId));
        C::SkillRecord legacy=C::Records[0];const auto before=legacy;
        CHECK(C::TryGetSkill(c,slot,C::Policy::Legacy,legacy)==(c<4));
        if(c==4)CHECK(Same(legacy,before));else CHECK(Same(legacy,value));
    }
    for(std::uint32_t c=0;c<256;++c)for(std::uint32_t slot=0;slot<8;++slot){
        C::SkillRecord value=C::Records[2],before=value;
        const bool good=c<5&&slot<4;
        CHECK(C::TryGetSkill(c,slot,C::Policy::DevelopmentProposal,value)==good);
        if(!good)CHECK(Same(value,before));
    }
    for(std::uint32_t policy=0;policy<256;++policy){
        C::SkillRecord value=C::Records[1],before=value;const auto p=static_cast<C::Policy>(policy);
        CHECK(C::TryGetSkill(0,0,p,value)==(policy<2));if(policy>=2)CHECK(Same(value,before));
    }
    for(std::uint32_t id=0;id<512;++id){
        C::SkillRecord value=C::Records[0],before=value;
        CHECK(C::TryGetSkillById(id,C::Policy::Legacy,value)==(id>=1&&id<=16));
        if(!id||id>16)CHECK(Same(value,before));
        CHECK(C::TryGetSkillById(id,C::Policy::DevelopmentProposal,value)==(id>=1&&id<=20));
    }
    C::SkillRecord out=C::Records[2],before=out;
    CHECK(!C::TryGetSkill((std::numeric_limits<std::uint32_t>::max)(),0,C::Policy::DevelopmentProposal,out));CHECK(Same(out,before));
    CHECK(!C::TryGetSkillById((std::numeric_limits<std::uint32_t>::max)(),C::Policy::DevelopmentProposal,out));CHECK(Same(out,before));
}
void RecordValidation()
{
    for(const auto& original:C::Records){
        auto bad=original;bad.classId=5;CHECK(!C::ValidRecord(bad));
        bad=original;bad.slot=4;CHECK(!C::ValidRecord(bad));
        bad=original;bad.id=0;CHECK(!C::ValidRecord(bad));
        bad=original;bad.name=nullptr;CHECK(!C::ValidRecord(bad));
        bad=original;bad.name="Unknown";CHECK(!C::ValidRecord(bad));
        bad=original;bad.type=static_cast<SkillType>(-1);CHECK(!C::ValidRecord(bad));
        bad=original;bad.type=static_cast<SkillType>(5);CHECK(!C::ValidRecord(bad));
        bad=original;bad.cooldownMs=0;CHECK(!C::ValidRecord(bad));
        bad=original;bad.damagePercent=(std::numeric_limits<std::uint32_t>::max)();CHECK(!C::ValidRecord(bad));
        bad=original;bad.developmentProposal=!bad.developmentProposal;CHECK(!C::ValidRecord(bad));
        bad=original;
        if(bad.type==SkillType::Buff||bad.type==SkillType::Heal){bad.damagePercent=1;CHECK(!C::ValidRecord(bad));bad=original;bad.rangeMilliTiles=1;CHECK(!C::ValidRecord(bad));}
        else{bad.damagePercent=0;CHECK(!C::ValidRecord(bad));bad=original;bad.rangeMilliTiles=0;CHECK(!C::ValidRecord(bad));}
    }
    C::SkillRecord out;CHECK(C::TryGetSkill(4,0,C::Policy::DevelopmentProposal,out));
    CHECK(out.id==17&&out.mpCost==8&&out.cooldownMs==1200&&out.damagePercent==140&&out.rangeMilliTiles==7000);
    CHECK(C::TryGetSkill(4,3,C::Policy::DevelopmentProposal,out));
    CHECK(out.id==20&&out.mpCost==60&&out.cooldownMs==35000&&out.damagePercent==380&&out.rangeMilliTiles==10000);
    // Syntax-valid records still need the server's permission and proc policy.
    CHECK(C::Records[14].id==15&&C::Records[14].type==SkillType::Debuff);
    CHECK(C::Records[2].id==3&&C::Records[2].type==SkillType::Buff);
}
void RangesAndConversion()
{
    const std::array<C::Ranges,5> expected{{{2000,5000,false},{5000,6000,true},{6000,6000,true},{2000,5000,false},{7000,7000,true}}};
    CHECK(ATTACK_RANGE==2.0f&&SKILL_CAST_RANGE==5.0f);
    for(std::uint32_t c=0;c<256;++c)for(std::uint32_t p=0;p<256;++p){
        C::Ranges out{999,888,true},before=out;const bool good=c<5&&p<2;
        CHECK(C::TryGetRanges(c,static_cast<C::Policy>(p),out)==good);
        if(!good)CHECK(Same(out,before));
        else if(p==0)CHECK(Same(out,{2000,5000,false}));else CHECK(Same(out,expected[c]));
    }
    std::uint32_t value=42;CHECK(!C::detail::ExactMilliTiles((std::numeric_limits<float>::quiet_NaN)(),value));CHECK(value==42);
    CHECK(!C::detail::ExactMilliTiles((std::numeric_limits<float>::infinity)(),value));CHECK(value==42);
    CHECK(!C::detail::ExactMilliTiles(-1,value));CHECK(value==42);CHECK(!C::detail::ExactMilliTiles(0,value));CHECK(value==42);
    CHECK(!C::detail::ExactMilliTiles(0.0001f,value));CHECK(value==42);
    CHECK(!C::detail::ExactMilliTiles((std::numeric_limits<float>::max)(),value));CHECK(value==42);
    CHECK(C::detail::ExactMilliTiles(2.5f,value));CHECK(value==2500);
    value=42;CHECK(!C::detail::Ratio(1,1,0,value));CHECK(value==42);CHECK(!C::detail::Ratio(1,1,2,value));CHECK(value==42);
    CHECK(!C::detail::Ratio((std::numeric_limits<std::uint32_t>::max)(),2,1,value));CHECK(value==42);
    CHECK(C::detail::Ratio(5000,7,5,value));CHECK(value==7000);
    CHECK(C::detail::Ratio(value,2,1,value));CHECK(value==14000);
}
}
int main(int argc,char** argv)
{
    CHECK(argc==2);OwnerLegacySnapshot(argv[1]);LookupsAndAdmission();RecordValidation();RangesAndConversion();
#ifndef slots
#error Qt keyword macro was unexpectedly removed
#endif
    std::printf("PASS character combat catalog: %llu checks; 16 owner rows pinned\n",checks);
}
