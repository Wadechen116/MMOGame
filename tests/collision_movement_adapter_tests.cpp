#include "CollisionMovement.h"
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace {
int checks=0,failed=0;
void Check(bool ok,const char* name) { ++checks; if(!ok){++failed;std::printf("FAIL %s\n",name);} }
template<class T> bool SameBits(const T& a,const T& b) { return std::memcmp(&a,&b,sizeof(T))==0; }
bool Same(const MovementRules::Budget& a,const MovementRules::Budget& b) {
    return a.updatedAt==b.updatedAt && SameBits(a.distance,b.distance);
}
TerrainCollision::CollisionView Grid(bool wall) {
    std::vector<std::uint8_t> cells(12*12,1);
    for(int y=0;y<12;++y)for(int x=0;x<12;++x)
        if(x==0||y==0||x==11||y==11||(wall&&x==6))cells[std::size_t(y)*12+std::size_t(x)]=0x36;
    return {TerrainCollision::CollisionGrid::Create(1,1,12,12,std::move(cells))};
}
std::uint64_t sample=0xda39b42b9175c1e1ULL;
std::uint32_t Next() { sample^=sample<<13;sample^=sample>>7;sample^=sample<<17;return std::uint32_t(sample); }
float Value() { return (static_cast<float>(Next()%20001)-10000.0f)/113.0f; }
CollisionMovement::Result Enforce(const TerrainCollision::CollisionView& v,MovementRules::Budget& b,
        float& x,float& y,float tx,float ty,std::uint64_t now,float speed=3,
        std::uint32_t cap=TerrainCollision::kMaxVisits) {
    return CollisionMovement::Move(CollisionMovement::Mode::Enforce,&v,b,x,y,tx,ty,now,1,speed,0.5f,0.5f,11.5f,11.5f,
        TerrainCollision::kPlayer,cap);
}
}
int main() {
    namespace c=CollisionMovement;
    const auto open=Grid(false),wall=Grid(true);
    Check(bool(open.grid)&&bool(wall.grid),"fixture grids valid");
    // Actual legacy implementation is the differential oracle. Includes invalid,
    // dead, rollback, noncanonical, tiny and large input, without a mirrored Move.
    for(unsigned i=0;i<12000;++i) {
        MovementRules::Budget old{std::uint64_t(Next()%2000),static_cast<double>(Value())};
        float x=Value(),y=Value(),tx=Value(),ty=Value(),speed=Value();
        const auto now=std::uint64_t(Next()%2000); const int hp=(Next()%9)==0?0:1;
        float minX=0.5f,minY=0.5f,maxX=11.5f,maxY=11.5f;
        if(i%37==0)x=std::numeric_limits<float>::quiet_NaN();
        if(i%41==0)old.distance=std::numeric_limits<double>::quiet_NaN();
        if(i%43==0)tx=std::numeric_limits<float>::infinity();
        if(i%47==0)old.distance=std::numeric_limits<double>::infinity();
        if(i%53==0)maxX=-1;
        if(i%59==0)y=-0.0f;
        auto expected=old;float ex=x,ey=y;
        const bool legacy=MovementRules::Move(expected,ex,ey,tx,ty,now,hp,speed,minX,minY,maxX,maxY);
        for(const auto mode:{c::Mode::Off,c::Mode::Shadow,c::Mode::Enforce}) {
            auto actual=old;float ax=x,ay=y;
            const auto r=c::Move(mode,nullptr,actual,ax,ay,tx,ty,now,hp,speed,minX,minY,maxX,maxY,0,0);
            Check(r.usedLegacy&&r.accepted==legacy&&Same(expected,actual)&&SameBits(ax,ex)&&SameBits(ay,ey),
                "nullview every mode is exactly legacy");
        }
        for(const auto mode:{c::Mode::Off,c::Mode::Shadow}) {
            auto actual=old;float ax=x,ay=y;
            const auto r=c::Move(mode,&wall,actual,ax,ay,tx,ty,now,hp,speed,minX,minY,maxX,maxY);
            Check(r.usedLegacy&&r.accepted==legacy&&Same(expected,actual)&&SameBits(ax,ex)&&SameBits(ay,ey),
                "off/shadow authority exactly legacy");
        }
    }
    {
        MovementRules::Budget b{0,0};float x=2.5f,y=2.5f;
        auto r=Enforce(open,b,x,y,9,2.5f,10,1);
        Check(r.accepted&&x==2.5f&&std::abs(b.distance-0.01)<1e-15,"fraction under one unit retained");
        r=Enforce(open,b,x,y,9,2.5f,20,1);
        Check(r.accepted&&x==2.515625f&&std::abs(b.distance-0.004375)<1e-15,"fraction carries across replenishment");
        const auto before=b;const float bx=x;
        for(unsigned i=0;i<1000;++i) {
            r=Enforce(open,b,x,y,9,2.5f,20,1);
            Check(r.accepted&&x==bx&&Same(b,before),"same timestamp spam cannot create whole units");
        }
        r=Enforce(open,b,x,y,9,2.5f,32,1);
        Check(r.accepted&&x==2.53125f&&std::abs(b.distance-0.00075)<1e-15,"fraction is not lost or promoted");
    }
    {
        MovementRules::Budget b{0,0};float x=5,y=5;
        auto r=Enforce(wall,b,x,y,9,5,1000);
        Check(r.accepted&&r.collision.terrainHit&&x==5.671875f&&b.distance==0.078125,"wall charges only travelled length");
        const float bx=x;
        for(unsigned i=0;i<500;++i) {
            r=Enforce(wall,b,x,y,9,5,1000);
            Check(r.accepted&&x==bx&&b.distance==0.078125,"wall packet spam does not earn credit");
        }
        r=Enforce(wall,b,x,y,9,5,2000);
        Check(r.accepted&&x==bx&&b.distance==0.75,"blocked credit capped at speed quarter second");
        r=Enforce(wall,b,x,y,3,5,2000);
        Check(r.accepted&&x==4.921875f&&b.distance==0,"stored wall credit can be spent once away");
    }
    {
        MovementRules::Budget b{0,0};float x=5,y=5;
        const auto r=c::Move(c::Mode::Shadow,&wall,b,x,y,9,5,1000,1,3,0.5f,0.5f,11.5f,11.5f);
        Check(r.accepted&&r.usedLegacy&&r.shadowEvaluated&&x==5.75f&&b.distance==0,
            "shadow authority retains legacy move through hypothetical wall");
        Check(r.collision.accepted&&r.collision.terrainHit&&r.collisionX==5.671875f&&r.collisionBudget.distance==0.078125,
            "shadow reports separate canonical collision comparison");
    }
    {
        MovementRules::Budget b{5,0.123};const auto before=b;float x=2.1f,y=2.5f;const float bx=x;
        const auto r=Enforce(open,b,x,y,5,5,100);
        Check(!r.accepted&&r.collision.reason==c::Reason::NeedsCanonicalOrigin&&Same(b,before)&&SameBits(x,bx)&&y==2.5f,
            "noncanonical origin needs explicit recovery, never silently snapped");
        auto expected=b;float ex=x,ey=y;const bool ok=MovementRules::Move(expected,ex,ey,5,5,100,1,3,0.5f,0.5f,11.5f,11.5f);
        const auto sh=c::Move(c::Mode::Shadow,&open,b,x,y,5,5,100,1,3,0.5f,0.5f,11.5f,11.5f);
        Check(sh.shadowEvaluated&&sh.collision.reason==c::Reason::NeedsCanonicalOrigin&&sh.accepted==ok&&
            Same(b,expected)&&SameBits(x,ex)&&SameBits(y,ey),"shadow canonical coverage gap is explicit without authority change");
    }
    {
        MovementRules::Budget b{7,0.02};const auto before=b;float x=2.5f,y=2.5f;
        const auto r=Enforce(open,b,x,y,4,4,250,3,0);
        Check(!r.accepted&&r.collision.reason==c::Reason::Capacity&&Same(b,before)&&x==2.5f&&y==2.5f,
            "cap refusal atomically preserves replenishment and position");
    }
    {
        MovementRules::Budget b{500,0.2};float x=2.5f,y=2.5f;
        auto r=Enforce(open,b,x,y,4,4,400);
        Check(!r.accepted&&r.collision.reason==c::Reason::ClockRollbackReset&&b.updatedAt==400&&b.distance==0&&x==2.5f,
            "canonical clock rollback uses explicit legacy reset");
        b={500,0.2};r=c::Move(c::Mode::Enforce,&open,b,x,y,4,4,600,0,3,0.5f,0.5f,11.5f,11.5f);
        Check(!r.accepted&&r.collision.reason==c::Reason::DeadReset&&b.updatedAt==600&&b.distance==0&&x==2.5f,
            "death resets credit and never moves");
    }
    {
        MovementRules::Budget b{7,0.2};const auto before=b;float x=6.5f,y=5;
        auto r=Enforce(wall,b,x,y,4,4,100);
        Check(!r.accepted&&r.collision.reason==c::Reason::InvalidStart&&Same(b,before)&&x==6.5f,
            "wall origin does not recover through normal move");
        x=2.5f;b.distance=std::numeric_limits<double>::quiet_NaN();const auto bad=b;
        r=Enforce(open,b,x,y,4,4,100);
        Check(!r.accepted&&r.collision.reason==c::Reason::InvalidBudget&&Same(b,bad),"invalid budget fails closed in enforce");
        b=before;r=Enforce(open,b,x,y,4,4,100,31);
        Check(!r.accepted&&r.collision.reason==c::Reason::InvalidInput&&Same(b,before),"unsupported speed cannot exceed core credit bound");
    }
    {
        MovementRules::Budget b{0,0};float x=2.5f,y=2.5f;
        const auto r=c::Move(c::Mode::Enforce,&open,b,x,y,-100,-100,250,1,3,2.49f,2.49f,10.1f,10.1f);
        Check(r.accepted&&x>=2.49f&&y>=2.49f,"rounded request remains inside noncanonical bounds");
    }
    {
        MovementRules::Budget b{0,0};const auto before=b;float x=2.5f,y=2.5f;
        const auto low=Enforce(open,b,x,y,9,2.5f,250,0.0625f);
        Check(!low.accepted&&low.collision.reason==c::Reason::InvalidInput&&Same(b,before)&&x==2.5f,
            "old axis-only minimum is explicitly unsupported for 360-degree progress");
        const auto below=Enforce(open,b,x,y,9,2.5f,250,std::nextafter(0.125f,0.0f));
        Check(!below.accepted&&below.collision.reason==c::Reason::InvalidInput&&Same(b,before)&&x==2.5f,
            "next representable speed below all-direction boundary preserves state");
        const auto edge=Enforce(open,b,x,y,9,2.5f,250,0.125f);
        Check(edge.accepted&&x==2.53125f&&b.distance==0,
            "minimum supported speed can spend two units along an axis");
    }
    // At the new full-cap minimum, max(|dx|,|dy|)*2/ceil(length)
    // is at least one for every nonzero integer direction. Test quadrants,
    // extreme aspect ratios and repeated ticks at the actual adapter boundary.
    for(const auto direction : {TerrainCollision::Point{1,1},{-1,1},{1,-1},{-1,-1},
                               {127,1},{1,127},{-127,1},{1,-127},{127,-1},{-1,127},{-1,-127}}) {
        MovementRules::Budget b{0,0};float x=5.5f,y=5.5f;
        const float tx=x+float(direction.x)/64.0f,ty=y+float(direction.y)/64.0f;
        auto r=Enforce(open,b,x,y,tx,ty,250,0.125f);
        Check(r.accepted&&(x!=5.5f||y!=5.5f)&&r.collision.chargedUnits>0,
            "full minimum credit makes progress in every tested nonzero integer direction");
    }
    for(const auto direction : {TerrainCollision::Point{1,1},{-1,1},{1,-1},{-1,-1},
                               {127,1},{1,127},{-127,1},{1,-127}}) {
        MovementRules::Budget b{0,0};float x=5.5f,y=5.5f;std::uint64_t now=0;
        for(unsigned tick=1;tick<=20;++tick) {
            const float tx=x+float(direction.x)/64.0f,ty=y+float(direction.y)/64.0f;
            const float bx=x,by=y;now+=250;
            const auto r=Enforce(open,b,x,y,tx,ty,now,0.125f);
            Check(r.accepted&&(x!=bx||y!=by)&&r.collision.chargedUnits>0,
                "repeated minimum-speed ticks never remain accepted but stalled");
            Check(b.distance>=0&&b.distance<=0.03125&&
                std::hypot(double(x)-bx,double(y)-by)<=double(r.collision.chargedUnits)/64.0+1e-12,
                "minimum-speed progress stays within its two-unit cap");
        }
    }
    {
        MovementRules::Budget b{0,0};float x=5.5f,y=5.5f;
        auto r=Enforce(open,b,x,y,8,8,125,0.125f);
        Check(r.accepted&&x==5.5f&&y==5.5f&&b.distance==0.015625,
            "insufficient diagonal credit is retained until a complete all-direction step is affordable");
        r=Enforce(open,b,x,y,8,8,250,0.125f);
        Check(r.accepted&&x==5.515625f&&y==5.515625f&&b.distance==0,
            "retained fractional timing reaches two-unit diagonal progress at full cap");
    }
    // Deterministic legal canonical trajectories. Independent credit invariant
    // compares charged fixed units and observed elapsed budget, not just endpoint.
    for(unsigned run=0;run<100;++run) {
        MovementRules::Budget b{0,0};float x=2.5f,y=2.5f;std::uint64_t now=0;
        double totalCost=0,totalEarned=0;
        for(unsigned step=0;step<150;++step) {
            const auto delta=std::uint64_t(Next()%351);now+=delta;
            const auto before=b;const float bx=x,by=y;
            const auto r=Enforce(wall,b,x,y,0.5f+static_cast<float>(Next()%1000)/100.0f,
                0.5f+static_cast<float>(Next()%1000)/100.0f,now);
            if(r.accepted) {
                const double available=std::min(0.75,before.distance+3.0*std::min<std::uint64_t>(now-before.updatedAt,250)/1000.0);
                const double cost=static_cast<double>(r.collision.chargedUnits)/64.0;
                totalCost+=cost;totalEarned+=3.0*std::min<std::uint64_t>(now-before.updatedAt,250)/1000.0;
                Check(b.distance==available-cost&&cost<=available&&b.distance>=0&&b.distance<=0.75,
                    "enforce charge/replenish invariant");
                Check(TerrainCollision::CanStand(wall,{static_cast<std::int64_t>(x*64),static_cast<std::int64_t>(y*64)}),
                    "enforce canonical endpoint is standable");
                Check(std::hypot(static_cast<double>(x)-bx,static_cast<double>(y)-by)<=cost+1e-12,
                    "charged path length covers actual endpoint displacement");
                Check(totalCost<=totalEarned+1e-12,"sequence never spends more than earned credit");
            } else Check(Same(b,before)&&x==bx&&y==by,"ordinary refusal changes no state");
        }
    }
    std::printf("collision movement adapter: %d checks, %d failed\n",checks,failed);
    return failed?1:0;
}
