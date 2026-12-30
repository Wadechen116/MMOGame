#include "EdinburghCityLayout.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <queue>
#include <stdexcept>
#include <string>

namespace L = EdinburghCityLayout;
namespace {
std::uint64_t checks = 0;
#define CHECK(condition) do { ++checks; if (!(condition)) { std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#condition); std::exit(1); } } while(false)
using Visited = std::array<bool,L::Width*L::Height>;
std::size_t Index(int x,int y) { return std::size_t(y)*L::Width+std::size_t(x); }
template<class Passable> Visited Reach(L::Point start,Passable passable)
{
    Visited visited{}; std::queue<L::Point> pending;
    CHECK(passable(start.x,start.y));visited[Index(start.x,start.y)] = true;pending.push(start);
    constexpr std::array<L::Point,4> steps{{{1,0},{-1,0},{0,1},{0,-1}}};
    while (!pending.empty()) {
        const auto p = pending.front();pending.pop();
        for (const auto d : steps) {
            const int x=p.x+d.x,y=p.y+d.y;
            if (L::InBounds(x,y) && !visited[Index(x,y)] && passable(x,y)) {
                visited[Index(x,y)]=true;pending.push({x,y});
            }
        }
    }
    return visited;
}
void GridAndReachability()
{
    const auto reached = Reach(L::Plaza,[](int x,int y){return L::Walkable(L::TileAt(x,y));});
    std::size_t water=0,walls=0,paths=0;
    for (int y=0;y<int(L::Height);++y) for (int x=0;x<int(L::Width);++x) {
        const auto tile=L::TileAt(x,y);
        CHECK(tile==TileType::Grass || tile==TileType::Path || tile==TileType::Water || tile==TileType::Wall);
        CHECK(reached[Index(x,y)]==L::Walkable(tile));
        if (x==0||y==0||x==199||y==199) CHECK(tile==TileType::Wall);
        water += tile==TileType::Water;walls += tile==TileType::Wall;paths += tile==TileType::Path;
        if (L::MoatOuter.Contains(x,y) && !L::Island.Contains(x,y) && !L::OnBridge(x,y)) CHECK(tile==TileType::Water);
        if (L::OnWall(x,y) && !L::OnGate(x,y)) CHECK(tile==TileType::Wall);
    }
    CHECK(water>0 && walls>0 && paths>0);
    for (const auto& npc:L::ExistingNpcAnchors) {CHECK(npc.id>=1001&&npc.id<=1010);CHECK(reached[Index(npc.position.x,npc.position.y)]);}
    for (const auto p:L::ExistingArrivalAnchors) CHECK(reached[Index(p.x,p.y)]);
    for (const auto r:L::ExistingPortalAreas)
        for (int y=r.top;y<r.bottom;++y) for (int x=r.left;x<r.right;++x) CHECK(reached[Index(x,y)]);
    for (const auto bridge:L::Bridges)
        for (int y=bridge.top;y<bridge.bottom;++y) for (int x=bridge.left;x<bridge.right;++x) CHECK(L::TileAt(x,y)==TileType::Path);
    const auto isolated=Reach(L::Plaza,[](int x,int y){return !L::OnBridge(x,y)&&L::Walkable(L::TileAt(x,y));});
    CHECK(!isolated[Index(20,50)] && !isolated[Index(80,50)] && !isolated[Index(50,20)] && !isolated[Index(50,80)]);
    for (std::size_t bridge=0;bridge<L::Bridges.size();++bridge) {
        const auto onlyOne=Reach(L::Plaza,[bridge](int x,int y){
            return L::Walkable(L::TileAt(x,y)) && (!L::OnBridge(x,y)||L::Bridges[bridge].Contains(x,y));
        });
        CHECK(onlyOne[Index(20,50)] && onlyOne[Index(80,50)] && onlyOne[Index(50,20)] && onlyOne[Index(50,80)]);
    }
}
void AdmissionAndBounds()
{
    CHECK(L::TileAt(-1,50)==TileType::Wall && L::TileAt(50,-1)==TileType::Wall);
    CHECK(L::TileAt(200,50)==TileType::Wall && L::TileAt(50,200)==TileType::Wall);
    CHECK(L::TileAt((std::numeric_limits<int>::min)(),(std::numeric_limits<int>::max)())==TileType::Wall);
    std::size_t calls=0;const auto exact=[&](int x,int y){++calls;CHECK(L::InBounds(x,y));return L::TileAt(x,y);};
    CHECK(L::Matches(3,200,200,exact));CHECK(calls==40000);
    calls=0;CHECK(!L::Matches(1,200,200,exact));CHECK(!L::Matches(3,199,200,exact));CHECK(!L::Matches(3,200,201,exact));CHECK(calls==0);
    for (const auto p:std::array<L::Point,5>{{{0,0},{22,24},{27,29},{50,50},{199,199}}}) {
        CHECK(!L::Matches(3,200,200,[p](int x,int y){return x==p.x&&y==p.y ? std::uint32_t(255) : std::uint32_t(L::TileAt(x,y));}));
    }
    CHECK(!L::Matches(3,200,200,[](int,int){return TileType::Grass;}));
    bool threw=false;try{L::Matches(3,200,200,[](int,int)->TileType{throw std::runtime_error("test");});}catch(const std::runtime_error&){threw=true;}CHECK(threw);
    CHECK(std::string(L::DisplayName)==u8"愛丁堡城");CHECK(L::LayoutVersion==1);
}
}
int main(){GridAndReachability();AdmissionAndBounds();std::printf("PASS Edinburgh city layout: %llu checks\n",static_cast<unsigned long long>(checks));}
