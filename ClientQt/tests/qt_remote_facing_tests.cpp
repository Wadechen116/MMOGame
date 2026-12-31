#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "WorldView.h"
#include "AppFonts.h"
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <cmath>
#include <cstring>
using namespace mmo::qtclient;
namespace {
constexpr qreal Pi = 3.141592653589793;
template<class T> QByteArray frame(PacketType type,const T& value)
{
    const PacketHeader h{type,uint32_t(sizeof value)};
    return QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+QByteArray(reinterpret_cast<const char*>(&value),sizeof value);
}
QByteArray raw(PacketType type,const QByteArray& body)
{
    const PacketHeader h{type,uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+body;
}
class Peer : public QObject {
public:
    Peer() {
        listening=listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket=listener.nextPendingConnection(); incoming.clear();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                incoming+=socket->readAll();
                while (incoming.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{};
                    const auto inspected=PacketValidation::InspectClientPacket(incoming.constData(),size_t(incoming.size()),h);
                    if (inspected==PacketValidation::FrameStatus::Incomplete) return;
                    if (inspected==PacketValidation::FrameStatus::Invalid) { invalid=true; socket->abort(); return; }
                    const auto body=incoming.mid(sizeof h,h.size); incoming.remove(0,qsizetype(sizeof h)+h.size);
                    if (test::ReplyReleaseHello(socket,h.type,body)) continue;
                    if (h.type==PacketType::C2S_Login) {
                        S2C_LoginResult p{};p.success=1;p.accountId=42;send(PacketType::S2C_LoginResult,p);
                    } else if (h.type==PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
                        send(PacketType::S2C_MapData,S2C_MapData{7,100,100,0});
                        enter(42,{50,50});enter(77,{50,50});
                        send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,40,40,10,5});
                    } else if (h.type==PacketType::C2S_MotionCapabilities) {
                        send(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,90,3000});
                    } else if (h.type==PacketType::C2S_Heartbeat) socket->write(raw(PacketType::S2C_HeartbeatAck,body));
                }
            });
        });
    }
    template<class T> void send(PacketType type,const T& p) { socket->write(frame(type,p)); }
    void enter(uint32_t id,QPointF point) {
        S2C_PlayerEnter p{};p.playerId=id;p.level=1;p.x=float(point.x());p.y=float(point.y());
        const char* name=id==42?"Self":"Remote";std::memcpy(p.name,name,std::strlen(name));send(PacketType::S2C_PlayerEnter,p);
    }
    void snapshot(uint32_t tick,QPointF point,uint16_t index=0,uint16_t parts=1,bool populated=true,bool keyframe=false) {
        const S2C_WorldSnapshot h{tick,uint16_t(populated?1:0),uint8_t(keyframe?1:0),index,parts};
        QByteArray body(reinterpret_cast<const char*>(&h),sizeof h);
        if (populated) {
            // Wire has cardinal direction; this optional consumer deliberately
            // preserves current displacement-derived visual semantics.
            const MotionEntity p{77,1,int32_t(point.x()*64),int32_t(point.y()*64),3,1};
            body.append(reinterpret_cast<const char*>(&p),sizeof p);
        }
        socket->write(raw(PacketType::S2C_WorldSnapshot,body));
    }
    quint16 port() const { return listener.serverPort(); }
    QTcpServer listener;QPointer<QTcpSocket> socket;QByteArray incoming;bool listening=false,invalid=false;
};
LoginRequest credentials(quint16 port,bool enabled) {
    LoginRequest r;r.port=port;r.username=QStringLiteral("heading_user");r.password=QStringLiteral("fixture123");r.character=QStringLiteral("FacingHero");r.interpolateRemoteFacing=enabled;return r;
}
qreal heading(const GameSession& s,uint64_t current) { return s.presentedRemoteFacingAt(77,s.players.value(77).direction,current); }
}
class RemoteFacingTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void defaultUsesImmediateLegacyCardinal() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),false)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(106,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        const uint64_t instant=0;QCOMPARE(heading(s,instant),qreal(0));
        const auto point=s.presentedPositionAt(1,77,{51,50},instant);QVERIFY(point.x()>=50 && point.x()<=51);
        QCOMPARE(s.presentedRemoteFacingAt(42,0,instant),qreal(-Pi/2));QVERIFY(!p.invalid);
    }
    void optInSharesPositionTimelineAndIdleHolds() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(106,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        const uint64_t instant=0;const auto point=s.presentedPositionAt(1,77,{51,50},instant);
        QVERIFY(point.x()>50 && point.x()<51);QVERIFY(std::abs(heading(s,instant)-(1-(point.x()-50))*Pi/2)<0.00006);
        // Repeated sampling at one frame instant never advances either track.
        QCOMPARE(s.presentedPositionAt(1,77,{51,50},instant),point);const auto held=heading(s,instant);QCOMPARE(heading(s,instant),held);
        p.send(PacketType::S2C_PlayerMove,S2C_PlayerMove{77,51,50,2});p.snapshot(112,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(3));
        QCOMPARE(heading(s,s.now()+1000),qreal(0));QVERIFY(!p.invalid);
    }
    void incompleteAndStaleSnapshotsCannotTurn() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(106,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        const uint64_t instant=0;const auto before=heading(s,instant);const auto point=s.presentedPositionAt(1,77,{51,50},instant);
        p.snapshot(112,{51,49},0,2);QTest::qWait(20);QCOMPARE(s.motionSnapshots,uint64_t(2));
        QCOMPARE(heading(s,instant),before);QCOMPARE(s.presentedPositionAt(1,77,{51,50},instant),point);
        p.snapshot(112,{},1,2,false);QTRY_COMPARE(s.motionSnapshots,uint64_t(3));
        p.snapshot(111,{50,49});QTest::qWait(20);QCOMPARE(s.motionSnapshots,uint64_t(3));
        const uint64_t after=0;const auto at=s.presentedPositionAt(1,77,{51,49},after);
        QVERIFY(std::abs(heading(s,after)+(50-at.y())*Pi/2)<0.00006);QVERIFY(!p.invalid);
    }
    void relocationAndLargeGapResetBothHistories() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(103,{51,50});p.snapshot(106,{60,60});QTRY_COMPARE(s.motionSnapshots,uint64_t(3));
        QCOMPARE(s.presentedPositionAt(1,77,{1,1},0),QPointF(60,60));QCOMPARE(heading(s,0),qreal(Pi/2));
        p.snapshot(169,{61,60});QTRY_COMPARE(s.motionSnapshots,uint64_t(4));
        QCOMPARE(s.presentedPositionAt(1,77,{1,1},0),QPointF(61,60));QCOMPARE(heading(s,0),qreal(0));
    }
    void leaveReentryAndKeyframeOmissionRetirePose() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(103,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        p.send(PacketType::S2C_PlayerLeave,S2C_PlayerLeave{77});QTRY_VERIFY(!s.players.contains(77));
        QCOMPARE(s.presentedRemoteFacingAt(77,2,s.now()),qreal(Pi));
        p.enter(77,{45,45});p.snapshot(106,{45,45});QTRY_COMPARE(s.motionSnapshots,uint64_t(3));
        QCOMPARE(s.presentedPositionAt(1,77,{1,1},0),QPointF(45,45));QCOMPARE(heading(s,0),qreal(Pi/2));
        p.snapshot(109,{},0,1,false,true);QTRY_COMPARE(s.motionSnapshots,uint64_t(4));
        QVERIFY(s.players.contains(77)); // Existing metadata behavior stays unchanged.
        QCOMPARE(s.presentedPositionAt(1,77,{71,72},s.now()),QPointF(71,72));
        QCOMPARE(s.presentedRemoteFacingAt(77,2,s.now()),qreal(Pi));
    }
    void remoteRespawnRetiresOldPose() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(103,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        p.send(PacketType::S2C_PlayerRespawn,S2C_PlayerRespawn{77,40,40,100,100,40,40});QTRY_COMPARE(s.players.value(77).position,QPointF(40,40));
        QCOMPARE(s.presentedPositionAt(1,77,{40,40},s.now()),QPointF(40,40));
        p.snapshot(106,{40,40});QTRY_COMPARE(s.motionSnapshots,uint64_t(3));QCOMPARE(s.presentedPositionAt(1,77,{1,1},0),QPointF(40,40));
    }
    void mapChangeAndSelfRespawnClearTimeline() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(103,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        p.send(PacketType::S2C_MapData,S2C_MapData{8,100,100,0});QTRY_COMPARE(s.mapId,uint32_t(8));
        QCOMPARE(s.presentedPositionAt(1,77,{71,72},s.now()),QPointF(71,72));QCOMPARE(s.presentedRemoteFacingAt(77,2,s.now()),qreal(Pi));
        p.snapshot(106,{52,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(3));
        p.send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,0,100,40,40,10,5});
        p.send(PacketType::S2C_PlayerRespawn,S2C_PlayerRespawn{42,46,46,100,100,40,40});QTRY_COMPARE(s.local.position,QPointF(46,46));
        QCOMPARE(s.presentedPositionAt(1,77,{71,72},s.now()),QPointF(71,72));
        p.snapshot(109,{53,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(4));QCOMPARE(s.presentedPositionAt(1,77,{1,1},0),QPointF(53,50));
    }
    void disconnectNewLoginStartsFresh() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(103,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        p.socket->disconnectFromHost();QTRY_VERIFY(!s.inGame);QCOMPARE(s.presentedRemoteFacingAt(77,2,s.now()),qreal(Pi));
        QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{44,44});QTRY_COMPARE(s.motionSnapshots,uint64_t(1));QCOMPARE(s.presentedPositionAt(1,77,{1,1},0),QPointF(44,44));
    }
    void windowPropagatesFlagWithoutTurningLocalPlayer() {
        Peer p;QVERIFY(p.listening);GameWindow w;w.setLoginRequest(credentials(p.port(),true));w.show();w.startLogin();auto& s=w.session();
        QTRY_VERIFY(s.motionReady && s.players.contains(77));
        auto* view=static_cast<WorldView*>(w.findChild<QWidget*>(QStringLiteral("worldView")));QVERIFY(view);QTest::qWait(80);const auto local=view->facingAngle();
        p.snapshot(100,{50,50});p.snapshot(106,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        const uint64_t instant=0;const auto point=s.presentedPositionAt(1,77,{51,50},instant);
        QVERIFY(std::abs(heading(s,instant)-(1-(point.x()-50))*Pi/2)<0.00006);QTest::qWait(50);QCOMPARE(view->facingAngle(),local);
    }
    void invalidSnapshotClearsPresentation() {
        Peer p;QVERIFY(p.listening);GameSession s;QVERIFY(s.login(credentials(p.port(),true)));QTRY_VERIFY(s.motionReady && s.players.contains(77));
        p.snapshot(100,{50,50});p.snapshot(103,{51,50});QTRY_COMPARE(s.motionSnapshots,uint64_t(2));
        const S2C_WorldSnapshot malformed{106,1,0,0,1};p.socket->write(raw(PacketType::S2C_WorldSnapshot,QByteArray(reinterpret_cast<const char*>(&malformed),sizeof malformed)));
        QTRY_VERIFY(!s.inGame);QCOMPARE(s.presentedRemoteFacingAt(77,2,s.now()),qreal(Pi));
    }
};
QTEST_MAIN(RemoteFacingTests)
#include "qt_remote_facing_tests.moc"
