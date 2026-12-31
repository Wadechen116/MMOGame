#include "WorldView.h"
#include "EdinburghCityPainter.h"
#include <EdinburghOutskirtsLayout.h>
#include "MonsterLabelFrame.h"
#include "SkillEffectPainter.h"
#include <MonsterAttackRules.h>
#include <WorldViewRules.h>
#include <RenderDepth.h>
#include <GroundClip.h>

#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QWheelEvent>
#include <cmath>
#include <algorithm>
#include <iterator>
#include <vector>

namespace mmo::qtclient {
namespace {
const QColor terrain[] = {QColor("#172525"),QColor("#294c3b"),QColor("#254f66"),QColor("#264735"),
    QColor("#3e4b4b"),QColor("#526049"),QColor("#182a30"),QColor("#625484"),QColor("#7b5b44")};
qreal monsterBodyLength(uint8_t type)
{
    const auto length = MonsterAttackRules::BodyLength(type);
    return length > 0 ? length : 1.0; // defensive display fallback; never combat authority
}
}
WorldView::WorldView(GameSession& session,QWidget* parent) : QWidget(parent),session_(session)
{
    setObjectName(QStringLiteral("worldView")); setMinimumSize(560,340); setFocusPolicy(Qt::StrongFocus);
    elapsed_.start(); timer_.setTimerType(Qt::PreciseTimer); timer_.setInterval(16);
    inputTimer_.setTimerType(Qt::PreciseTimer); inputTimer_.setInterval(34);
    connect(&inputTimer_,&QTimer::timeout,this,[this] { tick(); }); inputTimer_.start();
    connect(&timer_,&QTimer::timeout,this,[this] { update(); }); timer_.start();
}
QPointF WorldView::screen(QPointF point) const
{
    const auto camera = session_.presentedPosition(1,session_.sessionId,session_.local.position);
    return screen(point,camera);
}
QPointF WorldView::screen(QPointF point,QPointF camera) const
{
    const auto d = point-camera;
    return {(d.x()*std::cos(yaw_)-d.y()*std::sin(yaw_))*tileSize_+width()/2.0,
            (d.x()*std::sin(yaw_)+d.y()*std::cos(yaw_))*tileSize_*tilt_+height()/2.0};
}
QPointF WorldView::world(QPointF point) const
{
    const auto camera = session_.presentedPosition(1,session_.sessionId,session_.local.position);
    return world(point,camera);
}
QPointF WorldView::world(QPointF point,QPointF camera) const
{
    const qreal x = (point.x()-width()/2.0)/tileSize_;
    const qreal y = (point.y()-height()/2.0)/(tileSize_*tilt_);
    return {x*std::cos(yaw_)+y*std::sin(yaw_)+camera.x(),
            -x*std::sin(yaw_)+y*std::cos(yaw_)+camera.y()};
}
QPointF WorldView::selectedPosition() const
{ return session_.monsters.contains(selected_) ? session_.monsters.value(selected_).position : session_.local.position; }
QRectF WorldView::nearbyBounds() const { return {qreal(width())-150,14,136,146}; }
uint32_t WorldView::selectedTownNpc() const
{ return session_.townAccepted() && session_.townNpcs.contains(selectedNpc_) ? selectedNpc_ : 0; }
QString WorldView::mapTitle() const
{
    if (session_.edinburghOutskirtsLayoutReady())
        return EdinburghOutskirtsLayout::SafePosition(session_.local.position.x(),session_.local.position.y()) ?
            QStringLiteral("愛丁堡城") : QStringLiteral("愛丁堡郊野");
    return session_.mapId == EdinburghCityLayout::MapId ? tr("Edinburgh Castle City") : tr("Map %1").arg(session_.mapId);
}
bool WorldView::cityStepAllowed(QPointF from,QPointF to) const
{
    if (!session_.edinburghCityLayoutReady()) return true;
    if (!std::isfinite(from.x()) || !std::isfinite(from.y()) || !std::isfinite(to.x()) || !std::isfinite(to.y())) return false;
    const auto delta=to-from;const qreal distance=std::hypot(delta.x(),delta.y());
    if (distance>64) return false;
    const int samples=std::max(1,int(std::ceil(distance*8)));
    constexpr qreal radius=20.0/64.0;
    for (int i=0;i<=samples;++i) {
        const auto point=from+delta*(qreal(i)/samples);
        for (const auto offset:{QPointF(-radius,-radius),QPointF(radius,-radius),QPointF(-radius,radius),QPointF(radius,radius)}) {
            const auto corner=point+offset;
            if (!EdinburghCityLayout::Walkable(static_cast<TileType>(session_.tile(int(std::floor(corner.x())),int(std::floor(corner.y())))))) return false;
        }
    }
    return true;
}
bool WorldView::approachTownNpc(uint32_t npcId)
{
    if (!session_.townAccepted() || !session_.inGame || session_.isDead() || session_.portalTransitionActive()) return false;
    const auto npc=session_.townNpcs.constFind(npcId);
    if (npc==session_.townNpcs.cend() || npc->mapId!=session_.mapId) return false;
    selectedNpc_=npcId;selected_=0;groundHeld_=false;walking_=false;npcRoute_.clear();navigationNpc_=0;
    session_.stopFollowing();
    const auto delta=npc->position-session_.local.position;
    if (std::hypot(delta.x(),delta.y())<=npc->radius) return session_.interactTownNpc(npcId);
    if (!session_.edinburghCityLayoutReady()) return false;
    const int size=int(session_.mapWidth),height=int(session_.mapHeight),area=size*height;
    const auto inBounds=[size,height](int x,int y) { return x>=0 && y>=0 && x<size && y<height; };
    const auto startPoint=session_.movementOrigin();
    const int sx=int(std::floor(startPoint.x())),sy=int(std::floor(startPoint.y()));
    if (!inBounds(sx,sy)) return false;
    const int start=sy*size+sx;std::vector<int> parent(area,-1),queue;queue.reserve(area);queue.push_back(start);parent[start]=start;
    int goal=-1;
    for (std::size_t cursor=0;cursor<queue.size();++cursor) {
        const int current=queue[cursor],x=current%size,y=current/size;
        const QPointF center(qreal(x)+0.5,qreal(y)+0.5);const auto offset=center-npc->position;
        if (std::hypot(offset.x(),offset.y())<=std::max(qreal(0.5),qreal(npc->radius)-0.4)) { goal=current;break; }
        for (const auto step:{QPoint(-1,0),QPoint(1,0),QPoint(0,-1),QPoint(0,1)}) {
            const int nx=x+step.x(),ny=y+step.y();
            if (!inBounds(nx,ny) || !EdinburghCityLayout::Walkable(static_cast<TileType>(session_.tile(nx,ny)))) continue;
            const int next=ny*size+nx;if (parent[next]!=-1) continue;
            parent[next]=current;queue.push_back(next);
        }
    }
    if (goal<0) return false;
    for (int current=goal;;current=parent[current]) {
        npcRoute_.prepend(QPointF(qreal(current%size)+0.5,qreal(current/size)+0.5));
        if (current==start) break;
    }
    navigationNpc_=npcId;destination_=npcRoute_.takeFirst();walking_=true;lastProgress_=0;update();return true;
}
void WorldView::attack()
{
    session_.stopFollowing();
    if (session_.inGame && !session_.isDead() && selected_) {
        facingSession_ = session_.sessionId;
        const auto delta = selectedPosition()-session_.movementOrigin();
        if (!delta.isNull()) targetFacing_ = std::atan2(delta.y(),delta.x());
        walking_ = false; groundHeld_ = false;
        session_.attack(selected_); lastAttack_ = elapsed_.elapsed(); }
}
void WorldView::skill(unsigned slot)
{
    if (!session_.inGame || session_.isDead() || session_.portalTransitionActive() || slot >= 4) return;
    if (facingSession_ != session_.sessionId) {
        facingSession_ = session_.sessionId;
        facing_ = targetFacing_ = session_.presentedRemoteFacingAt(session_.sessionId,session_.local.direction,session_.now());
    }
    const auto point = selectedPosition();
    const auto delta = point-session_.movementOrigin();
    const auto skillId = uint32_t(session_.local.characterClass)*4+slot+1;
    if (mmo::client::IsCasterAnchoredSkillEffect(skillId)) targetFacing_ = facing_;
    else if (!delta.isNull()) targetFacing_ = std::atan2(delta.y(),delta.x());
    walking_ = false; groundHeld_ = false;
    session_.skill(slot,selected_,point,facing_);
}
void WorldView::stopActions()
{ keys_.clear(); walking_ = false; groundHeld_ = false; rotating_ = false; moving_ = false; lastProgress_ = 0; npcRoute_.clear(); navigationNpc_ = 0; selected_ = 0; selectedNpc_ = 0; lastMove_ = elapsed_.elapsed(); }
void WorldView::pickup()
{
    if (!session_.inGame || session_.isDead()) return;
    if (const auto npc = selectedTownNpc()) { session_.interactTownNpc(npc); return; }
    uint32_t nearest = 0; qreal distance = qreal(ATTACK_RANGE)+1e-6;
    for (const auto& item : session_.items) {
        const auto delta = item.position-session_.local.position;
        const qreal length = std::hypot(delta.x(),delta.y());
        if (length < distance) { distance = length; nearest = item.id; }
    }
    if (nearest) session_.pickup(nearest);
}
void WorldView::tick()
{
    if (facingSession_ != session_.sessionId) {
        facingSession_ = session_.sessionId;
        const auto direction = session_.local.direction;
        facing_ = targetFacing_ = direction == 0 ? -1.5707963267948966 :
            direction == 1 ? 1.5707963267948966 : direction == 2 ? 3.141592653589793 : 0;
    }
    const auto now = elapsed_.elapsed(); const qreal seconds = std::clamp(qreal(now-lastMove_)/1000.0,0.0,0.1);
    if (!session_.inGame || session_.isDead() || session_.portalTransitionActive()) { stopActions(); return; }
    if (navigationNpc_) {
        const auto npc=session_.townNpcs.constFind(navigationNpc_);
        if (npc==session_.townNpcs.cend() || npc->mapId!=session_.mapId || !session_.townAccepted()) {
            npcRoute_.clear();navigationNpc_=0;walking_=false;
        } else {
            const auto offset=npc->position-session_.local.position;
            if (std::hypot(offset.x(),offset.y())<=npc->radius) {
                const auto id=navigationNpc_;npcRoute_.clear();navigationNpc_=0;walking_=false;
                session_.interactTownNpc(id);update();return;
            }
        }
    }
    QPointF movement;
    if (keys_.contains(Qt::Key_W) || keys_.contains(Qt::Key_Up)) movement.ry() -= 1;
    if (keys_.contains(Qt::Key_S) || keys_.contains(Qt::Key_Down)) movement.ry() += 1;
    if (keys_.contains(Qt::Key_A) || keys_.contains(Qt::Key_Left)) movement.rx() -= 1;
    if (keys_.contains(Qt::Key_D) || keys_.contains(Qt::Key_Right)) movement.rx() += 1;
    const qreal mx = movement.x(),my = movement.y();
    movement = {mx*std::cos(yaw_)+my*std::sin(yaw_),-mx*std::sin(yaw_)+my*std::cos(yaw_)};
    if (groundHeld_ && !rotating_) setDestination(world(mousePosition_));
    qreal distance = std::hypot(movement.x(),movement.y());
    if (distance > 0) { walking_ = false; groundHeld_ = false; npcRoute_.clear();navigationNpc_=0; }
    else if (walking_) {
        movement = destination_-session_.movementOrigin(); distance = std::hypot(movement.x(),movement.y());
        if (distance < 0.08) {
            if (!npcRoute_.isEmpty()) { destination_=npcRoute_.takeFirst();movement=destination_-session_.movementOrigin();distance=std::hypot(movement.x(),movement.y()); }
            else { walking_=false;distance=0; }
        }
    }
    if (walking_ && distance > 0) {
        const auto origin = session_.movementOrigin();
        if (!lastProgress_ || std::hypot(origin.x()-progressOrigin_.x(),origin.y()-progressOrigin_.y()) > 0.03) {
            progressOrigin_ = origin; lastProgress_ = now;
        } else if (now-lastProgress_ > 1200) {
            walking_ = false; groundHeld_ = false; distance = 0; lastProgress_ = 0;
        }
    } else lastProgress_ = 0;
    moving_ = distance > 0;
    if (moving_) targetFacing_ = std::atan2(movement.y(),movement.x());
    const qreal turn = std::remainder(targetFacing_-facing_,2*3.141592653589793);
    facing_ += std::clamp(turn,-seconds*12,seconds*12);
    if (distance > 0 && now-lastMove_ >= 34) {
        lastMove_ = now;
        const qreal step = std::min(qreal(PLAYER_MOVE_SPEED)*(running_ ? 1.0 : 0.5)*seconds,distance);
        auto position = session_.movementOrigin()+movement*(step/distance);
        position.setX(std::clamp(position.x(),0.5,qreal(session_.mapWidth)-0.5));
        position.setY(std::clamp(position.y(),0.5,qreal(session_.mapHeight)-0.5));
        const uint8_t direction = std::abs(movement.x()) > std::abs(movement.y()) ? (movement.x() < 0 ? 2 : 3) : (movement.y() < 0 ? 0 : 1);
        if (cityStepAllowed(session_.movementOrigin(),position)) session_.move(position,direction);
        else { walking_=groundHeld_=moving_=false;npcRoute_.clear();navigationNpc_=0; }
    } else if (distance == 0) lastMove_ = now;
    if (keys_.contains(Qt::Key_Space) && now-lastAttack_ >= 550) attack();
    if (selected_ && !session_.monsters.contains(selected_)) selected_ = 0;
}
void WorldView::paintEvent(QPaintEvent*)
{
    QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
    const uint64_t frameNow = session_.now();
    const qint64 animationNow = elapsed_.elapsed();
    QHash<quint64,QPointF> presented;
    const auto pose = [&](uint8_t kind,uint32_t id,QPointF fallback) {
        const quint64 key = (quint64(kind)<<32)|id;
        const auto found = presented.constFind(key);
        if (found != presented.cend()) return found.value();
        const auto point = session_.presentedPositionAt(kind,id,fallback,frameNow);
        presented.insert(key,point);
        return point;
    };
    const auto localPose = pose(1,session_.sessionId,session_.local.position);
    auto camera = localPose;
    if (!std::isfinite(camera.x()) || !std::isfinite(camera.y())) camera = {};
    const auto project = [&](QPointF point) { return screen(point,camera); };
    const auto unproject = [&](QPointF point) { return world(point,camera); };
    struct Entry {
        mmo::client::RenderDepthKey depth;
        QPointF foot;
        uint8_t tile = 0;
        const Monster* monster = nullptr;
        const Player* player = nullptr;
        bool local = false;
        int cityStructure = -1;
        uint32_t townNpc = 0;
    };
    QVector<Entry> depthList;
    const auto append = [&](QPointF point,mmo::client::RenderKind kind,uint64_t identity,
                            uint8_t tile,const Monster* monster,const Player* player,bool local) {
        mmo::client::RenderDepthKey key{point.x(),point.y(),kind,identity};
        if (key.Finite()) depthList.push_back({key,point,tile,monster,player,local});
    };
    const auto drawFigure = [&](QPointF p,QColor color,bool moving,qreal action,uint32_t id,qreal facing) {
        const qreal phase = qreal(animationNow)*(running_ ? 0.016 : 0.009)+qreal(id%23);
        const qreal stride = moving ? std::sin(phase)*6.0 : 0.0;
        const qreal bob = moving ? std::abs(std::cos(phase))*1.7 : std::sin(phase*0.25)*0.6;
        // A world pose is the planted foot, independent of gait bob/body size.
        const QPointF foot = p;
        p.ry() -= 14+bob;
        painter.setPen(Qt::NoPen); painter.setBrush(QColor(0,0,0,55)); painter.drawEllipse(foot+QPointF(0,-1),12,4);
        const qreal angle = facing+yaw_;
        const QPointF forward(std::cos(angle),std::sin(angle)*tilt_);
        const QPointF side(-std::sin(angle),std::cos(angle)*tilt_);
        painter.setPen(QPen(color.darker(170),4,Qt::SolidLine,Qt::RoundCap));
        painter.drawLine(p+side*5+QPointF(0,3),p+side*6+forward*stride+QPointF(0,14));
        painter.drawLine(p-side*5+QPointF(0,3),p-side*6-forward*stride+QPointF(0,14));
        // Original armoured silhouette, with an explicit facing visor and blade.
        painter.setPen(QPen(color.lighter(135),1)); painter.setBrush(color.darker(145));
        painter.drawPolygon(QPolygonF({p+QPointF(-9,-10),p+QPointF(9,-10),p+QPointF(6,4),p+QPointF(-6,4)}));
        painter.setBrush(color); painter.drawEllipse(p+QPointF(-9,-10),4,3);
        painter.drawEllipse(p+QPointF(9,-10),4,3);
        painter.setBrush(color.darker(120)); painter.drawEllipse(p+QPointF(0,-18),6,7);
        painter.setPen(QPen(QColor("#f0d89f"),2));
        painter.drawLine(p+QPointF(0,-18)+forward*3-side*2,p+QPointF(0,-18)+forward*3+side*2);
        const qreal swing = action > 0 ? std::sin(action*3.141592653589793)*1.8 : 0;
        const QPointF blade(std::cos(angle-swing),std::sin(angle-swing)*tilt_);
        const QPointF hand = p+side*9+QPointF(0,-6);
        painter.setPen(QPen(color,3,Qt::SolidLine,Qt::RoundCap)); painter.drawLine(p+side*5+QPointF(0,-8),hand);
        painter.setPen(QPen(QColor("#d3e3e9"),3,Qt::SolidLine,Qt::RoundCap)); painter.drawLine(hand,hand+blade*21+QPointF(0,-7));
        painter.setPen(QPen(QColor("#c9a95f"),2)); painter.drawLine(hand-side*4,hand+side*4);
        if (action > 0) {
            painter.setPen(QPen(QColor(239,209,130,int(220*(1-action))),2));
            painter.drawArc(QRectF(p.x()-25,p.y()-29,50,50),-20*16,int(120*action)*16);
        }
    };
    painter.fillRect(rect(),QColor("#14282b"));
    const auto a = unproject({0,0}), b = unproject({qreal(width()),0});
    const auto c = unproject({0,qreal(height())}), d = unproject({qreal(width()),qreal(height())});
    const QPointF top(std::min({a.x(),b.x(),c.x(),d.x()}),std::min({a.y(),b.y(),c.y(),d.y()}));
    const QPointF bottom(std::max({a.x(),b.x(),c.x(),d.x()}),std::max({a.y(),b.y(),c.y(),d.y()}));
    const int x0 = std::max(-1,int(std::floor(top.x()))-3),y0 = std::max(-1,int(std::floor(top.y()))-3);
    const int x1 = std::min(int(session_.mapWidth),int(std::ceil(bottom.x()))+3),y1 = std::min(int(session_.mapHeight),int(std::ceil(bottom.y()))+3);
    EdinburghCityPainter::Options city;
    city.mapId = session_.mapId; city.width = session_.mapWidth; city.height = session_.mapHeight;
    city.layoutAccepted = session_.edinburghCityLayoutReady();
    const bool outskirts=session_.edinburghOutskirtsLayoutReady();
    const QPointF cityOffset=outskirts ? QPointF(EdinburghOutskirtsLayout::CoreOffsetX,EdinburghOutskirtsLayout::CoreOffsetY) : QPointF();
    // The unchanged 200-tile painter consumes coordinates relative to the city
    // core. Its structures retain the same projected depth order as actors.
    if (outskirts) { city.width=EdinburghCityLayout::Width; city.height=EdinburghCityLayout::Height; }
    city.visibleWorld = QRectF(top,bottom).normalized().translated(-cityOffset);
    const auto cityProject=[&](QPointF point) { return project(point+cityOffset); };
    city.seconds = qreal(animationNow)/1000; city.pixelsPerTile = tileSize_;
    painter.setPen(Qt::NoPen);
    for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
        const auto tile = session_.tile(x,y); const auto point = project({qreal(x),qreal(y)});
        const std::array<QPointF,4> quad{{point,project({qreal(x+1),qreal(y)}),
            project({qreal(x+1),qreal(y+1)}),project({qreal(x),qreal(y+1)})}};
        const std::array<mmo::client::GroundClipPoint,4> ground{{
            {quad[0].x(),quad[0].y()},{quad[1].x(),quad[1].y()},
            {quad[2].x(),quad[2].y()},{quad[3].x(),quad[3].y()}}};
        if (mmo::client::GroundQuadMayTouchViewport(ground,width(),height())) {
            QColor color = terrain[std::min<size_t>(tile,std::size(terrain)-1)];
            if (tile == uint8_t(TileType::Grass) && (x+y)%2 == 0) color = color.lighter(104);
            painter.setBrush(color);
            painter.drawPolygon(QPolygonF({quad[0],quad[1],quad[2],quad[3]}));
        }
        // Canopies/rocks can enter the viewport while their ground quad does
        // not. Their independent depth entry must survive ground rejection.
        if (tile == uint8_t(TileType::Tree) || tile == uint8_t(TileType::Rock))
            append(project({qreal(x)+0.5,qreal(y)+0.5}),mmo::client::RenderKind::Decoration,
                   mmo::client::RenderTileIdentity(x,y),tile,nullptr,nullptr,false);
    }
    if (outskirts) {
        // Only the old interior survives in the expanded authority. Clip away
        // the old map perimeter so no decorative wall boxes in the new field.
        const QPolygonF core({cityProject({1,1}),cityProject({199,1}),cityProject({199,199}),cityProject({1,199})});
        QPainterPath coreClip; coreClip.addPolygon(core);
        painter.save(); painter.setClipPath(coreClip,Qt::IntersectClip);
        EdinburghCityPainter::DrawGround(painter,city,cityProject); painter.restore();
    } else EdinburghCityPainter::DrawGround(painter,city,cityProject);
    if (EdinburghCityPainter::Supported(city)) {
        const auto& structures = EdinburghCityPainter::Structures();
        for (std::size_t i = 0; i < structures.size(); ++i) {
            if (!EdinburghCityPainter::Visible(structures[i],city)) continue;
            const auto foot = cityProject(structures[i].foot);
            const mmo::client::RenderDepthKey key{foot.x(),foot.y(),mmo::client::RenderKind::Decoration,
                (std::uint64_t{1}<<63)|std::uint64_t(i)};
            if (key.Finite()) depthList.push_back({key,foot,0,nullptr,nullptr,false,int(i)});
        }
    }
    if (walking_) {
        const auto marker = project(destination_);
        painter.setPen(QPen(QColor("#e5c77a"),2)); painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(marker,13,7); painter.drawLine(marker+QPointF(-5,0),marker+QPointF(5,0));
    }
    session_.skillEffects.Prune(frameNow);
    const bool showSkillEffects = session_.inGame && !session_.isDead() && !session_.portalTransitionActive();
    if (showSkillEffects)
        SkillEffectPainter::Draw(painter,session_.skillEffects,frameNow,SkillEffectLayer::Ground,project,tileSize_);
    if (session_.townAccepted()) for (const auto& npc : session_.townNpcs) {
        if (npc.mapId != session_.mapId) continue;
        const auto foot = project(npc.position);
        const mmo::client::RenderDepthKey key{foot.x(),foot.y(),mmo::client::RenderKind::Decoration,
            (std::uint64_t{1}<<62)|npc.id};
        if (key.Finite() && QRectF(rect()).adjusted(-100,-60,100,100).contains(foot))
            depthList.push_back({key,foot,0,nullptr,nullptr,false,-1,npc.id});
    }
    for (const auto& item : session_.items)
        append(project(item.position),mmo::client::RenderKind::Item,item.id,0,nullptr,nullptr,false);
    for (const auto& monster : session_.monsters)
        append(project(pose(2,monster.id,monster.position)),mmo::client::RenderKind::Monster,
               monster.id,0,&monster,nullptr,false);
    for (const auto& player : session_.players) {
        if (player.id == session_.sessionId) continue; // local is inserted exactly once
        append(project(pose(1,player.id,player.position)),mmo::client::RenderKind::Player,
               player.id,0,nullptr,&player,false);
    }
    if (session_.sessionId)
        append(project(localPose),mmo::client::RenderKind::Player,session_.sessionId,0,nullptr,&session_.local,true);
    std::sort(depthList.begin(),depthList.end(),[](const Entry& a,const Entry& b) {
        return mmo::client::RenderDepthLess(a.depth,b.depth);
    });
    const auto monsterVisible = [&](const Entry& entry) {
        const qreal body = monsterBodyLength(entry.monster->type)*tileSize_;
        const auto envelope = mmo::client::MonsterRenderEnvelope(body);
        return QRectF(rect()).adjusted(-envelope.halfWidth-45,-envelope.belowFoot-45,
                                      envelope.halfWidth+45,envelope.aboveFoot+45).contains(entry.foot);
    };
    const auto playerVisible = [&](const Entry& entry) {
        return QRectF(rect()).adjusted(-95,-60,95,80).contains(entry.foot);
    };
    // Every opaque body uses the same planted-foot depth order. Names and HP
    // follow in a separate overlay pass; this is not a LOS/occlusion authority.
    for (const auto& entry : depthList) {
        const auto p = entry.foot;
        switch (entry.depth.kind) {
        case mmo::client::RenderKind::Decoration:
            if (entry.townNpc) {
                const auto found = session_.townNpcs.constFind(entry.townNpc);
                if (found == session_.townNpcs.cend()) break;
                const auto& npc = found.value();
                const QColor robe = (npc.services & TownServicesWire::Shop) ? QColor("#c49760") : QColor("#9bb2bd");
                painter.setPen(Qt::NoPen);painter.setBrush(QColor(0,0,0,65));painter.drawEllipse(p,12,4);
                if (npc.id == selectedTownNpc()) {
                    painter.setPen(QPen(QColor("#f3d58f"),2));painter.setBrush(Qt::NoBrush);painter.drawEllipse(p,17,8);
                }
                painter.setPen(QPen(robe.darker(170),1));painter.setBrush(robe);
                painter.drawPolygon(QPolygonF({p+QPointF(-7,-31),p+QPointF(7,-31),p+QPointF(11,-5),p+QPointF(-11,-5)}));
                painter.setBrush(QColor("#dfbd96"));painter.drawEllipse(p+QPointF(0,-39),6,7);
                const qreal angle=qreal(npc.facing)*3.141592653589793/180+yaw_;
                painter.setPen(QPen(QColor("#65533e"),2,Qt::SolidLine,Qt::RoundCap));
                painter.drawLine(p+QPointF(0,-39),p+QPointF(std::cos(angle)*6,std::sin(angle)*tilt_*6-39));
                painter.setPen(QPen(robe.lighter(135),2));painter.drawLine(p+QPointF(-6,-25),p+QPointF(6,-25));
                break;
            }
            if (entry.cityStructure >= 0) {
                EdinburghCityPainter::DrawStructure(painter,std::size_t(entry.cityStructure),city,cityProject);
                break;
            }
            painter.setPen(Qt::NoPen);
            if (entry.tile == uint8_t(TileType::Tree)) {
                painter.setBrush(QColor("#795f43"));
                painter.drawRoundedRect(QRectF(p.x()-tileSize_*0.07,p.y()-tileSize_*0.4,tileSize_*0.14,tileSize_*0.4),2,2);
                painter.setBrush(QColor("#173d32"));
                painter.drawEllipse(QRectF(p.x()-tileSize_*0.41,p.y()-tileSize_*0.87,tileSize_*0.82,tileSize_*0.70));
            } else {
                painter.setBrush(QColor("#667572"));
                painter.drawRoundedRect(QRectF(p.x()-tileSize_*0.35,p.y()-tileSize_*0.6,tileSize_*0.7,tileSize_*0.6),7,7);
            }
            break;
        case mmo::client::RenderKind::Item:
            painter.setPen(QPen(QColor("#f3d77b"),2)); painter.setBrush(QColor("#b58d39"));
            painter.drawPolygon(QPolygonF({{p.x(),p.y()-14},{p.x()+7,p.y()-7},{p.x(),p.y()},{p.x()-7,p.y()-7}}));
            break;
        case mmo::client::RenderKind::Monster: {
            if (!monsterVisible(entry)) break;
            const auto& monster = *entry.monster;
            const qreal bodyPixels = monsterBodyLength(monster.type)*tileSize_;
            if (monster.id == selected_) {
                painter.setPen(QPen(QColor("#f5c86c"),2,Qt::DashLine)); painter.setBrush(Qt::NoBrush);
                painter.drawEllipse(p,bodyPixels*0.3,bodyPixels/2);
            }
            painter.save(); painter.translate(p); painter.scale(bodyPixels/40,bodyPixels/40);
            drawFigure({},monster.type == 0 ? QColor("#88bd82") : QColor("#d59b82"),monster.motionState == 1,0,monster.id,1.5707963267948966);
            painter.restore();
            break;
        }
        case mmo::client::RenderKind::Player: {
            if (!playerVisible(entry)) break;
            const auto& player = *entry.player;
            qreal action = 0;
            if (entry.local && session_.actionStartedAt && frameNow+1 >= session_.actionStartedAt && frameNow+1-session_.actionStartedAt < 450)
                action = qreal(frameNow+1-session_.actionStartedAt)/450.0;
            drawFigure(p,entry.local ? QColor("#86d4e5") : QColor("#bba9d7"),entry.local ? moving_ : player.motionState == 1,action,player.id,
                entry.local ? facing_ : session_.presentedRemoteFacingAt(player.id,player.direction,frameNow));
            break;
        }
        }
    }
    // Effects sit over bodies but under target bars, names and hit numbers.
    if (showSkillEffects)
        SkillEffectPainter::Draw(painter,session_.skillEffects,frameNow,SkillEffectLayer::AboveActors,project,tileSize_);
    MonsterLabelFrame monsterLabels;
    for (const auto& entry : depthList) {
        const auto p = entry.foot;
        if (entry.townNpc) {
            const auto npc=session_.townNpcs.constFind(entry.townNpc);
            if (npc==session_.townNpcs.cend()) continue;
            const auto bounds=QRectF(p.x()-105,p.y()-76,210,23);
            painter.setPen(QColor(0,0,0,210));painter.drawText(bounds.translated(1,1),Qt::AlignCenter,npc->name);
            painter.setPen(QColor("#f1d59c"));painter.drawText(bounds,Qt::AlignCenter,npc->name);
            painter.setPen(QColor("#d4e1d1"));
            painter.drawText(QRectF(p.x()-25,p.y()-58,50,18),Qt::AlignCenter,(npc->services&TownServicesWire::Shop)?QStringLiteral("$"):QStringLiteral("◆"));
        } else if (entry.monster && monsterVisible(entry)) {
            const auto& monster = *entry.monster;
            const qreal bodyPixels = monsterBodyLength(monster.type)*tileSize_;
            const qreal barWidth = std::clamp(bodyPixels*0.65,qreal(42),qreal(180));
            painter.setPen(Qt::NoPen); painter.setBrush(QColor("#172d31"));
            painter.drawRoundedRect(QRectF(p.x()-barWidth/2,p.y()-mmo::client::RenderRigHeightAboveFoot(bodyPixels)-6,barWidth,4),2,2);
            painter.setBrush(QColor("#e29c82"));
            painter.drawRoundedRect(QRectF(p.x()-barWidth/2,p.y()-mmo::client::RenderRigHeightAboveFoot(bodyPixels)-6,barWidth*std::clamp(qreal(monster.hp)/std::max(1,monster.maxHp),0.0,1.0),4),2,2);
            painter.setPen(QColor("#ebede2"));
            painter.drawText(QRectF(p.x()-70,p.y()+4,140,20),Qt::AlignCenter,monsterLabels.Name(monster.type));
        } else if (entry.player && playerVisible(entry)) {
            painter.setPen(entry.local ? QColor("#d2f4fa") : QColor("#e9dff4"));
            painter.drawText(QRectF(p.x()-90,p.y()-70,180,20),Qt::AlignCenter,entry.player->name);
        }
    }
    // Bounded, presentation-only hit labels. Explicit entity kinds keep equal
    // player/monster numeric IDs distinct; HP changes never create labels.
    const auto hitNow = frameNow;
    session_.floatingDamage.Prune(hitNow);
    if (session_.inGame && !session_.portalTransitionActive()) {
        painter.save();
        QFont normalHitFont = painter.font(); normalHitFont.setPixelSize(16); normalHitFont.setBold(false);
        QFont criticalHitFont = normalHitFont; criticalHitFont.setPixelSize(20); criticalHitFont.setBold(true);
        for (const auto& hit : session_.floatingDamage.Entries()) {
            const bool monster = hit.kind == mmo::client::HitTargetKind::Monster;
            QPointF position(hit.x,hit.y);
            if (monster) {
                const auto target = session_.monsters.constFind(hit.id);
                if (target != session_.monsters.cend())
                    position = pose(2,hit.id,target->position);
                // A killing blow can outlive MonsterDie metadata for its short TTL.
            } else if (hit.id == session_.sessionId) {
                position = pose(1,hit.id,session_.local.position);
            } else {
                const auto target = session_.players.constFind(hit.id);
                if (target == session_.players.cend()) continue;
                position = pose(1,hit.id,target->position);
            }
            const qreal progress = qreal(hitNow-hit.bornMs)/mmo::client::FloatingDamageQueue::LifetimeMs;
            const auto anchor = project(position);
            if (!std::isfinite(anchor.x()) || !std::isfinite(anchor.y())) continue;
            const qreal top = anchor.y() - (monster ? mmo::client::RenderHitHeightAboveFoot(hit.bodyLength*tileSize_) : 16) - hit.lane*22 - progress*30;
            const QRectF bounds(monster ? anchor.x()-75 : anchor.x()+18+(hit.lane%2)*6,top,150,28);
            if (!QRectF(rect()).intersects(bounds)) continue;
            painter.setOpacity(1-progress);
            painter.setFont(hit.critical ? criticalHitFont : normalHitFont);
            const auto text = QString::number(hit.damage);
            const int alignment = (monster ? Qt::AlignHCenter : Qt::AlignLeft) | Qt::AlignVCenter | Qt::TextSingleLine;
            painter.setPen(QColor(0,0,0,190)); painter.drawText(bounds.translated(1,1),alignment,text);
            painter.setPen(monster ? QColor("#ef5b61") : QColor("#aab3bc")); painter.drawText(bounds,alignment,text);
        }
        painter.restore();
    }
    painter.setPen(Qt::NoPen); painter.setBrush(QColor(10,24,29,205)); painter.drawRoundedRect(QRectF(14,14,210,50),8,8);
    painter.setPen(QColor("#e9eee8")); painter.drawText(QRect(27,22,185,20),mapTitle());
    painter.setPen(QColor("#9ab4b8")); painter.drawText(QRect(27,42,185,18),tr("%1, %2").arg(session_.local.position.x(),0,'f',1).arg(session_.local.position.y(),0,'f',1));
    // Only the currently visible scene is shown, never a guessed global roster.
    const auto panel = nearbyBounds();
    painter.save(); painter.setPen(QPen(QColor(94,131,139,150),1)); painter.setBrush(QColor(10,24,29,225));
    painter.drawRoundedRect(panel,9,9); painter.setPen(QColor("#b9d4d4"));
    painter.drawText(panel.adjusted(10,5,-10,-118),Qt::AlignCenter,tr("NEARBY"));
    const QPointF center(panel.center().x(),panel.top()+79); const qreal radius = 44;
    painter.setBrush(QColor("#18393b")); painter.setPen(QPen(QColor("#3b6567"),1)); painter.drawEllipse(center,radius,radius);
    painter.drawLine(center+QPointF(-radius,0),center+QPointF(radius,0));
    painter.drawLine(center+QPointF(0,-radius),center+QPointF(0,radius));
    painter.setPen(QColor("#aac9c8")); painter.drawText(QRectF(center.x()-8,center.y()-radius-13,16,12),Qt::AlignCenter,QStringLiteral("N"));
    QPainterPath clip; clip.addEllipse(center,radius-2,radius-2); painter.save(); painter.setClipPath(clip);
    const auto dot = [&](QPointF position,QColor color,qreal size) {
        const auto offset = (position-session_.local.position)*((radius-5)/WorldViewRules::kMinimapRadiusTiles);
        if (std::hypot(position.x()-session_.local.position.x(),position.y()-session_.local.position.y()) > WorldViewRules::kMinimapRadiusTiles) return;
        painter.setPen(Qt::NoPen); painter.setBrush(color); painter.drawEllipse(center+offset,size,size);
    };
    for (const auto& item : session_.items) dot(item.position,QColor("#e2c37c"),2);
    for (const auto& monster : session_.monsters) dot(monster.position,monster.id == selected_ ? QColor("#ffe1a1") : QColor("#dc9986"),3);
    for (const auto& player : session_.players) dot(player.position,QColor("#b9afd7"),3);
    dot(session_.local.position,QColor("#8dd9dd"),4); painter.restore();
    painter.setPen(QColor("#9ebbbf")); painter.drawText(panel.adjusted(7,123,-7,-5),Qt::AlignCenter,tr("%1-tile radius").arg(WorldViewRules::kMinimapRadiusTiles,0,'g',4));
    painter.restore();
    painter.setPen(QColor("#cbd9d8"));
    painter.drawText(QRect(16,height()-29,width()-32,23),Qt::AlignLeft|Qt::AlignVCenter,
        running_ ? tr("RUN  |  R: Walk  |  Right drag: Rotate  |  Double-click / Space: Attack")
                 : tr("WALK  |  R: Run  |  Right drag: Rotate  |  Double-click / Space: Attack"));
    if (session_.isDead()) {
        painter.fillRect(rect(),QColor(12,15,23,155));
        painter.setPen(QColor("#f4d9d2"));
        painter.drawText(rect().adjusted(24,24,-24,-24),Qt::AlignCenter,
            tr("You have fallen\nRespawn to return to the world."));
    }
}
void WorldView::keyPressEvent(QKeyEvent* event)
{
    if (!session_.inGame || session_.isDead()) { stopActions(); event->accept(); return; }
    switch (event->key()) {
    case Qt::Key_W: case Qt::Key_A: case Qt::Key_S: case Qt::Key_D:
    case Qt::Key_Up: case Qt::Key_Left: case Qt::Key_Down: case Qt::Key_Right:
        session_.stopFollowing(); break;
    default: break;
    }
    if (event->key() == Qt::Key_R && !event->isAutoRepeat()) running_ = !running_;
    if (event->key() == Qt::Key_Escape) { stopActions(); event->accept(); return; }
    keys_.insert(event->key());
    if (!event->isAutoRepeat()) {
        if (event->key() == Qt::Key_Space) attack();
        else if (event->key() == Qt::Key_E) pickup();
        else if (event->key() >= Qt::Key_1 && event->key() <= Qt::Key_4)
            skill(unsigned(event->key()-Qt::Key_1));
    }
    event->accept();
}
void WorldView::keyReleaseEvent(QKeyEvent* event) { if (!event->isAutoRepeat()) keys_.remove(event->key()); event->accept(); }
void WorldView::focusOutEvent(QFocusEvent* event)
{
    // Moving focus to a HUD action must retain its selected combat target.
    keys_.clear(); walking_ = false; groundHeld_ = false; npcRoute_.clear();navigationNpc_=0;
    rotating_ = false; moving_ = false; lastProgress_ = 0;
    lastMove_ = elapsed_.elapsed();
    QWidget::focusOutEvent(event);
}
void WorldView::setDestination(QPointF point)
{
    npcRoute_.clear();navigationNpc_=0;
    if (session_.edinburghCityLayoutReady() && !cityStepAllowed(point,point)) { walking_=false;groundHeld_=false;return; }
    destination_ = {std::clamp(point.x(),0.5,std::max(0.5,qreal(session_.mapWidth)-0.5)),
                    std::clamp(point.y(),0.5,std::max(0.5,qreal(session_.mapHeight)-0.5))};
    walking_ = true;
}
void WorldView::mouseMoveEvent(QMouseEvent* event)
{
    if (rotating_) {
        yaw_ = std::remainder(yaw_+(event->position().x()-mousePosition_.x())*0.008,2*3.141592653589793);
        tilt_ = std::clamp(tilt_+(event->position().y()-mousePosition_.y())*0.003,0.45,0.85);
    }
    mousePosition_ = event->position();
    if (groundHeld_ && !rotating_) setDestination(world(mousePosition_));
    update(); event->accept();
}
void WorldView::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::RightButton) rotating_ = false;
    if (event->button() == Qt::LeftButton) groundHeld_ = false;
    event->accept();
}
void WorldView::mousePressEvent(QMouseEvent* event)
{
    if (nearbyBounds().contains(event->position())) { event->accept(); return; }
    if (!session_.inGame || session_.isDead()) { stopActions(); return; }
    setFocus(Qt::MouseFocusReason); mousePosition_ = event->position();
    if (event->button() == Qt::RightButton) { rotating_ = true; event->accept(); return; }
    if (event->button() != Qt::LeftButton) { event->accept(); return; }
    const uint64_t clickNow = session_.now();
    const auto camera = session_.presentedPositionAt(1,session_.sessionId,session_.local.position,clickNow);
    const auto point = world(event->position(),camera); selected_ = 0; selectedNpc_ = 0;
    if (session_.townAccepted()) {
        qreal best=1;
        for (const auto& npc:session_.townNpcs) {
            if (npc.mapId!=session_.mapId) continue;
            const auto foot=screen(npc.position,camera);
            const auto delta=event->position()-(foot+QPointF(0,-24));
            const qreal score=delta.x()*delta.x()/(20*20)+delta.y()*delta.y()/(36*36);
            if (score<=best && (!selectedNpc_ || score<best || npc.id<selectedNpc_)) { selectedNpc_=npc.id;best=score; }
        }
        if (selectedNpc_) {
            const auto selected=selectedNpc_;approachTownNpc(selected);
            update();event->accept();return;
        }
    }
    qreal bestHit = 1.0;
    for (const auto& monster : session_.monsters) {
        const qreal length = monsterBodyLength(monster.type);
        const auto presented = session_.presentedPositionAt(2,monster.id,monster.position,clickNow);
        const qreal dx = (presented.x()-point.x())/(length*0.3);
        const qreal dy = (presented.y()-point.y())/(length*0.5);
        const qreal hit = dx*dx+dy*dy;
        if (hit <= bestHit && (!selected_ || hit < bestHit || monster.id < selected_)) {
            selected_ = monster.id; bestHit = hit;
        }
    }
    if (selected_) { walking_ = false; groundHeld_ = false; }
    else {
        session_.stopFollowing();
        setDestination(point); groundHeld_ = true;
    }

    update();
}
void WorldView::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (nearbyBounds().contains(event->position())) { event->accept(); return; }
    if (event->button() != Qt::LeftButton) { event->accept(); return; }
    mousePressEvent(event); if (selected_) attack();
}
void WorldView::wheelEvent(QWheelEvent* event)
{ tileSize_ = std::clamp(tileSize_+(event->angleDelta().y() > 0 ? 2 : -2),20.0,48.0); update(); event->accept(); }
} // namespace mmo::qtclient
