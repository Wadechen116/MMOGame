#include "CollisionRules.h"
#include "MapFormat.h"
#include "MapDigestOpenSsl.h"
#include <openssl/evp.h>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <type_traits>
using namespace TerrainCollision;
int checks=0,failures=0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %d %s\n",__LINE__,#x); } } while(0)
std::vector<uint8_t> Cells(uint32_t w,uint32_t h) {
    std::vector<uint8_t> cells(size_t(w)*h,1);
    for(uint32_t y=0;y<h;++y) for(uint32_t x=0;x<w;++x)
        if(!x||!y||x+1==w||y+1==h) cells[size_t(y)*w+x]=0x76;
    return cells;
}
CollisionView View(uint32_t w,uint32_t h,std::vector<uint8_t> cells,uint32_t revision=1) {
    return {CollisionGrid::Create(1,revision,w,h,std::move(cells))};
}
// Independent floating reference checks the open expanded rectangle interior.
bool ReferenceClear(const CollisionGrid& g,Point a,Point b,uint8_t mask=kPlayer) {
    for(int64_t y=-1;y<=int64_t(g.Height());++y) for(int64_t x=-1;x<=int64_t(g.Width());++x) {
        if(!g.Blocked(x,y,mask)) continue;
        const double lo[2]={double(x*64-20),double(y*64-20)};
        const double hi[2]={double((x+1)*64+20),double((y+1)*64+20)};
        const double o[2]={double(a.x),double(a.y)},d[2]={double(b.x-a.x),double(b.y-a.y)};
        double enter=0,exit=1;bool possible=true;
        for(unsigned axis=0;axis<2;++axis) {
            if(d[axis]==0) {if(o[axis]<=lo[axis]||o[axis]>=hi[axis]) possible=false;}
            else {double t0=(lo[axis]-o[axis])/d[axis],t1=(hi[axis]-o[axis])/d[axis];
                if(t1<t0)std::swap(t0,t1);
                enter=std::max(enter,t0);exit=std::min(exit,t1);}
        }
        if(possible&&enter<exit-1e-12&&exit>0&&enter<1) return false;
    }
    return true;
}
void Golden() {
    auto cells=Cells(16,16);for(uint32_t y=1;y<15;++y)cells[size_t(y)*16+8]=0x76;
    const auto v=View(16,16,cells);
    const Point start{4*64,4*64};
    static_assert(!std::is_aggregate<MovePlan>::value,"plans cannot be forged by aggregation");
    static_assert(!std::is_aggregate<SweepResult>::value,"results cannot be forged by aggregation");
    auto plan=PlanMove(start,{12*64,4*64},480);auto result=SweepAabb(v,plan);
    CHECK(result.GetStatus()==Status::Accepted&&result.Hit()&&result.Position().x==8*64-21&&result.Position().y==start.y);
    CHECK(result.PathUnits()==uint64_t(result.Position().x-start.x));
    CHECK(CanStand(v,result.Position()));
    uint64_t credit=plan.Credit();Point pos=start;
    CHECK(CommitMove(v,credit,pos,plan,result)==Status::Accepted);
    CHECK(pos==result.Position()&&credit+result.PathUnits()==plan.Credit());
    const auto differentPlan=PlanMove(start,{5*64,5*64},plan.Credit());
    Point mixedPoint=start;uint64_t mixedCredit=plan.Credit();
    CHECK(CommitMove(v,mixedCredit,mixedPoint,differentPlan,result)==Status::StalePlan);
    CHECK(mixedPoint==start&&mixedCredit==plan.Credit());
    SweepResult defaultResult;
    CHECK(CommitMove(v,mixedCredit,mixedPoint,plan,defaultResult)==Status::StalePlan);
    auto monsterResult=SweepAabb(v,plan,kMonster);
    CHECK(CommitMove(v,mixedCredit,mixedPoint,plan,monsterResult)==Status::StalePlan);
    CHECK(CommitMove(v,mixedCredit,mixedPoint,plan,monsterResult,kMonster)==Status::Accepted);
    CHECK(CommitMove(v,credit,pos,plan,result)==Status::StalePlan);
    auto shifted=v;shifted.grid=CollisionGrid::Create(1,2,16,16,cells);
    credit=plan.Credit();pos=start;CHECK(CommitMove(shifted,credit,pos,plan,result)==Status::StalePlan);
    CHECK(pos==start&&credit==plan.Credit());
    result=SweepAabb(v,plan,kPlayer,0);credit=plan.Credit();pos=start;
    CHECK(result.GetStatus()==Status::CapExceeded&&result.Position()==start&&result.PathUnits()==0);
    CHECK(CommitMove(v,credit,pos,plan,result)==Status::CapExceeded&&pos==start&&credit==plan.Credit());
    CHECK(!PlanMove(start,{1000,1000},481).Valid());
    CHECK(SweepAabb(v,PlanMove({8*64,4*64},{5*64,4*64},100)).GetStatus()==Status::InvalidStart);
    CHECK(SweepAabb({},plan).GetStatus()==Status::InvalidInput);
    // Face tangency and inward-at-time-zero must slide without entering the wall.
    Point touch{8*64-20,4*64};CHECK(CanStand(v,touch));
    auto slide=SweepAabb(v,PlanMove(touch,{touch.x+64,touch.y+64},100));
    CHECK(slide.GetStatus()==Status::Accepted&&slide.Hit()&&slide.Position().x==touch.x&&slide.Position().y>touch.y);
    CHECK(ReferenceClear(*v.grid,touch,slide.Position()));
    auto tangent=SweepAabb(v,PlanMove(touch,{touch.x,touch.y+64},64));
    CHECK(tangent.GetStatus()==Status::Accepted&&!tangent.Hit()&&tangent.Position().y==touch.y+64);
    auto away=SweepAabb(v,PlanMove(touch,{touch.x-64,touch.y},64));
    CHECK(away.GetStatus()==Status::Accepted&&!away.Hit()&&away.Position().x==touch.x-64);
    // Endpoint-only checking would allow this 7.5 tile movement through a thin wall.
    CHECK(CanStand(v,{12*64,4*64}));
    CHECK(result.Position()==start); // exhausted-cap result did not advance
    // Straight one-tile corridor and a simultaneous corner.
    auto cornerCells=Cells(12,12);for(uint32_t y=1;y<11;++y)cornerCells[size_t(y)*12+6]=0x76;
    for(uint32_t x=1;x<11;++x)cornerCells[size_t(6)*12+x]=0x76;
    auto corner=View(12,12,cornerCells);
    auto c=SweepAabb(corner,PlanMove({3*64,3*64},{9*64,9*64},480));
    CHECK(c.GetStatus()==Status::Accepted&&c.Hit()&&!c.SecondSegment()&&c.Position().x==c.Position().y);
    CHECK(c.Position().x<6*64-20);
    auto diagonalCells=Cells(8,8);diagonalCells[3*8+4]=0x76;diagonalCells[4*8+3]=0x76;
    auto diagonal=View(8,8,diagonalCells);
    auto d=SweepAabb(diagonal,PlanMove({3*64+32,3*64+32},{4*64+32,4*64+32},100));
    CHECK(d.GetStatus()==Status::Accepted&&d.Hit()&&d.Position().x<4*64&&d.Position().y<4*64);
    auto zero=SweepAabb(v,PlanMove(start,start,0));CHECK(zero.GetStatus()==Status::Accepted&&zero.Position()==start&&zero.PathUnits()==0);
    CHECK(!CanStand(v,{-1,100}));
    CHECK(!CanStand(v,{INT64_MIN,0}));
    CHECK(!PlanMove({INT64_MAX,0},start,0).Valid());
    CHECK(!CollisionGrid::Create(1,1,4097,1,{}));
    auto bad=Cells(4,4);bad[5]=0x89;CHECK(!CollisionGrid::Create(1,1,4,4,bad));
    bad=Cells(4,4);bad[0]=1;CHECK(!CollisionGrid::Create(1,1,4,4,bad));
    std::printf("golden end: %lld %lld path %llu\n",(long long)c.Position().x,(long long)c.Position().y,(unsigned long long)c.PathUnits());
}
void Properties() {
    std::mt19937 rng(0x5eed);
    for(unsigned map=0;map<12;++map) {
        auto cells=Cells(16,16);for(unsigned i=0;i<20;++i){auto x=1+rng()%14,y=1+rng()%14;cells[y*16+x]=0x76;}
        auto v=View(16,16,cells);
        for(unsigned trial=0;trial<1500;++trial) {
            Point start{int64_t(64+rng()%(14*64)),int64_t(64+rng()%(14*64))};
            if(!CanStand(v,start))continue;
            const uint64_t credit=rng()%481;
            auto plan=PlanMove(start,{int64_t(rng()%1024),int64_t(rng()%1024)},credit);
            auto result=SweepAabb(v,plan);CHECK(result.GetStatus()==Status::Accepted);
            if(result.GetStatus()!=Status::Accepted)continue;
            CHECK(CanStand(v,result.Position()));CHECK(result.PathUnits()<=credit);CHECK(result.Visited()<=256);
            CHECK(ReferenceClear(*v.grid,start,result.FirstEnd()));
            if(result.SecondSegment())CHECK(ReferenceClear(*v.grid,result.FirstEnd(),result.Position()));
            CHECK(result.PathUnits()==detail::CeilLength(start,result.FirstEnd())+
                (result.SecondSegment()?detail::CeilLength(result.FirstEnd(),result.Position()):0));
            Point p=start;auto budget=credit;
            CHECK(CommitMove(v,budget,p,plan,result)==Status::Accepted);
            CHECK(p==result.Position()&&budget+result.PathUnits()==credit);
        }
    }
}
void W16(std::vector<uint8_t>& b,size_t p,uint16_t n){b[p]=uint8_t(n);b[p+1]=uint8_t(n>>8);}
void W32(std::vector<uint8_t>& b,size_t p,uint32_t n){for(unsigned i=0;i<4;++i)b[p+i]=uint8_t(n>>(8*i));}
void Sign(std::vector<uint8_t>& b) {
    std::fill(b.begin()+48,b.begin()+80,0);std::array<uint8_t,32> digest{};unsigned len=0;
    CHECK(EVP_Digest(b.data(),b.size(),digest.data(),&len,EVP_sha256(),nullptr)==1&&len==32);
    std::copy(digest.begin(),digest.end(),b.begin()+48);
}
std::vector<uint8_t> File(uint16_t w=8,uint16_t h=8) {
    std::vector<uint8_t> b(80+size_t(w)*h);b[0]='M';b[1]='M';b[2]='O';b[3]='M';
    W16(b,4,1);W16(b,6,80);W32(b,8,1);W16(b,12,w);W16(b,14,h);W32(b,16,uint32_t(w)*h);W32(b,20,1);
    auto cells=Cells(w,h);std::copy(cells.begin(),cells.end(),b.begin()+80);Sign(b);return b;
}
void Parser(const std::string& path) {
    auto bytes=File();MapFormat::Map out;
    CHECK(MapFormat::Parse(bytes.data(),bytes.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Ok);
    CHECK(out.grid&&out.grid->Width()==8&&out.grid->Map()==1);
    const auto original=out.grid;
    CHECK(MapFormat::Parse(bytes.data(),bytes.size(),1,{},out)==MapFormat::Error::Resource);
    CHECK(out.grid==original);
    for(size_t n=0;n<bytes.size();++n) {
        CHECK(MapFormat::Parse(bytes.data(),n,1,MapFormat::OpenSslBackend(),out)!=MapFormat::Error::Ok);CHECK(out.grid==original);
    }
    auto tail=bytes;tail.push_back(0);CHECK(MapFormat::Parse(tail.data(),tail.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Length);
    auto old=bytes;W16(old,6,64);CHECK(MapFormat::Parse(old.data(),old.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Header);
    auto width=bytes;W16(width,12,4097);CHECK(MapFormat::Parse(width.data(),width.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Dimensions);
    CHECK(MapFormat::Parse(bytes.data(),bytes.size(),2,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Header);
    for(size_t i=0;i<bytes.size();++i) {auto changed=bytes;changed[i]^=1;CHECK(MapFormat::Parse(changed.data(),changed.size(),1,MapFormat::OpenSslBackend(),out)!=MapFormat::Error::Ok);}
    auto cell=bytes;cell[80+9]=0x80;Sign(cell);CHECK(MapFormat::Parse(cell.data(),cell.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Cell);
    auto border=bytes;border[80]=1;Sign(border);CHECK(MapFormat::Parse(border.data(),border.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Cell);
    auto water=bytes;water[80+9]=2;Sign(water);CHECK(MapFormat::Parse(water.data(),water.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Cell);
    water[80+9]=0x32;Sign(water);CHECK(MapFormat::Parse(water.data(),water.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Ok);
    CHECK(!CanStand({out.grid},{96,96}));
    CHECK(MapFormat::Parse(nullptr,bytes.size(),1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Header);
    {std::ofstream f(path,std::ios::binary);f.write(reinterpret_cast<const char*>(bytes.data()),std::streamsize(bytes.size()));}
    CHECK(MapFormat::Read(path,1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Ok);
    {std::ofstream f(path,std::ios::binary|std::ios::app);f.put('x');}
    CHECK(MapFormat::Read(path,1,MapFormat::OpenSslBackend(),out)==MapFormat::Error::Length);
    CHECK(std::remove(path.c_str())==0);
}
int main(int argc,char** argv) {
    if(argc!=3)return 2;
    for(const auto* name : {"boxed-3x3.mmomap","boxed-100x100.mmomap"}) {
        MapFormat::Map fixture;
        CHECK(MapFormat::Read(std::string(argv[2])+"/"+name,1,MapFormat::OpenSslBackend(),fixture)==MapFormat::Error::Ok);
    }
    MapFormat::Map invalidFixture;
    CHECK(MapFormat::Read(std::string(argv[2])+"/invalid-1x1.mmomap",1,MapFormat::OpenSslBackend(),invalidFixture)==MapFormat::Error::Cell);
    Golden();Properties();Parser(argv[1]);
    std::printf("TOTAL %d checks %d failures\n",checks,failures);return failures?1:0;
}
