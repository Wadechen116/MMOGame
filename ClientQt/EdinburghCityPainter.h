#pragma once

#include <EdinburghCityLayout.h>
#include <QColor>
#include <QFont>
#include <QPainter>
#include <QPolygonF>
#include <QRectF>
#include <QString>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>
#include <utility>

// Original procedural scenery. The caller must verify the authoritative grid
// against EdinburghCityLayout before setting layoutAccepted. No collision, NPC
// authority or service interaction is supplied by this renderer.
namespace mmo::qtclient::EdinburghCityPainter {
struct Options {
    std::uint32_t mapId = 0, width = 0, height = 0;
    bool layoutAccepted = false, labels = true;
    QRectF visibleWorld;
    qreal seconds = 0, pixelsPerTile = 32;
};
enum class StructureKind : std::uint8_t { Wall, Tower, BridgeRail, Stall, Fountain, GoddessMonument };
struct Structure {
    StructureKind kind = StructureKind::Wall;
    QPointF foot;
    QRectF bounds;
    QColor accent;
    const char* label = nullptr;
};
inline bool Finite(QPointF p) noexcept { return std::isfinite(p.x()) && std::isfinite(p.y()); }
inline qreal AnimationSeconds(qreal value) noexcept
{ return std::isfinite(value) && value > 0 ? std::fmod(value, 60.0) : 0; }
inline bool Supported(const Options& options) noexcept
{
    const auto& r = options.visibleWorld;
    return options.layoutAccepted && options.mapId == EdinburghCityLayout::MapId && options.width == EdinburghCityLayout::Width && options.height == EdinburghCityLayout::Height &&
        Finite(r.topLeft()) && Finite(r.bottomRight()) && r.width() > 0 && r.height() > 0 &&
        std::isfinite(options.pixelsPerTile) && options.pixelsPerTile >= 1 && options.pixelsPerTile <= 128;
}
inline const std::vector<Structure>& Structures()
{
    static const std::vector<Structure> result = [] {
        std::vector<Structure> values;
        // One wall cell per depth entry lets actors stand correctly in front
        // of or behind the fortification instead of hiding under one overlay.
        const auto island = EdinburghCityLayout::Island;
        for (int y = island.top; y < island.bottom; ++y) for (int x = island.left; x < island.right; ++x) {
            if (!EdinburghCityLayout::OnWall(x,y)) continue;
            if (EdinburghCityLayout::TileAt(x,y) != TileType::Wall) continue;
            values.push_back({StructureKind::Wall, {qreal(x)+0.5,qreal(y)+0.5},
                {qreal(x),qreal(y),1,1}, QColor("#81909b"), nullptr});
        }
        for (const auto p : {QPointF(island.left+0.5,island.top+0.5),QPointF(island.right-0.5,island.top+0.5),
                             QPointF(island.left+0.5,island.bottom-0.5),QPointF(island.right-0.5,island.bottom-0.5)})
            values.push_back({StructureKind::Tower,p,{p-QPointF(0.5,0.5),QSizeF(1,1)},QColor("#548795"),nullptr});
        for (std::size_t i=0;i<EdinburghCityLayout::Bridges.size();++i) {
            const auto b=EdinburghCityLayout::Bridges[i];
            for (const bool opposite : {false,true}) {
                const QRectF r=i<2?QRectF(b.left,opposite?b.bottom-0.12:b.top,b.right-b.left,0.12):
                    QRectF(opposite?b.right-0.12:b.left,b.top,0.12,b.bottom-b.top);
                values.push_back({StructureKind::BridgeRail,r.center(),r,QColor("#b2a48b"),nullptr});
            }
        }
        const auto stall = [&](QPointF p,QColor accent,const char* label) {
            values.push_back({StructureKind::Stall,p,{p-QPointF(1.8,1.4),QSizeF(3.6,2.8)},accent,label});
        };
        stall({40,35}, QColor("#8a473b"), u8"武器店");
        stall({50,35}, QColor("#526b87"), u8"裝備店");
        stall({60,35}, QColor("#6b5280"), u8"飾品店");
        stall({69,45}, QColor("#aa6b33"), u8"強化道具店");
        stall({69,55}, QColor("#587c89"), u8"武器裝備鑽孔店");
        stall({40,65}, QColor("#61835b"), u8"藥水店");
        stall({50,65}, QColor("#746450"), u8"倉庫");
        stall({60,65}, QColor("#8a653b"), u8"坐騎販售店");
        stall({35,57}, QColor("#618983"), u8"寵物店");
        values.push_back({StructureKind::Fountain,{56,46},{54.5,44.5,3,3},QColor("#7bafbc"),nullptr});
        values.push_back({StructureKind::GoddessMonument,{43,44},{42,43,2,2},QColor("#d9ce9c"),u8"祝福女神"});
        return values;
    }();
    return result;
}
inline bool Visible(const Structure& object,const Options& options)
{ return options.visibleWorld.adjusted(-8,-8,8,8).intersects(object.bounds); }

namespace detail {
inline QColor Stone(int x,int y)
{
    const auto n = (std::uint32_t(x)*73856093u) ^ (std::uint32_t(y)*19349663u);
    const int tone = int(n%13u)-6;
    return QColor(112+tone,127+tone,131+tone);
}
template<class Project> bool Polygon(QPainter& painter,const Project& project,const std::vector<QPointF>& points,
                                    qreal height,const QColor& color,const QPen& pen = QPen(Qt::NoPen))
{
    QPolygonF polygon;
    for (const auto point : points) {
        const auto projected = project(point)-QPointF(0,height);
        if (!Finite(projected)) return false;
        polygon << projected;
    }
    painter.setPen(pen); painter.setBrush(color); painter.drawPolygon(polygon); return true;
}
template<class Project> void Line(QPainter& painter,const Project& project,QPointF a,QPointF b,
                                 qreal height,const QPen& pen)
{
    a = project(a)-QPointF(0,height); b = project(b)-QPointF(0,height);
    if (!Finite(a) || !Finite(b)) return;
    painter.setPen(pen); painter.drawLine(a,b);
}
template<class Project> void Box(QPainter& painter,const Project& project,const QRectF& rectangle,
                                qreal height,const QColor& color,qreal floor = 0)
{
    const std::array<QPointF,4> ground{{rectangle.topLeft(),rectangle.topRight(),rectangle.bottomRight(),rectangle.bottomLeft()}};
    struct Side { QPolygonF polygon; qreal depth = 0; QColor color; };
    std::array<Side,4> faces;
    for (std::size_t i = 0; i < ground.size(); ++i) {
        const auto a = project(ground[i]), b = project(ground[(i+1)%ground.size()]);
        if (!Finite(a) || !Finite(b)) return;
        const auto topA = a-QPointF(0,height), topB = b-QPointF(0,height);
        faces[i] = {QPolygonF({a-QPointF(0,floor),b-QPointF(0,floor),topB,topA}), (a.y()+b.y())*0.5,
                    color.darker(i%2 ? 125 : 160)};
    }
    std::sort(faces.begin(),faces.end(),[](const Side& a,const Side& b){return a.depth<b.depth;});
    for (const auto& face : faces) {
        painter.setPen(QPen(color.darker(190),0.6)); painter.setBrush(face.color); painter.drawPolygon(face.polygon);
    }
    Polygon(painter,project,std::vector<QPointF>(ground.begin(),ground.end()),height,color.lighter(115),QPen(color.darker(150),0.6));
}
template<class Project> void Wall(QPainter& painter,const Project& project,const Structure& object,qreal scale)
{
    const auto r = object.bounds; const qreal height = 1.55*scale;
    Box(painter,project,r,height,object.accent);
    // Mortar follows the world axes so it rotates with the camera.
    for (int course = 1; course < 5; ++course) {
        const qreal h = height*course/5;
        Line(painter,project,r.topLeft(),r.topRight(),h,QPen(QColor("#465662"),0.7));
        Line(painter,project,r.topRight(),r.bottomRight(),h,QPen(QColor("#465662"),0.7));
        Line(painter,project,r.bottomRight(),r.bottomLeft(),h,QPen(QColor("#465662"),0.7));
        Line(painter,project,r.bottomLeft(),r.topLeft(),h,QPen(QColor("#465662"),0.7));
    }
    const auto mid = r.center();
    Box(painter,project,{mid-QPointF(0.33,0.33),QSizeF(0.66,0.66)},height+scale*0.46,object.accent.lighter(110),height);
}
template<class Project> void Tower(QPainter& painter,const Project& project,const Structure& object,qreal scale,qreal seconds)
{
    const qreal height = scale*3.8; const auto center = object.foot; const int sides = 12;
    std::vector<QPointF> points;
    for (int i = 0; i < sides; ++i) {
        const qreal angle = qreal(i)*6.283185307179586/qreal(sides);
        points.emplace_back(center+QPointF(std::cos(angle)*0.45,std::sin(angle)*0.45));
    }
    struct Face { QPolygonF polygon; qreal depth; int index; };
    std::vector<Face> faces;
    for (int i = 0; i < sides; ++i) {
        const auto a = project(points[std::size_t(i)]),b = project(points[std::size_t((i+1)%sides)]);
        if (!Finite(a) || !Finite(b)) return;
        faces.push_back({QPolygonF({a,b,b-QPointF(0,height),a-QPointF(0,height)}),(a.y()+b.y())/2,i});
    }
    std::sort(faces.begin(),faces.end(),[](const Face& a,const Face& b){return a.depth<b.depth;});
    for (const auto& face : faces) {
        painter.setBrush(QColor("#8c969a").darker(100+(face.index%5)*14)); painter.setPen(QPen(QColor("#465665"),0.8));
        painter.drawPolygon(face.polygon);
        for (int course=1;course<8;++course) {
            const qreal h = height*course/8;
            painter.drawLine(face.polygon[0]-QPointF(0,h),face.polygon[1]-QPointF(0,h));
        }
    }
    Polygon(painter,project,points,height,QColor("#bcc2bd"),QPen(QColor("#485b68"),0.8));
    for (int i=0;i<sides;i+=2) {
        const auto p=center+(points[std::size_t(i)]-center)*0.78;
        Box(painter,project,{p-QPointF(0.12,0.12),QSizeF(0.24,0.24)},height+scale*0.55,QColor("#a7b0b1"),height);
    }
    const auto pole = project(center)-QPointF(0,height+scale*0.3);
    if (!Finite(pole)) return;
    painter.setPen(QPen(QColor("#d4c59b"),std::max(qreal(1),scale*0.08)));
    painter.drawLine(pole,pole-QPointF(0,scale*2.4));
    const qreal wave=std::sin(seconds*2.8+center.x())*scale*0.16;
    const auto top=pole-QPointF(0,scale*2.4);
    painter.setBrush(object.accent); painter.setPen(QPen(object.accent.lighter(160),0.8));
    painter.drawPolygon(QPolygonF({top,top+QPointF(scale*1.6,scale*0.25+wave),top+QPointF(scale*1.4,scale*1.05+wave),top+QPointF(0,scale*0.8)}));
}
template<class Project> void Stall(QPainter& painter,const Project& project,const Structure& object,qreal scale)
{
    const auto r=object.bounds; const qreal h=scale*1.65;
    // An open market canopy, not an unannounced collision building.
    for (const auto p : {r.topLeft(),r.topRight(),r.bottomLeft(),r.bottomRight()}) {
        const auto foot=project(p);if(!Finite(foot))return;
        painter.setPen(QPen(QColor("#776447"),std::max(qreal(1),scale*0.12)));
        painter.drawLine(foot,foot-QPointF(0,h));
    }
    const auto ridgeA=project({r.left(),r.center().y()})-QPointF(0,h+scale*0.7);
    const auto ridgeB=project({r.right(),r.center().y()})-QPointF(0,h+scale*0.7);
    if(!Finite(ridgeA)||!Finite(ridgeB))return;
    const auto a=project(r.topLeft())-QPointF(0,h),b=project(r.topRight())-QPointF(0,h);
    const auto c=project(r.bottomRight())-QPointF(0,h),d=project(r.bottomLeft())-QPointF(0,h);
    painter.setPen(QPen(object.accent.darker(170),0.8));painter.setBrush(object.accent.darker(130));
    painter.drawPolygon(QPolygonF({a,b,ridgeB,ridgeA}));painter.setBrush(object.accent.lighter(115));
    painter.drawPolygon(QPolygonF({ridgeA,ridgeB,c,d}));
    for(int i=1;i<6;++i) {
        const qreal f=qreal(i)/6; painter.setPen(QPen(object.accent.lighter(155),std::max(qreal(1),scale*0.09)));
        painter.drawLine(ridgeA+(ridgeB-ridgeA)*f,d+(c-d)*f);
    }
    Box(painter,project,{object.foot-QPointF(1.4,-0.45),QSizeF(2.8,0.6)},scale*0.55,QColor("#937858"));
}
template<class Project> void Fountain(QPainter& painter,const Project& project,const Structure& object,qreal scale,qreal seconds)
{
    // A level, walk-through splash court: no closed basin or raised collision
    // obstacle is invented over the canonical passable ground.
    Polygon(painter,project,{object.bounds.topLeft(),object.bounds.topRight(),object.bounds.bottomRight(),object.bounds.bottomLeft()},
        0,QColor("#819395"),QPen(QColor("#bbc0ac"),0.8));
    for(int i=-1;i<=1;++i)Line(painter,project,object.foot+QPointF(i*0.6,-1.25),object.foot+QPointF(i*0.6,1.25),0,QPen(QColor("#485d65"),0.8));
    const auto p=project(object.foot);if(!Finite(p))return;
    painter.setPen(QPen(QColor("#b4e8e7"),std::max(qreal(1),scale*0.1)));
    const qreal sway=std::sin(seconds*3.1)*scale*0.1;
    painter.drawLine(p-QPointF(0,scale*0.3),p-QPointF(sway,scale*1.5));
    painter.drawArc(QRectF(p.x()-scale*0.7,p.y()-scale*1.8,scale*1.4,scale*1.6),10*16,160*16);
    painter.setPen(QPen(QColor(181,233,230,125),1));
    painter.drawEllipse(p-QPointF(0,scale*0.34),scale*(0.7+0.18*std::sin(seconds*2)),scale*0.28);
}
template<class Project> void Goddess(QPainter& painter,const Project& project,const Structure& object,qreal scale)
{
    Box(painter,project,object.bounds,scale*0.4,QColor("#aaa89a"));
    const auto p=project(object.foot);if(!Finite(p))return;
    const auto body=p-QPointF(0,scale*0.45),head=body-QPointF(0,scale*1.85);
    painter.setPen(QPen(QColor("#b4ad94"),1));painter.setBrush(QColor("#e1d9ba"));
    painter.drawPolygon(QPolygonF({body+QPointF(-scale*0.45,0),body+QPointF(scale*0.45,0),head+QPointF(scale*0.18,scale*0.25),head+QPointF(-scale*0.18,scale*0.25)}));
    painter.drawEllipse(head,scale*0.2,scale*0.26);
    painter.setPen(QPen(QColor("#e1d9ba"),std::max(qreal(1),scale*0.16),Qt::SolidLine,Qt::RoundCap));
    painter.drawLine(head+QPointF(0,scale*0.55),head+QPointF(-scale*0.85,scale*0.2));
    painter.drawLine(head+QPointF(0,scale*0.55),head+QPointF(scale*0.85,scale*0.2));
    painter.setPen(QPen(QColor(245,222,144,180),std::max(qreal(1),scale*0.08)));painter.setBrush(Qt::NoBrush);
    painter.drawEllipse(head-QPointF(0,scale*0.05),scale*0.4,scale*0.38);
}
} // namespace detail

template<class Project> void DrawGround(QPainter& painter,const Options& options,const Project& project)
{
    if(!Supported(options))return;
    painter.save();
    const QRectF visible=options.visibleWorld.intersected(QRectF(0,0,EdinburghCityLayout::Width,EdinburghCityLayout::Height));
    if(visible.isEmpty()){painter.restore();return;}
    const int x0=std::max(0,int(std::floor(visible.left()))),y0=std::max(0,int(std::floor(visible.top())));
    const int x1=std::min(199,int(std::ceil(visible.right()))),y1=std::min(199,int(std::ceil(visible.bottom())));
    const auto seconds=AnimationSeconds(options.seconds);
    for(int y=y0;y<=y1;++y)for(int x=x0;x<=x1;++x) {
        const auto tile=EdinburghCityLayout::TileAt(x,y);const QPointF p(x,y);
        QColor color;
        if(tile==TileType::Water)color=QColor("#275f70").lighter(100+int((x+y)%3)*5);
        else if(tile==TileType::Wall)color=QColor("#7d8585");
        else if(tile==TileType::Path)color=detail::Stone(x,y);
        else color=QColor("#334f43").lighter(100+int((x*3+y*7)%5)*2);
        if(!detail::Polygon(painter,project,{p,p+QPointF(1,0),p+QPointF(1,1),p+QPointF(0,1)},0,color))continue;
        if(tile==TileType::Water) {
            const qreal shift=std::fmod(seconds*0.28+qreal((x*7+y*3)%11)/11,1.0);
            detail::Line(painter,project,p+QPointF(0.12,shift),p+QPointF(0.65,shift),0,
                QPen(QColor(114,192,201,145),std::max(qreal(0.7),options.pixelsPerTile*0.04)));
        } else if(tile==TileType::Path) {
            const bool bridge=EdinburghCityLayout::OnBridge(x,y);
            if(bridge) {
                detail::Polygon(painter,project,{p+QPointF(0.03,0.03),p+QPointF(0.97,0.03),p+QPointF(0.97,0.97),p+QPointF(0.03,0.97)},0,
                    QColor("#a79a7d"),QPen(QColor("#655e51"),0.6));
            } else {
                const auto edge=QPen(QColor(64,76,79,130),0.5);
                detail::Line(painter,project,p,p+QPointF(1,0),0,edge);
                detail::Line(painter,project,p,p+QPointF(0,1),0,edge);
                detail::Line(painter,project,p+QPointF(0.5,0),p+QPointF(0.5,1),0,edge);
            }
        }
    }
    painter.restore();
}
template<class Project> void DrawStructure(QPainter& painter,std::size_t index,const Options& options,const Project& project)
{
    if(!Supported(options)||index>=Structures().size())return;
    const auto& object=Structures()[index];if(!Visible(object,options))return;
    const auto foot=project(object.foot);if(!Finite(foot))return;
    painter.save();const auto scale=options.pixelsPerTile;
    switch(object.kind) {
    case StructureKind::Wall:detail::Wall(painter,project,object,scale);break;
    case StructureKind::Tower:detail::Tower(painter,project,object,scale,AnimationSeconds(options.seconds));break;
    case StructureKind::BridgeRail:detail::Box(painter,project,object.bounds,scale*0.35,object.accent);break;
    case StructureKind::Stall:detail::Stall(painter,project,object,scale);break;
    case StructureKind::Fountain:detail::Fountain(painter,project,object,scale,AnimationSeconds(options.seconds));break;
    case StructureKind::GoddessMonument:detail::Goddess(painter,project,object,scale);break;
    }
    if(options.labels&&object.label) {
        const auto text=QString::fromUtf8(object.label);QFont font=painter.font();font.setPixelSize(int(std::clamp(scale*0.7,qreal(9),qreal(15))));painter.setFont(font);
        const qreal offset=object.kind==StructureKind::GoddessMonument?scale*3.1:scale*2.7;
        const auto box=QRectF(foot.x()-72,foot.y()-offset-11,144,20);
        painter.setPen(QColor(0,0,0,210));painter.drawText(box.translated(1,1),Qt::AlignCenter,text);
        painter.setPen(QColor("#eedcaa"));painter.drawText(box,Qt::AlignCenter,text);
    }
    painter.restore();
}
// Preview convenience. A live WorldView must insert each Structures()[i].foot
// into the same projected depth list as actors, then call DrawStructure(i).
template<class Project> void DrawStructures(QPainter& painter,const Options& options,const Project& project)
{
    if(!Supported(options))return;
    std::vector<std::pair<qreal,std::size_t>> order;
    for(std::size_t i=0;i<Structures().size();++i) {
        const auto p=project(Structures()[i].foot);if(Finite(p)&&Visible(Structures()[i],options))order.emplace_back(p.y(),i);
    }
    std::sort(order.begin(),order.end(),[](const auto& a,const auto& b){return a.first==b.first?a.second<b.second:a.first<b.first;});
    for(const auto& item:order)DrawStructure(painter,item.second,options,project);
}
} // namespace mmo::qtclient::EdinburghCityPainter
