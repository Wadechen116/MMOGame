#include "WorldView.h"

#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>
#include <cmath>
#include <algorithm>
#include <iterator>

namespace mmo::qtclient {
namespace {
const QColor terrain[] = {QColor("#172525"),QColor("#294c3b"),QColor("#254f66"),QColor("#264735"),
    QColor("#3e4b4b"),QColor("#526049"),QColor("#182a30"),QColor("#625484"),QColor("#7b5b44")};
QString monsterName(uint8_t type)
{
    const QStringList names{QStringLiteral("Slime"),QStringLiteral("Goblin"),QStringLiteral("Skeleton"),
        QStringLiteral("Orc"),QStringLiteral("Demon"),QStringLiteral("Dragon"),QStringLiteral("Boss")};
    return names.value(type,QStringLiteral("Monster"));
}
}
WorldView::WorldView(GameSession& session,QWidget* parent) : QWidget(parent),session_(session)
{
    setObjectName(QStringLiteral("worldView")); setMinimumSize(560,380); setFocusPolicy(Qt::StrongFocus);
    elapsed_.start(); timer_.setTimerType(Qt::PreciseTimer); timer_.setInterval(16);
    inputTimer_.setTimerType(Qt::PreciseTimer); inputTimer_.setInterval(34);
    connect(&inputTimer_,&QTimer::timeout,this,[this] { tick(); }); inputTimer_.start();
    connect(&timer_,&QTimer::timeout,this,[this] { update(); }); timer_.start();
}
QPointF WorldView::screen(QPointF point) const
{
    const auto camera = session_.presentedPosition(1,session_.sessionId,session_.local.position);
    return {(point.x()-camera.x())*tileSize_+width()/2.0,(point.y()-camera.y())*tileSize_+height()/2.0};
}
QPointF WorldView::world(QPointF point) const
{
    const auto camera = session_.presentedPosition(1,session_.sessionId,session_.local.position);
    return {(point.x()-width()/2.0)/tileSize_+camera.x(),(point.y()-height()/2.0)/tileSize_+camera.y()};
}
QPointF WorldView::selectedPosition() const
{ return session_.monsters.contains(selected_) ? session_.monsters.value(selected_).position : session_.local.position; }
void WorldView::attack()
{
    session_.stopFollowing();
    if (session_.inGame && !session_.isDead() && selected_) { session_.attack(selected_); lastAttack_ = elapsed_.elapsed(); }
}
void WorldView::stopActions()
{ keys_.clear(); walking_ = false; selected_ = 0; lastMove_ = elapsed_.elapsed(); }
void WorldView::pickup()
{
    if (!session_.inGame || session_.isDead()) return;
    uint32_t nearest = 0; qreal distance = 2.5;
    for (const auto& item : session_.items) {
        const auto delta = item.position-session_.local.position;
        const qreal length = std::hypot(delta.x(),delta.y());
        if (length < distance) { distance = length; nearest = item.id; }
    }
    if (nearest) session_.pickup(nearest);
}
void WorldView::tick()
{
    const auto now = elapsed_.elapsed(); const qreal seconds = std::clamp(qreal(now-lastMove_)/1000.0,0.0,0.1);
    if (!session_.inGame || session_.isDead()) { stopActions(); return; }
    QPointF movement;
    if (keys_.contains(Qt::Key_W) || keys_.contains(Qt::Key_Up)) movement.ry() -= 1;
    if (keys_.contains(Qt::Key_S) || keys_.contains(Qt::Key_Down)) movement.ry() += 1;
    if (keys_.contains(Qt::Key_A) || keys_.contains(Qt::Key_Left)) movement.rx() -= 1;
    if (keys_.contains(Qt::Key_D) || keys_.contains(Qt::Key_Right)) movement.rx() += 1;
    qreal distance = std::hypot(movement.x(),movement.y());
    if (distance > 0) walking_ = false;
    else if (walking_) {
        movement = destination_-session_.movementOrigin(); distance = std::hypot(movement.x(),movement.y());
        if (distance < 0.08) { walking_ = false; distance = 0; }
    }
    if (distance > 0 && now-lastMove_ >= 34) {
        lastMove_ = now;
        const qreal step = std::min(qreal(PLAYER_MOVE_SPEED)*seconds,distance);
        auto position = session_.movementOrigin()+movement*(step/distance);
        position.setX(std::clamp(position.x(),0.5,qreal(session_.mapWidth)-0.5));
        position.setY(std::clamp(position.y(),0.5,qreal(session_.mapHeight)-0.5));
        const uint8_t direction = std::abs(movement.x()) > std::abs(movement.y()) ? (movement.x() < 0 ? 2 : 3) : (movement.y() < 0 ? 0 : 1);
        session_.move(position,direction);
    } else if (distance == 0) lastMove_ = now;
    if (keys_.contains(Qt::Key_Space) && now-lastAttack_ >= 550) attack();
    if (selected_ && !session_.monsters.contains(selected_)) selected_ = 0;
}
void WorldView::paintEvent(QPaintEvent*)
{
    QPainter painter(this); painter.setRenderHint(QPainter::Antialiasing);
    const auto drawFigure = [&](QPointF p,QColor color,bool moving,qreal action,uint32_t id) {
        const qreal phase = qreal(elapsed_.elapsed())*0.013+qreal(id%23);
        const qreal stride = moving ? std::sin(phase)*6.0 : 0.0;
        const qreal bob = moving ? std::abs(std::cos(phase))*1.7 : std::sin(phase*0.25)*0.6;
        p.ry() -= bob;
        painter.setPen(Qt::NoPen); painter.setBrush(QColor(0,0,0,55)); painter.drawEllipse(p+QPointF(0,13),12,4);
        painter.setPen(QPen(color,3,Qt::SolidLine,Qt::RoundCap,Qt::RoundJoin)); painter.setBrush(QColor("#15292e"));
        painter.drawEllipse(p+QPointF(0,-16),6,6); painter.drawLine(p+QPointF(0,-9),p+QPointF(0,3));
        painter.drawLine(p+QPointF(0,3),p+QPointF(-6-stride,14)); painter.drawLine(p+QPointF(0,3),p+QPointF(6+stride,14));
        painter.drawLine(p+QPointF(0,-6),p+QPointF(-9+stride,-1));
        const qreal swing = action > 0 ? std::sin(action*3.141592653589793)*17.0 : 0;
        painter.drawLine(p+QPointF(0,-6),p+QPointF(9-stride+swing,-1-swing));
        if (action > 0) {
            painter.setPen(QPen(QColor(239,209,130,int(220*(1-action))),2));
            painter.drawArc(QRectF(p.x()-25,p.y()-29,50,50),-20*16,int(120*action)*16);
        }
    };
    painter.fillRect(rect(),QColor("#14282b"));
    const auto top = world({0,0}),bottom = world({qreal(width()),qreal(height())});
    const int x0 = std::max(-1,int(std::floor(top.x()))-1),y0 = std::max(-1,int(std::floor(top.y()))-1);
    const int x1 = std::min(int(session_.mapWidth),int(std::ceil(bottom.x()))+1),y1 = std::min(int(session_.mapHeight),int(std::ceil(bottom.y()))+1);
    painter.setPen(Qt::NoPen);
    for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
        const auto tile = session_.tile(x,y); const auto point = screen({qreal(x),qreal(y)});
        const QRectF rectangle(point,QSizeF(tileSize_+0.5,tileSize_+0.5));
        QColor color = terrain[std::min<size_t>(tile,std::size(terrain)-1)];
        if (tile == uint8_t(TileType::Grass) && (x+y)%2 == 0) color = color.lighter(104);
        painter.setBrush(color); painter.drawRect(rectangle);
        if (tile == uint8_t(TileType::Tree)) {
            painter.setBrush(QColor("#795f43")); painter.drawRoundedRect(QRectF(point.x()+tileSize_*0.44,point.y()+tileSize_*0.52,tileSize_*0.14,tileSize_*0.4),2,2);
            painter.setBrush(QColor("#173d32")); painter.drawEllipse(QRectF(point.x()+tileSize_*0.10,point.y()+tileSize_*0.05,tileSize_*0.82,tileSize_*0.70));
        } else if (tile == uint8_t(TileType::Rock)) {
            painter.setBrush(QColor("#667572")); painter.drawRoundedRect(rectangle.adjusted(tileSize_*0.2,tileSize_*0.3,-tileSize_*0.1,-tileSize_*0.1),7,7);
        }
    }
    for (const auto& item : session_.items) {
        const auto p = screen(item.position); painter.setPen(QPen(QColor("#f3d77b"),2)); painter.setBrush(QColor("#b58d39"));
        painter.drawPolygon(QPolygonF({{p.x(),p.y()-7},{p.x()+7,p.y()},{p.x(),p.y()+7},{p.x()-7,p.y()}}));
    }
    for (const auto& monster : session_.monsters) {
        const auto p = screen(session_.presentedPosition(2,monster.id,monster.position)); if (!rect().adjusted(-60,-60,60,60).contains(p.toPoint())) continue;
        if (monster.id == selected_) {
            painter.setPen(QPen(QColor("#f5c86c"),2,Qt::DashLine)); painter.setBrush(Qt::NoBrush); painter.drawEllipse(p,21,19);
        }
        drawFigure(p,monster.type == 0 ? QColor("#88bd82") : QColor("#d59b82"),monster.motionState == 1,0,monster.id);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#172d31")); painter.drawRoundedRect(QRectF(p.x()-21,p.y()-24,42,4),2,2);
        painter.setBrush(QColor("#e29c82")); painter.drawRoundedRect(QRectF(p.x()-21,p.y()-24,42*std::clamp(qreal(monster.hp)/std::max(1,monster.maxHp),0.0,1.0),4),2,2);
        painter.setPen(QColor("#ebede2")); painter.drawText(QRectF(p.x()-70,p.y()+15,140,20),Qt::AlignCenter,monsterName(monster.type));
    }
    const auto drawPlayer = [&](const Player& player,bool local) {
        const auto p = screen(session_.presentedPosition(1,player.id,player.position)); if (!rect().adjusted(-60,-60,60,60).contains(p.toPoint())) return;
        const auto current = session_.now();
        qreal action = 0;
        if (local && session_.actionStartedAt && current+1 >= session_.actionStartedAt && current+1-session_.actionStartedAt < 450)
            action = qreal(current+1-session_.actionStartedAt)/450.0;
        drawFigure(p,local ? QColor("#86d4e5") : QColor("#bba9d7"),local ? walking_ || !keys_.isEmpty() : player.motionState == 1,action,player.id);
        painter.setPen(local ? QColor("#d2f4fa") : QColor("#e9dff4")); painter.drawText(QRectF(p.x()-90,p.y()-43,180,20),Qt::AlignCenter,player.name);
    };
    for (const auto& player : session_.players) drawPlayer(player,false);
    if (session_.sessionId) drawPlayer(session_.local,true);
    painter.setPen(Qt::NoPen); painter.setBrush(QColor(10,24,29,205)); painter.drawRoundedRect(QRectF(14,14,210,50),8,8);
    painter.setPen(QColor("#e9eee8")); painter.drawText(QRect(27,22,185,20),tr("Map %1").arg(session_.mapId));
    painter.setPen(QColor("#9ab4b8")); painter.drawText(QRect(27,42,185,18),tr("%1, %2").arg(session_.local.position.x(),0,'f',1).arg(session_.local.position.y(),0,'f',1));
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
    keys_.insert(event->key());
    if (!event->isAutoRepeat()) {
        if (event->key() == Qt::Key_Space) attack();
        else if (event->key() == Qt::Key_E) pickup();
        else if (event->key() >= Qt::Key_1 && event->key() <= Qt::Key_4)
            session_.skill(unsigned(event->key()-Qt::Key_1),selected_,selectedPosition());
    }
    event->accept();
}
void WorldView::keyReleaseEvent(QKeyEvent* event) { if (!event->isAutoRepeat()) keys_.remove(event->key()); event->accept(); }
void WorldView::focusOutEvent(QFocusEvent* event) { keys_.clear(); walking_ = false; QWidget::focusOutEvent(event); }
void WorldView::mousePressEvent(QMouseEvent* event)
{
    if (!session_.inGame || session_.isDead()) { stopActions(); return; }
    setFocus(Qt::MouseFocusReason); const auto point = world(event->position()); selected_ = 0;
    for (const auto& monster : session_.monsters)
        if (std::hypot(monster.position.x()-point.x(),monster.position.y()-point.y()) < 0.85) { selected_ = monster.id; break; }
    if (selected_) walking_ = false;
    else {
        session_.stopFollowing();
        destination_ = {std::clamp(point.x(),0.5,qreal(session_.mapWidth)-0.5),std::clamp(point.y(),0.5,qreal(session_.mapHeight)-0.5)};
        walking_ = true;
    }
    if (event->button() == Qt::RightButton && selected_) attack();
    update();
}
void WorldView::mouseDoubleClickEvent(QMouseEvent* event) { mousePressEvent(event); if (selected_) attack(); }
void WorldView::wheelEvent(QWheelEvent* event)
{ tileSize_ = std::clamp(tileSize_+(event->angleDelta().y() > 0 ? 2 : -2),20.0,48.0); update(); event->accept(); }
} // namespace mmo::qtclient
