#include "ReleaseHelloFixture.h"
#include "AppFonts.h"
#include "SkillEffectPainter.h"
#include "WorldView.h"
#include <HitEventRules.h>

#include <QDir>
#include <QFile>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineF>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

using namespace mmo::qtclient;
using mmo::client::SkillEffectEvent;
using mmo::client::SkillEffectPhase;
using mmo::client::SkillEffectQueue;

namespace {
constexpr uint32_t Local = 42, Remote = 9, MonsterId = 7;
constexpr uint8_t PlayerKind = uint8_t(HitEntityKind::Player), MonsterKind = uint8_t(HitEntityKind::Monster);

template<class T> QByteArray Frame(PacketType type,const T& value)
{
    const PacketHeader header{type,uint32_t(sizeof value)};
    QByteArray bytes(reinterpret_cast<const char*>(&header),sizeof header);
    bytes.append(reinterpret_cast<const char*>(&value),sizeof value);
    return bytes;
}

// Current released player framing only. No new skill opcode or synthetic
// skill-id field is added to HitEvent, and no fixture automatically confirms a
// hit merely because a client sent a cast.
class SkillServer : public QObject {
public:
    explicit SkillServer(bool motion = true) : motion_(motion)
    {
        listening = listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket = listener.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                incoming += socket->readAll();
                while (incoming.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{};
                    const auto state = PacketValidation::InspectClientPacket(incoming.constData(),size_t(incoming.size()),h);
                    if (state == PacketValidation::FrameStatus::Incomplete) return;
                    if (state == PacketValidation::FrameStatus::Invalid) { invalid = true; socket->abort(); return; }
                    const auto body = incoming.mid(sizeof h,h.size);
                    incoming.remove(0,qsizetype(sizeof h)+h.size);
                    if (test::ReplyReleaseHello(socket,h.type,body)) continue;
                    if (h.type == PacketType::C2S_Login) {
                        S2C_LoginResult reply{}; reply.success = 1; reply.accountId = Local;
                        Send(PacketType::S2C_LoginResult,reply);
                    } else if (h.type == PacketType::C2S_CreateCharacter) {
                        C2S_CreateCharacter request{}; std::memcpy(&request,body.constData(),sizeof request);
                        localClass = request.characterClass;
                        Send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{Local});
                        Send(PacketType::S2C_MapData,S2C_MapData{1,100,100,0});
                        Enter(Local,localClass,localLevel,50,50);
                        Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{Local,localLevel,100,100,100,100,10,5});
                        Send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{MonsterId,0,55,50,1,1000,1000});
                    } else if (h.type == PacketType::C2S_MotionCapabilities) {
                        if (motion_) Send(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,90,3000});
                    } else if (h.type == PacketType::C2S_ActionV1) {
                        C2S_ActionV1 action{}; std::memcpy(&action,body.constData(),sizeof action); actions.push_back(action);
                    } else if (h.type == PacketType::C2S_UseSkill) {
                        C2S_UseSkill skill{}; std::memcpy(&skill,body.constData(),sizeof skill); legacySkills.push_back(skill);
                    } else if (h.type == PacketType::C2S_Heartbeat) {
                        const PacketHeader reply{PacketType::S2C_HeartbeatAck,uint32_t(body.size())};
                        socket->write(QByteArray(reinterpret_cast<const char*>(&reply),sizeof reply)+body);
                    }
                }
            });
        });
    }
    template<class T> void Send(PacketType type,const T& value) { if (socket) socket->write(Frame(type,value)); }
    void Enter(uint32_t id,uint8_t characterClass,uint16_t level,float x,float y)
    {
        S2C_PlayerEnter value{}; value.playerId=id; value.characterClass=characterClass; value.level=level;
        value.x=x; value.y=y; const char* name=id==Local ? "SkillHero" : "RemoteHero";
        std::memcpy(value.name,name,std::strlen(name)); Send(PacketType::S2C_PlayerEnter,value);
    }
    void Hit(uint32_t actor,uint8_t flags,int32_t damage=11,uint8_t attackerKind=PlayerKind,
             uint32_t target=MonsterId,uint8_t targetKind=MonsterKind)
    { Send(PacketType::S2C_HitEvent,S2C_HitEvent{actor,attackerKind,target,targetKind,damage,flags}); }
    void Ack(uint32_t sequence,uint8_t result)
    { Send(PacketType::S2C_ActionResult,S2C_ActionResult{sequence,result,++tick_,0}); }
    void Barrier(uint8_t marker)
    { Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{Local,localLevel,100,100,marker,100,10,5}); }
    void SnapshotOnly(uint32_t actor)
    {
        const S2C_WorldSnapshot snapshot{++tick_,1,1,0,1};
        const MotionEntity entity{actor,1,47*64,50*64,1,0};
        QByteArray body(reinterpret_cast<const char*>(&snapshot),sizeof snapshot);
        body.append(reinterpret_cast<const char*>(&entity),sizeof entity);
        const PacketHeader header{PacketType::S2C_WorldSnapshot,uint32_t(body.size())};
        socket->write(QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body);
    }
    LoginRequest Request(uint8_t characterClass=0) const
    {
        LoginRequest request; request.port=listener.serverPort(); request.username=QStringLiteral("fx_tester");
        request.password=QStringLiteral("secret123"); request.character=QStringLiteral("SkillHero");
        request.characterClass=characterClass; return request;
    }
    bool listening=false,invalid=false;
    uint8_t localClass=0;
    uint16_t localLevel=25;
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray incoming;
    QVector<C2S_ActionV1> actions;
    QVector<C2S_UseSkill> legacySkills;
private:
    bool motion_;
    uint32_t tick_=100;
};

SkillEffectEvent Event(int characterClass,int slot,int level,SkillEffectPhase phase=SkillEffectPhase::Impact)
{
    SkillEffectEvent event;
    event.actorId=Local; event.skillId=uint32_t(characterClass*4+slot+1);
    event.characterClass=characterClass; event.slot=slot; event.level=level;
    event.originX=-3; event.originY=0; event.targetX=2; event.targetY=0;
    event.startedMs=1000; event.serial=17; event.phase=phase;
    return event;
}

QImage RenderEvent(const SkillEffectEvent& event,bool groundOnly=false)
{
    QImage image(520,380,QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent);
    QPainter painter(&image); painter.setRenderHint(QPainter::Antialiasing);
    const auto project=[](QPointF point) { return QPointF(250+point.x()*30,230+point.y()*20); };
    SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::Ground,project,30);
    if (!groundOnly) SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::AboveActors,project,30);
    return image;
}

// Fixed world-space origin/target prevents a target delta from accidentally
// standing in for the new stored facing. Camera yaw rotates the horizontal
// plane; elevation remains screen-up, exactly as in WorldView.
QImage RenderFacing(SkillEffectEvent event,qreal heading,qreal cameraYaw=0,qreal tilt=0.65,bool groundOnly=false)
{
    event.originX=event.originY=event.targetX=event.targetY=0;
    event.facingRadians=heading;
    QImage image(360,320,QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);
    QPainter painter(&image);painter.setRenderHint(QPainter::Antialiasing);
    const auto project=[cameraYaw,tilt](QPointF point) {
        return QPointF(180+(point.x()*std::cos(cameraYaw)-point.y()*std::sin(cameraYaw))*34,
                       220+(point.x()*std::sin(cameraYaw)+point.y()*std::cos(cameraYaw))*34*tilt);
    };
    SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::Ground,project,34);
    if(!groundOnly) SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::AboveActors,project,34);
    return image;
}

double MeanChannelDifference(const QImage& a,const QImage& b)
{
    if(a.size()!=b.size())return std::numeric_limits<double>::infinity();
    uint64_t total=0;
    for(int y=0;y<a.height();++y) for(int x=0;x<a.width();++x) {
        const auto ca=a.pixelColor(x,y),cb=b.pixelColor(x,y);
        total+=uint64_t(std::abs(ca.red()-cb.red())+std::abs(ca.green()-cb.green())+
                        std::abs(ca.blue()-cb.blue())+std::abs(ca.alpha()-cb.alpha()));
    }
    return double(total)/double(a.width()*a.height()*4);
}

QRect PaintedBounds(const QImage& image)
{
    int left=image.width(),right=-1,top=image.height(),bottom=-1;
    for (int y=0;y<image.height();++y) for (int x=0;x<image.width();++x) {
        if (!qAlpha(image.pixel(x,y))) continue;
        left=std::min(left,x);right=std::max(right,x);top=std::min(top,y);bottom=std::max(bottom,y);
    }
    return right<left ? QRect{} : QRect(QPoint(left,top),QPoint(right,bottom));
}

std::size_t Count(const GameSession& session,SkillEffectPhase phase)
{
    const auto& events=session.skillEffects.Events();
    return std::size_t(std::count_if(events.begin(),events.end(),[phase](const SkillEffectEvent& event) {return event.phase==phase;}));
}

QImage Preview(int characterClass,int level)
{
    static const char* names[] = {"Warrior","Mage","Archer","Assassin"};
    QImage image(800,420,QImage::Format_ARGB32_Premultiplied);image.fill(QColor("#111b29"));
    QPainter painter(&image);painter.setRenderHint(QPainter::Antialiasing);painter.setPen(QColor("#26364a"));
    for (int y=100;y<390;y+=26) painter.drawLine(20,y,780,y);
    for (int x=20;x<800;x+=26) painter.drawLine(x,90,x,390);
    painter.setPen(QColor("#e8edf5"));painter.drawText(QRect(20,14,760,30),Qt::AlignLeft|Qt::AlignVCenter,
        QStringLiteral("%1  |  Character level %2  |  slot 4 recipe").arg(QString::fromLatin1(names[characterClass])).arg(level));
    painter.setPen(QColor("#a9bbd0"));painter.drawText(50,75,QStringLiteral("Local cast preparation"));
    painter.drawText(430,75,QStringLiteral("Server-accepted local recipe"));
    auto cast=Event(characterClass,3,level,SkillEffectPhase::Cast);cast.originX=0;cast.originY=0;cast.targetX=0;cast.targetY=0;
    auto impact=cast;impact.phase=SkillEffectPhase::Impact;
    const auto left=[](QPointF point) {return QPointF(210+point.x()*32,270+point.y()*21);};
    const auto right=[](QPointF point) {return QPointF(590+point.x()*32,270+point.y()*21);};
    SkillEffectPainter::DrawEvent(painter,cast,1120,SkillEffectLayer::Ground,left,32);
    SkillEffectPainter::DrawEvent(painter,impact,1120,SkillEffectLayer::Ground,right,32);
    painter.setPen(QPen(QColor("#c3cfdf"),2));painter.setBrush(QColor("#344963"));
    for (const auto& centre:{QPointF(210,270),QPointF(590,270)}) {
        painter.drawEllipse(centre+QPointF(0,-24),10,12);painter.drawRoundedRect(QRectF(centre.x()-12,centre.y()-13,24,25),5,5);
    }
    SkillEffectPainter::DrawEvent(painter,cast,1120,SkillEffectLayer::AboveActors,left,32);
    SkillEffectPainter::DrawEvent(painter,impact,1120,SkillEffectLayer::AboveActors,right,32);
    painter.setPen(QColor("#a9bbd0"));painter.drawText(QRect(20,385,760,22),Qt::AlignLeft,
        QStringLiteral("Decorative radius only. Remote hit packets expose class motif, never an exact skill ID."));
    return image;
}
} // namespace

class SkillEffectsTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }

    void sixteenRecipesDistinctAndLevelIncreasesDecorativeExtent()
    {
        QVector<QImage> images;
        for(int characterClass=0;characterClass<4;++characterClass) for(int slot=0;slot<4;++slot) {
            const auto image=RenderEvent(Event(characterClass,slot,35));QVERIFY(!PaintedBounds(image).isEmpty());
            for (const auto& previous:images) QVERIFY2(image!=previous,"Different class/slot recipe must paint a different image");
            images.push_back(image);
            const auto low=PaintedBounds(RenderEvent(Event(characterClass,slot,1),true));
            const auto high=PaintedBounds(RenderEvent(Event(characterClass,slot,1000),true));
            QVERIFY(high.width()>low.width());QVERIFY(high.height()>low.height());
            const auto lowStyle=mmo::client::DescribeSkillEffect(characterClass,slot,1);
            const auto highStyle=mmo::client::DescribeSkillEffect(characterClass,slot,1000);
            QVERIFY(highStyle.radiusTiles>lowStyle.radiusTiles);QVERIFY(highStyle.particles>lowStyle.particles);
            const auto before=mmo::client::DescribeSkillEffect(characterClass,slot,100);
            const auto after=mmo::client::DescribeSkillEffect(characterClass,slot,101);
            QVERIFY(after.radiusTiles>before.radiusTiles);QVERIFY(after.brightness>before.brightness);
            QCOMPARE(mmo::client::DescribeSkillEffect(characterClass,slot,1001).radiusTiles,highStyle.radiusTiles);
        }
        QCOMPARE(images.size(),16);
    }

    void painterDeterministicPreservesStateAndRejectsBadEvents()
    {
        const auto good=Event(1,3,1000);QCOMPARE(RenderEvent(good),RenderEvent(good));
        auto bad=good;bad.targetX=std::numeric_limits<double>::quiet_NaN();QVERIFY(PaintedBounds(RenderEvent(bad)).isEmpty());
        bad=good;bad.originY=1000001;QVERIFY(PaintedBounds(RenderEvent(bad)).isEmpty());
        bad=good;bad.characterClass=4;QVERIFY(PaintedBounds(RenderEvent(bad)).isEmpty());
        bad=good;bad.skillId=1;QVERIFY(PaintedBounds(RenderEvent(bad)).isEmpty());
        bad=good;bad.startedMs=1121;QVERIFY(PaintedBounds(RenderEvent(bad)).isEmpty());
        bad=good;bad.startedMs=0;bad.level=1;QVERIFY(PaintedBounds(RenderEvent(bad)).isEmpty());
        QImage image(520,380,QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);QPainter painter(&image);
        painter.setOpacity(.42);painter.setPen(QPen(Qt::magenta,3));painter.setBrush(Qt::green);painter.translate(3,7);
        const auto transform=painter.transform();const auto pen=painter.pen();const auto brush=painter.brush();
        SkillEffectPainter::DrawEvent(painter,good,1120,SkillEffectLayer::AboveActors,[](QPointF p){return p*20+QPointF(250,230);},30);
        QCOMPARE(painter.opacity(),qreal(.42));QCOMPARE(painter.pen(),pen);QCOMPARE(painter.brush(),brush);QCOMPARE(painter.transform(),transform);
    }

    void allRecipesUseStoredFacingForEightDirections()
    {
        for(int characterClass=0;characterClass<4;++characterClass) for(int slot=0;slot<4;++slot)
            for(const auto phase:{SkillEffectPhase::Cast,SkillEffectPhase::Impact}) {
                QVector<QImage> directions;
                for(int direction=0;direction<8;++direction) {
                    const auto image=RenderFacing(Event(characterClass,slot,500,phase),direction*mmo::client::SkillEffectPi/4);
                    QVERIFY2(!PaintedBounds(image).isEmpty(),"Every accepted direction must paint");
                    for(const auto& previous:directions)
                        QVERIFY2(image!=previous,"Stored facing must distinguish all eight directions even for a self-target event");
                    directions.push_back(image);
                }
            }
    }

    void headingComposesWithCameraAndGroundForeshortens()
    {
        const qreal yaw=mmo::client::SkillEffectPi/4;
        for(int characterClass=0;characterClass<4;++characterClass) for(int slot=0;slot<4;++slot)
            for(const auto phase:{SkillEffectPhase::Cast,SkillEffectPhase::Impact}) {
                const auto event=Event(characterClass,slot,750,phase);
                const auto rotatedHeading=RenderFacing(event,yaw,0,0.65);
                const auto rotatedCamera=RenderFacing(event,0,yaw,0.65);
                // Tiny antialias rounding differences are acceptable. Rotating
                // screen bitmaps instead of world geometry is not equivalent
                // under the non-unit vertical projection scale.
                QVERIFY2(MeanChannelDifference(rotatedHeading,rotatedCamera)<0.25,
                         "World heading and camera yaw must compose before 2.5D projection");
            }
        for(int characterClass=0;characterClass<4;++characterClass) {
            const auto event=Event(characterClass,3,1000);
            const auto flat=PaintedBounds(RenderFacing(event,0.37,0.21,0.90,true));
            const auto tilted=PaintedBounds(RenderFacing(event,0.37,0.21,0.35,true));
            QVERIFY(flat.width()>0&&tilted.width()>0);QVERIFY(tilted.height()<flat.height());
            QVERIFY(std::abs(tilted.width()-flat.width())<=2);
        }
    }

    void invalidFacingPaintsNothingAndPreservesPainterState()
    {
        for(const auto heading:{std::numeric_limits<double>::quiet_NaN(),
                                std::numeric_limits<double>::infinity(),-std::numeric_limits<double>::infinity()}) {
            auto event=Event(0,0,1000);event.facingRadians=heading;
            QVERIFY(PaintedBounds(RenderFacing(event,heading)).isEmpty());
            QImage image(100,100,QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);QPainter painter(&image);
            painter.setOpacity(.31);painter.setPen(QPen(Qt::cyan,4));painter.setBrush(Qt::yellow);painter.translate(5,9);
            const auto transform=painter.transform();const auto pen=painter.pen();const auto brush=painter.brush();
            SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::AboveActors,[](QPointF p){return p;},30);
            QCOMPARE(painter.opacity(),qreal(.31));QCOMPARE(painter.transform(),transform);QCOMPARE(painter.pen(),pen);QCOMPARE(painter.brush(),brush);
            painter.end();QVERIFY(PaintedBounds(image).isEmpty());
        }
    }

    void selfCastsUseContinuousFacingAndThreeArgumentCardinalFallback()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        const qreal diagonal=mmo::client::SkillEffectPi/4;
        session.skill(1,0,{50,50},diagonal);QTRY_COMPARE(server.actions.size(),1);
        auto effect=session.skillEffects.Events().back();QCOMPARE(effect.skillId,uint32_t(2));
        QVERIFY(std::abs(effect.facingRadians-diagonal)<1e-12);QCOMPARE(effect.originX,effect.targetX);QCOMPARE(effect.originY,effect.targetY);
        static const qreal expected[]={-mmo::client::SkillEffectPi/2,mmo::client::SkillEffectPi/2,mmo::client::SkillEffectPi,0};
        for(uint8_t direction=0;direction<4;++direction) {
            session.skillEffects.Clear();session.local.direction=direction;
            session.skill(1,0,{50,50});QTRY_COMPARE(server.actions.size(),int(direction)+2);
            effect=session.skillEffects.Events().back();
            QVERIFY(std::abs(std::remainder(effect.facingRadians-expected[direction],2*mmo::client::SkillEffectPi))<1e-12);
        }
        session.skillEffects.Clear();
        const auto actions=server.actions.size();
        session.skill(1,0,{50,50},std::numeric_limits<qreal>::quiet_NaN());
        session.skill(1,0,{50,50},std::numeric_limits<qreal>::infinity());
        server.Barrier(71);QTRY_COMPARE(session.local.mp,71);
        QCOMPARE(server.actions.size(),actions);QVERIFY(session.skillEffects.Events().empty());
        QVERIFY(!server.invalid);session.logout();
    }

    void targetedCastAndAcceptedImpactKeepOriginalDirectionSnapshot()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        server.Send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{MonsterId,0,53,53,1,1000,1000});
        QTRY_COMPARE(session.monsters[MonsterId].position,QPointF(53,53));
        session.skill(0,MonsterId,{53,53},-mmo::client::SkillEffectPi/2);QTRY_COMPARE(server.actions.size(),1);
        const auto cast=session.skillEffects.Events().back();
        QVERIFY(std::abs(cast.facingRadians-mmo::client::SkillEffectPi/4)<1e-12);
        // The body can turn, move and level while the server response is in
        // flight; the already-emitted spell retains its original world frame.
        session.local.position={61,59};session.local.direction=2;session.local.level=900;
        server.Ack(server.actions.front().castSeq,0);QTRY_COMPARE(session.actionResults,uint64_t(1));
        const auto impact=session.skillEffects.Events().back();QCOMPARE(impact.phase,SkillEffectPhase::Impact);
        QCOMPARE(impact.originX,cast.originX);QCOMPARE(impact.originY,cast.originY);
        QCOMPARE(impact.targetX,cast.targetX);QCOMPARE(impact.targetY,cast.targetY);
        QCOMPARE(impact.facingRadians,cast.facingRadians);QCOMPARE(impact.level,cast.level);
        const auto size=session.skillEffects.Events().size();server.Ack(server.actions.front().castSeq,0);QTRY_COMPARE(session.actionResults,uint64_t(2));
        QCOMPARE(session.skillEffects.Events().size(),size);QVERIFY(!server.invalid);session.logout();
    }

    void remoteZeroDamageVisualUsesAcceptedFacingWithoutInventingTargetYaw()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        server.Enter(Remote,2,70,47,50);QTRY_VERIFY(session.players.contains(Remote));
        server.Send(PacketType::S2C_PlayerMove,S2C_PlayerMove{Remote,47,50,0});QTRY_COMPARE(session.players[Remote].direction,uint8_t(0));
        server.Hit(Remote,HitEventRules::Skill,0);QTRY_COMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));
        const auto north=session.skillEffects.Events().back();QVERIFY(north.genericImpact);
        QVERIFY(std::abs(north.facingRadians+mmo::client::SkillEffectPi/2)<1e-12);QVERIFY(session.floatingDamage.Entries().empty());
        session.skillEffects.Clear();
        server.Send(PacketType::S2C_PlayerMove,S2C_PlayerMove{Remote,47,50,2});QTRY_COMPARE(session.players[Remote].direction,uint8_t(2));
        server.Hit(Remote,HitEventRules::Skill,0);QTRY_COMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));
        const auto west=session.skillEffects.Events().back();QVERIFY(west.genericImpact);
        QVERIFY(std::abs(std::remainder(west.facingRadians-mmo::client::SkillEffectPi,2*mmo::client::SkillEffectPi))<1e-12);
        QVERIFY(session.floatingDamage.Entries().empty());QVERIFY(!server.invalid);session.logout();
    }

    void localCastRequiresSendAndAttackNeverInventsMagic()
    {
        GameSession offline;offline.inGame=true;offline.sessionId=Local;offline.local.id=Local;offline.local.hp=100;
        offline.skill(0,MonsterId,{55,50});QVERIFY(offline.skillEffects.Events().empty());
        SkillServer server(false);QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request(1)));
        QTRY_VERIFY(session.inGame&&session.monsters.contains(MonsterId));QVERIFY(!session.motionReady);
        session.attack(MonsterId);QTest::qWait(20);QVERIFY(session.skillEffects.Events().empty());
        server.Hit(Local,0);QTRY_VERIFY(!session.floatingDamage.Entries().empty());QVERIFY(session.skillEffects.Events().empty());
        session.skill(3,MonsterId,{55,50});QTRY_COMPARE(server.legacySkills.size(),1);
        QCOMPARE(Count(session,SkillEffectPhase::Cast),std::size_t(1));QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(0));
        const auto& cast=session.skillEffects.Events().back();QCOMPARE(cast.skillId,uint32_t(8));QVERIFY(!cast.genericImpact);
        session.logout();QVERIFY(session.skillEffects.Events().empty());QVERIFY(!server.invalid);
    }

    void acceptedActionIsExactLocalRecipeAndDuplicateAckIsIdempotent()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request(1)));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        session.skill(3,MonsterId,{55,50});QTRY_COMPARE(server.actions.size(),1);const auto sequence=server.actions.front().castSeq;
        QCOMPARE(Count(session,SkillEffectPhase::Cast),std::size_t(1));QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(0));
        const auto hp=session.monsters[MonsterId].hp;server.Ack(sequence,0);QTRY_COMPARE(session.actionResults,uint64_t(1));
        QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));const auto& effect=session.skillEffects.Events().back();
        QCOMPARE(effect.skillId,uint32_t(8));QCOMPARE(effect.characterClass,1);QCOMPARE(effect.slot,3);QVERIFY(!effect.genericImpact);
        QCOMPARE(effect.targetX,55.0);QCOMPARE(effect.targetY,50.0);QCOMPARE(session.monsters[MonsterId].hp,hp);
        const auto count=session.skillEffects.Events().size();server.Ack(sequence,0);QTRY_COMPARE(session.actionResults,uint64_t(2));
        QCOMPARE(session.skillEffects.Events().size(),count);session.logout();
    }

    void rejectionRemovesNonLatestCastWithoutAddingImpact()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));session.skill(0,MonsterId,{55,50});session.skill(3,MonsterId,{55,50});
        QTRY_COMPARE(server.actions.size(),2);QCOMPARE(Count(session,SkillEffectPhase::Cast),std::size_t(2));
        const auto oldSerial=session.skillEffects.Events().front().serial;const auto newSerial=session.skillEffects.Events().back().serial;
        server.Ack(server.actions.front().castSeq,2);QTRY_COMPARE(session.actionResults,uint64_t(1));
        QCOMPARE(Count(session,SkillEffectPhase::Cast),std::size_t(1));QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(0));
        QVERIFY(std::none_of(session.skillEffects.Events().begin(),session.skillEffects.Events().end(),[oldSerial](const SkillEffectEvent& e){return e.serial==oldSerial;}));
        QCOMPARE(session.skillEffects.Events().front().serial,newSerial);session.logout();
    }

    void allClassesSlotsReachAcceptedLocalEffectsWithoutHpMutation()
    {
        for(uint8_t characterClass=0;characterClass<4;++characterClass) {
            SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request(characterClass)));
            QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));const auto hp=session.monsters[MonsterId].hp;
            for(unsigned slot=0;slot<4;++slot) {
                session.skillEffects.Clear();
                session.skill(slot,MonsterId,{55,50});QTRY_COMPARE(server.actions.size(),int(slot+1));
                server.Ack(server.actions.back().castSeq,0);QTRY_COMPARE(session.actionResults,uint64_t(slot+1));
                QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));
                const auto& e=session.skillEffects.Events().back();QCOMPARE(e.skillId,uint32_t(characterClass*4+slot+1));QVERIFY(!e.genericImpact);
                const bool centred=e.skillId==2||e.skillId==3||e.skillId==7||e.skillId==11||e.skillId==14;
                QCOMPARE(e.targetX,centred?50.0:55.0);QCOMPARE(e.targetY,50.0);
                QCOMPARE(session.monsters[MonsterId].hp,hp);
            }
            session.logout();
        }
    }

    void onlyTypedSkillHitProducesGenericRemoteImpactWithKnownMetadata()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        server.Hit(99,HitEventRules::Skill);QTRY_VERIFY(!session.floatingDamage.Entries().empty());QVERIFY(session.skillEffects.Events().empty());
        server.SnapshotOnly(99);QTRY_VERIFY(session.motionSnapshots>0);QVERIFY(!session.players.contains(99));
        // Restore the target after the full keyframe, which intentionally only contained the unknown actor.
        server.Send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{MonsterId,0,55,50,1,1000,1000});
        QTRY_VERIFY(session.monsters.contains(MonsterId));server.Hit(99,HitEventRules::Skill);server.Barrier(51);QTRY_COMPARE(session.local.mp,51);QVERIFY(session.skillEffects.Events().empty());
        server.Enter(Remote,2,70,47,50);QTRY_VERIFY(session.players.contains(Remote));
        server.Send(PacketType::S2C_DamageResult,S2C_DamageResult{Remote,MonsterId,1,false,false});QTRY_COMPARE(session.monsters[MonsterId].hp,999);QVERIFY(session.skillEffects.Events().empty());
        server.Hit(Remote,0);server.Barrier(52);QTRY_COMPARE(session.local.mp,52);QVERIFY(session.skillEffects.Events().empty());
        server.Hit(Remote,HitEventRules::Skill,0);server.Barrier(53);QTRY_COMPARE(session.local.mp,53);
        QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));session.skillEffects.Clear();
        server.Hit(Remote,HitEventRules::Skill,11,MonsterKind);server.Barrier(54);QTRY_COMPARE(session.local.mp,54);QVERIFY(session.skillEffects.Events().empty());
        server.Hit(Remote,HitEventRules::Skill);QTRY_COMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));
        const auto& e=session.skillEffects.Events().back();QVERIFY(e.genericImpact);QCOMPARE(e.actorId,Remote);QCOMPARE(e.skillId,uint32_t(0));QCOMPARE(e.slot,0);QCOMPARE(e.characterClass,2);QCOMPARE(e.level,70);
        session.skillEffects.Clear();session.players[Remote].level=0;server.Hit(Remote,HitEventRules::Skill);server.Barrier(55);QTRY_COMPARE(session.local.mp,55);QVERIFY(session.skillEffects.Events().empty());
        session.players[Remote].level=70;session.players[Remote].characterClass=4;server.Hit(Remote,HitEventRules::Skill);server.Barrier(56);QTRY_COMPARE(session.local.mp,56);QVERIFY(session.skillEffects.Events().empty());session.logout();
    }

    void zeroDamageSkillKeepsObserverVisualWithoutNumbersOrHpChanges_data()
    {
        QTest::addColumn<uint8_t>("flags");
        QTest::newRow("skill") << uint8_t(HitEventRules::Skill);
        QTest::newRow("critical-skill") << uint8_t(HitEventRules::Skill|HitEventRules::Critical);
    }

    void zeroDamageSkillKeepsObserverVisualWithoutNumbersOrHpChanges()
    {
        QFETCH(uint8_t,flags);
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        server.Enter(Remote,2,70,47,50);QTRY_VERIFY(session.players.contains(Remote));
        const auto localHp=session.local.hp,remoteHp=session.players[Remote].hp,monsterHp=session.monsters[MonsterId].hp;
        server.Hit(Remote,flags,0);
        // Wait on the hit itself: a PlayerUpdate barrier would reset local HP
        // and could mask an accidental mutation by the presentation event.
        QTRY_COMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));
        const auto& effect=session.skillEffects.Events().back();
        QVERIFY(effect.genericImpact);QCOMPARE(effect.actorId,Remote);QCOMPARE(effect.skillId,uint32_t(0));
        QCOMPARE(effect.characterClass,2);QCOMPARE(effect.level,70);
        QCOMPARE(effect.targetX,55.0);QCOMPARE(effect.targetY,50.0);
        QVERIFY(session.floatingDamage.Entries().empty());
        QCOMPARE(session.local.hp,localHp);QCOMPARE(session.players[Remote].hp,remoteHp);QCOMPARE(session.monsters[MonsterId].hp,monsterHp);
        session.skillEffects.Clear();
        // Zero is also a legitimate damage amount. Ordinary/critical hits do
        // not invent spell visuals, and neither form creates a numeric label.
        server.Hit(Remote,0,0);server.Hit(Remote,HitEventRules::Critical,0);
        server.Barrier(62);QTRY_COMPARE(session.local.mp,62);
        QVERIFY(session.skillEffects.Events().empty());QVERIFY(session.floatingDamage.Entries().empty());
        QVERIFY(session.inGame);QVERIFY(!server.invalid);session.logout();
    }

    void zeroDamageVisualRequiresVisibleActorAndTargetAndRetiresOnLeave()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        server.Enter(Remote,2,70,47,50);QTRY_VERIFY(session.players.contains(Remote));
        server.Hit(999,HitEventRules::Skill,0);
        server.Hit(Remote,HitEventRules::Skill,0,PlayerKind,999,MonsterKind);
        server.Hit(Remote,HitEventRules::Skill,0,PlayerKind,999,PlayerKind);
        server.Barrier(63);QTRY_COMPARE(session.local.mp,63);
        QVERIFY(session.skillEffects.Events().empty());QVERIFY(session.floatingDamage.Entries().empty());
        // The same observer-only visual is valid for a visible player target.
        server.Hit(Remote,HitEventRules::Skill,0,PlayerKind,Local,PlayerKind);
        server.Barrier(64);QTRY_COMPARE(session.local.mp,64);
        QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));
        QCOMPARE(session.skillEffects.Events().back().targetX,50.0);QCOMPARE(session.skillEffects.Events().back().targetY,50.0);
        QVERIFY(session.floatingDamage.Entries().empty());
        server.Send(PacketType::S2C_PlayerLeave,S2C_PlayerLeave{Remote});
        QTRY_VERIFY(!session.players.contains(Remote));QVERIFY(session.skillEffects.Events().empty());
        server.Hit(Remote,HitEventRules::Skill,0,PlayerKind,Local,PlayerKind);
        server.Barrier(65);QTRY_COMPARE(session.local.mp,65);
        QVERIFY(session.skillEffects.Events().empty());QVERIFY(session.floatingDamage.Entries().empty());
        server.Enter(Remote,2,70,47,50);QTRY_VERIFY(session.players.contains(Remote));
        server.SnapshotOnly(Local);QTRY_VERIFY(session.motionSnapshots>0);
        QVERIFY(session.players.contains(Remote)); // Cached metadata is not AOI visibility.
        server.Hit(Remote,HitEventRules::Skill,0,PlayerKind,Local,PlayerKind);
        server.Hit(Local,HitEventRules::Skill,0,PlayerKind,Remote,PlayerKind);
        server.Barrier(66);QTRY_COMPARE(session.local.mp,66);
        QVERIFY(session.skillEffects.Events().empty());QVERIFY(session.floatingDamage.Entries().empty());
        QVERIFY(!server.invalid);session.logout();
    }

    void zeroDamageLocalVisualDoesNotMakeDuplicateAckRepeatExactRecipe()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request(1)));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        session.skill(3,MonsterId,{55,50});QTRY_COMPARE(server.actions.size(),1);
        const auto sequence=server.actions.front().castSeq;
        server.Hit(Local,HitEventRules::Skill,0);server.Ack(sequence,0);
        QTRY_COMPARE(session.actionResults,uint64_t(1));
        // HitEvent has no cast sequence or skill ID, so its generic impact is
        // distinct from the one exact local recipe confirmed by ActionResult.
        const auto exactImpacts=[&session] {
            const auto& effects=session.skillEffects.Events();
            return std::count_if(effects.begin(),effects.end(),[](const SkillEffectEvent& effect) {
                return effect.phase==SkillEffectPhase::Impact&&!effect.genericImpact;
            });
        };
        QCOMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(2));QCOMPARE(exactImpacts(),1);
        const auto count=session.skillEffects.Events().size();
        server.Ack(sequence,0);QTRY_COMPARE(session.actionResults,uint64_t(2));
        QCOMPARE(exactImpacts(),1);QCOMPARE(session.skillEffects.Events().size(),count);
        QVERIFY(session.floatingDamage.Entries().empty());QCOMPARE(session.monsters[MonsterId].hp,1000);
        QVERIFY(!server.invalid);session.logout();QVERIFY(session.skillEffects.Events().empty());
    }

    void worldResetDeathAndDisconnectRetireEffects()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        session.skill(0,MonsterId,{55,50});QVERIFY(!session.skillEffects.Events().empty());
        server.Send(PacketType::S2C_MapData,S2C_MapData{2,100,100,0});QTRY_COMPARE(session.mapId,uint32_t(2));QVERIFY(session.skillEffects.Events().empty());
        session.skill(0,MonsterId,{55,50});QVERIFY(!session.skillEffects.Events().empty());
        server.Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{Local,25,0,100,100,100,10,5});QTRY_VERIFY(session.isDead());QVERIFY(session.skillEffects.Events().empty());
        session.skill(0,MonsterId,{55,50});QVERIFY(session.skillEffects.Events().empty());
        server.Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{Local,25,100,100,100,100,10,5});QTRY_VERIFY(!session.isDead());
        session.skill(0,MonsterId,{55,50});QVERIFY(!session.skillEffects.Events().empty());server.socket->disconnectFromHost();
        QTRY_VERIFY(!session.inGame);QVERIFY(session.skillEffects.Events().empty());
    }

    void protocolResetClearsQueuedPresentation()
    {
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));session.skill(0,MonsterId,{55,50});
        QVERIFY(!session.skillEffects.Events().empty());server.Hit(Local,0x80);
        QTRY_VERIFY(!session.inGame);QVERIFY(session.skillEffects.Events().empty());
    }

    void coordinatesAndCapacityRemainBounded()
    {
        SkillEffectQueue queue;auto e=Event(0,0,25);QVERIFY(queue.Add(e,1000));
        const auto old=queue.Events().front().serial;e.targetX=std::numeric_limits<double>::infinity();QCOMPARE(queue.Add(e,1000),uint64_t(0));
        e=Event(0,0,25);e.originY=1000001;QCOMPARE(queue.Add(e,1000),uint64_t(0));QCOMPARE(queue.Events().size(),std::size_t(1));QCOMPARE(queue.Events().front().serial,old);
        for(unsigned i=0;i<200;++i) {e=Event(int(i%4),int(i%4),1000);e.actorId=i+1;QVERIFY(queue.Add(e,1000));}
        QCOMPARE(queue.Events().size(),SkillEffectQueue::MaxEntries);queue.Prune(5000);QVERIFY(queue.Events().empty());
        SkillServer server;QVERIFY(server.listening);GameSession session;QVERIFY(session.login(server.Request()));QTRY_VERIFY(session.motionReady);
        session.skill(0,MonsterId,{std::numeric_limits<qreal>::quiet_NaN(),50});session.skill(0,MonsterId,{10000001,50});session.skill(4,MonsterId,{55,50});
        session.attack(MonsterId);QTRY_COMPARE(server.actions.size(),1);QCOMPARE(server.actions.front().kind,uint8_t(1));QVERIFY(session.skillEffects.Events().empty());session.logout();
    }

    void fourClassLowHighArtifactsComeFromRealQtPainter()
    {
        const auto destination=qEnvironmentVariable("MMO_QT_SKILL_EFFECTS_ARTIFACT_DIR");
        QJsonArray rows;QImage contact(1200,1260,QImage::Format_ARGB32_Premultiplied);contact.fill(QColor("#111b29"));QPainter board(&contact);
        static const char* names[]={"warrior","mage","archer","assassin"};
        for(int c=0;c<4;++c) for(int high=0;high<2;++high) {
            const int level=high?1000:1;const auto image=Preview(c,level);QVERIFY(!image.isNull());
            board.drawImage(QRect(high*600,c*315,600,315),image);
            const auto bounds=PaintedBounds(RenderEvent(Event(c,3,level),true));
            QJsonObject row{{QStringLiteral("class"),c},{QStringLiteral("characterLevel"),level},
                {QStringLiteral("groundPixelsWidth"),bounds.width()},{QStringLiteral("groundPixelsHeight"),bounds.height()},
                {QStringLiteral("decorativeRadiusTiles"),mmo::client::DescribeSkillEffect(c,3,level).radiusTiles}};
            if(!destination.isEmpty()) {
                QDir directory(destination);QVERIFY(directory.mkpath(QStringLiteral(".")));
                const auto name=QString::fromLatin1(names[c])+QString::fromLatin1(high?"-level1000.png":"-level1.png");
                QVERIFY(image.save(directory.filePath(name)));row.insert(QStringLiteral("file"),name);
            }
            rows.push_back(row);
        }
        board.end();
        if(!destination.isEmpty()) {
            QDir directory(destination);QVERIFY(contact.save(directory.filePath(QStringLiteral("four-class-low-high.png"))));
            QFile manifest(directory.filePath(QStringLiteral("render-manifest.json")));QVERIFY(manifest.open(QIODevice::WriteOnly));
            const QJsonObject root{{QStringLiteral("renderer"),QStringLiteral("Actual Qt SkillEffectPainter DrawEvent")},
                {QStringLiteral("fixedTimeMs"),1120},{QStringLiteral("startedMs"),1000},
                {QStringLiteral("scope"),QStringLiteral("Local cast and server-accepted local recipe preview; visual radius is not damage range; remote wire has no exact skill id")},
                {QStringLiteral("images"),rows}};
            QVERIFY(manifest.write(QJsonDocument(root).toJson())>0);
        }
    }

    void directionalContactSheetsComeFromActualQtPainter()
    {
        const auto destination=qEnvironmentVariable("MMO_QT_SKILL_EFFECTS_ARTIFACT_DIR");
        constexpr int cellWidth=240,cellHeight=180,level=750;
        const qreal yaw=0.28,tilt=0.58,scale=22;
        static const char* jobs[]={"Warrior","Mage","Archer","Assassin"};
        static const char* recipes[]={"Slash","Whirlwind","War Cry","Execute","Fireball","Ice Storm","Heal","Meteor",
                                      "Arrow Shot","Multi Shot","Eagle Eye","Rain of Arrows","Backstab","Shadow Step","Poison Blade","Death Mark"};
        QJsonArray rows;
        const auto paintCell=[&](QPainter& painter,QRect cell,int characterClass,int slot,int direction,int divisions,const QString& file) {
            painter.save();painter.setClipRect(cell);painter.translate(cell.topLeft());
            painter.fillRect(QRect(0,0,cellWidth,cellHeight),QColor("#111b29"));
            painter.setPen(QPen(QColor("#26384b"),1));
            for(int i=-5;i<=5;++i) {
                painter.drawLine(QPointF(0,85+i*13),QPointF(cellWidth,85+i*13));
                painter.drawLine(QPointF(120+i*25,36),QPointF(120+i*25,cellHeight));
            }
            const qreal heading=direction*2*mmo::client::SkillEffectPi/divisions;
            auto event=Event(characterClass,slot,level);event.originX=event.originY=event.targetX=event.targetY=0;event.facingRadians=heading;
            const auto project=[=](QPointF point) {
                return QPointF(120+(point.x()*std::cos(yaw)-point.y()*std::sin(yaw))*scale,
                               133+(point.x()*std::sin(yaw)+point.y()*std::cos(yaw))*scale*tilt);
            };
            SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::Ground,project,scale);
            painter.setPen(QPen(QColor("#bac7d7"),1));painter.setBrush(QColor("#42586e"));
            painter.drawEllipse(QPointF(120,119),4,5);painter.drawRoundedRect(QRectF(115,124,10,11),2,2);
            const auto nose=project(QPointF(std::cos(heading)*0.55,std::sin(heading)*0.55));
            painter.drawLine(QPointF(120,127),nose-QPointF(0,6));
            SkillEffectPainter::DrawEvent(painter,event,1120,SkillEffectLayer::AboveActors,project,scale);
            painter.setPen(QColor("#e0e9f2"));
            painter.drawText(QRect(9,5,cellWidth-18,18),QString::fromLatin1(jobs[characterClass])+QStringLiteral(" / ")+QString::fromLatin1(recipes[characterClass*4+slot]));
            painter.setPen(QColor("#a3bed6"));painter.drawText(QRect(9,24,cellWidth-18,17),
                QStringLiteral("%1 deg  |  L%2").arg(direction*360/divisions).arg(level));
            painter.setPen(QColor("#33485e"));painter.setBrush(Qt::NoBrush);painter.drawRect(QRect(0,0,cellWidth-1,cellHeight-1));
            painter.restore();
            rows.push_back(QJsonObject{{QStringLiteral("file"),file},{QStringLiteral("class"),characterClass},
                {QStringLiteral("slot"),slot},{QStringLiteral("level"),level},{QStringLiteral("headingRadians"),heading},
                {QStringLiteral("cameraYawRadians"),yaw},{QStringLiteral("cameraTilt"),tilt},
                {QStringLiteral("cellX"),cell.x()},{QStringLiteral("cellY"),cell.y()},
                {QStringLiteral("cellWidth"),cellWidth},{QStringLiteral("cellHeight"),cellHeight}});
        };
        QImage eight(8*cellWidth,4*cellHeight,QImage::Format_ARGB32_Premultiplied);eight.fill(Qt::transparent);
        QPainter eightPainter(&eight);eightPainter.setRenderHint(QPainter::Antialiasing);
        for(int characterClass=0;characterClass<4;++characterClass) for(int direction=0;direction<8;++direction)
            paintCell(eightPainter,QRect(direction*cellWidth,characterClass*cellHeight,cellWidth,cellHeight),
                      characterClass,characterClass==2?1:0,direction,8,QStringLiteral("skill-facing-eight-directions.png"));
        eightPainter.end();
        QImage sixteen(4*cellWidth,16*cellHeight,QImage::Format_ARGB32_Premultiplied);sixteen.fill(Qt::transparent);
        QPainter sixteenPainter(&sixteen);sixteenPainter.setRenderHint(QPainter::Antialiasing);
        for(int skill=0;skill<16;++skill) for(int direction=0;direction<4;++direction)
            paintCell(sixteenPainter,QRect(direction*cellWidth,skill*cellHeight,cellWidth,cellHeight),
                      skill/4,skill%4,direction,4,QStringLiteral("skill-facing-sixteen-recipes.png"));
        sixteenPainter.end();
        QVERIFY(!PaintedBounds(eight).isEmpty());QVERIFY(!PaintedBounds(sixteen).isEmpty());QCOMPARE(rows.size(),96);
        if(!destination.isEmpty()) {
            QDir directory(destination);QVERIFY(directory.mkpath(QStringLiteral(".")));
            QVERIFY(eight.save(directory.filePath(QStringLiteral("skill-facing-eight-directions.png"))));
            QVERIFY(sixteen.save(directory.filePath(QStringLiteral("skill-facing-sixteen-recipes.png"))));
            const QJsonObject manifest{{QStringLiteral("renderer"),QStringLiteral("Actual Qt SkillEffectPainter DrawEvent")},
                {QStringLiteral("scope"),QStringLiteral("Stored world facing and camera projection preview; no damage, range or live network inference")},
                {QStringLiteral("fixedTimeMs"),1120},{QStringLiteral("startedMs"),1000},
                {QStringLiteral("cellWidth"),cellWidth},{QStringLiteral("cellHeight"),cellHeight},{QStringLiteral("images"),rows}};
            QFile file(directory.filePath(QStringLiteral("skill-facing-render-manifest.json")));QVERIFY(file.open(QIODevice::WriteOnly));
            QVERIFY(file.write(QJsonDocument(manifest).toJson())>0);
        }
    }

    void fullWorldViewAcceptedMeteorArtifact()
    {
        SkillServer server;server.localLevel=1000;QVERIFY(server.listening);GameSession session;
        WorldView view(session);view.resize(1000,700);view.show();
        QVERIFY(session.login(server.Request(1)));QTRY_VERIFY(session.motionReady&&session.monsters.contains(MonsterId));
        QCOMPARE(session.local.level,uint16_t(1000));const auto hp=session.monsters[MonsterId].hp;
        session.skill(3,MonsterId,{55,50});QTRY_COMPARE(server.actions.size(),1);server.Ack(server.actions.front().castSeq,0);
        QTRY_COMPARE(Count(session,SkillEffectPhase::Impact),std::size_t(1));QTest::qWait(140);
        QImage withEffect(view.size(),QImage::Format_ARGB32_Premultiplied);withEffect.fill(Qt::transparent);view.render(&withEffect);
        session.skillEffects.Clear();
        QImage withoutEffect(view.size(),QImage::Format_ARGB32_Premultiplied);withoutEffect.fill(Qt::transparent);view.render(&withoutEffect);
        QVERIFY(withEffect!=withoutEffect);QCOMPARE(session.monsters[MonsterId].hp,hp);QCOMPARE(session.local.hp,100);
        const auto target=view.projectWorld(session.monsters[MonsterId].position).toPoint();
        const auto region=QRect(target.x()-130,target.y()-240,260,170).intersected(withEffect.rect());
        int changed=0;
        for(int y=region.top();y<=region.bottom();++y) for(int x=region.left();x<=region.right();++x)
            if(withEffect.pixel(x,y)!=withoutEffect.pixel(x,y)) ++changed;
        QVERIFY2(changed>20,"Accepted Meteor must change pixels above the target, outside actor/name/HP regions");
        const auto destination=qEnvironmentVariable("MMO_QT_SKILL_EFFECTS_ARTIFACT_DIR");
        if(!destination.isEmpty()) {
            QDir directory(destination);QVERIFY(directory.mkpath(QStringLiteral(".")));
            QVERIFY(withEffect.save(directory.filePath(QStringLiteral("worldview-mage-level1000-accepted-meteor.png"))));
            QVERIFY(withoutEffect.save(directory.filePath(QStringLiteral("worldview-mage-level1000-without-effects.png"))));
        }
        session.logout();
    }
};
QTEST_MAIN(SkillEffectsTests)
#include "qt_skill_effects_tests.moc"
