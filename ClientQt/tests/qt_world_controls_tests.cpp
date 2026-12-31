#include "WorldView.h"
#include "AppFonts.h"
#include <QApplication>
#include <QKeyEvent>
#include <QLineF>
#include <QFocusEvent>
#include <QImage>
#include <QMouseEvent>
#include <QTcpServer>
#include <QTcpSocket>
#include <QWheelEvent>
#include <QtTest>
#include <cmath>
#include <cstring>
using namespace mmo::qtclient;
namespace {
void scene(GameSession& s) {
    s.inGame=true; s.sessionId=17; s.local.id=17; s.local.hp=100; s.local.maxHp=100;
    s.local.position={50,50}; s.local.name=QStringLiteral("Original Knight");
    Monster m; m.id=5; m.type=1; m.position={54,52}; m.hp=60; m.maxHp=80;s.monsters.insert(m.id,m);
}
void drag(WorldView& v,QPoint from,QPoint to) {
    QTest::mousePress(&v,Qt::RightButton,Qt::NoModifier,from);
    QMouseEvent move(QEvent::MouseMove,QPointF(to),QPointF(v.mapToGlobal(to)),Qt::NoButton,Qt::RightButton,Qt::NoModifier);
    QApplication::sendEvent(&v,&move);QTest::mouseRelease(&v,Qt::RightButton,Qt::NoModifier,to);
}
void wheel(WorldView& v,int delta) {
    const QPointF p(v.rect().center());QWheelEvent e(p,QPointF(v.mapToGlobal(p.toPoint())),QPoint(),QPoint(0,delta),Qt::NoButton,Qt::NoModifier,Qt::NoScrollPhase,false);QApplication::sendEvent(&v,&e);
}
}
class WorldControlsTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void projectionRoundtripAndYaw() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();
        const QList<QPointF> points{{50,50},{42.1,57.2},{58.2,41.5},{0.5,99.5}};
        for(int turn=0;turn<4;++turn) {
            for(const auto& p:points) QVERIFY(QLineF(p,v.unprojectScreen(v.projectWorld(p))).length()<1e-7);
            const auto old=v.cameraYaw();drag(v,{350,250},{450,250});QVERIFY(std::abs(v.cameraYaw()-old)>0.01);wheel(v,120);
        }
        QVERIFY(!v.hasMoveDestination());QCOMPARE(v.selectedMonster(),uint32_t(0));
    }
    void cameraTiltBoundsKeepInverseProjection() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();
        const QList<QPointF> points{{50,50},{42.1,57.2},{58.2,41.5},{0.5,99.5}};
        drag(v,{350,250},{410,-3000});QCOMPARE(v.cameraTilt(),qreal(0.45));
        for(const auto& p:points) QVERIFY(QLineF(p,v.unprojectScreen(v.projectWorld(p))).length()<1e-7);
        drag(v,{350,250},{470,3500});QCOMPARE(v.cameraTilt(),qreal(0.85));
        for(const auto& p:points) QVERIFY(QLineF(p,v.unprojectScreen(v.projectWorld(p))).length()<1e-7);
        QVERIFY(!v.hasMoveDestination());
    }
    void focusOutPreservesCombatTargetButStopsMovement() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();
        QTest::mouseClick(&v,Qt::LeftButton,Qt::NoModifier,v.projectWorld(s.monsters[5].position).toPoint());
        QCOMPARE(v.selectedMonster(),uint32_t(5));
        QTest::keyPress(&v,Qt::Key_W);QTest::qWait(70);
        QFocusEvent focus(QEvent::FocusOut);QApplication::sendEvent(&v,&focus);
        QCOMPARE(v.selectedMonster(),uint32_t(5));QVERIFY(!v.hasMoveDestination());
        QTest::qWait(70);QCOMPARE(v.selectedMonster(),uint32_t(5));QVERIFY(!v.hasMoveDestination());
        QTest::keyRelease(&v,Qt::Key_W);
    }
    void runWalkToggleAndHeldRepeat() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();
        const bool initial=v.isRunning();QTest::keyClick(&v,Qt::Key_R);QCOMPARE(v.isRunning(),!initial);
        QKeyEvent repeat(QEvent::KeyPress,Qt::Key_R,Qt::NoModifier,QString(),true);QApplication::sendEvent(&v,&repeat);
        QCOMPARE(v.isRunning(),!initial);QTest::keyClick(&v,Qt::Key_R);QCOMPARE(v.isRunning(),initial);
    }
    void clickKeyboardFocusAndDeath() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();const auto target=v.projectWorld({45,52}).toPoint();
        QTest::mouseClick(&v,Qt::LeftButton,Qt::NoModifier,target);QVERIFY(v.hasMoveDestination());
        QTest::keyPress(&v,Qt::Key_W);QTest::qWait(70);QVERIFY(!v.hasMoveDestination());QTest::keyRelease(&v,Qt::Key_W);
        QTest::mouseClick(&v,Qt::LeftButton,Qt::NoModifier,target);QVERIFY(v.hasMoveDestination());
        QFocusEvent focus(QEvent::FocusOut);QApplication::sendEvent(&v,&focus);QVERIFY(!v.hasMoveDestination());
        QTest::mouseClick(&v,Qt::LeftButton,Qt::NoModifier,target);QVERIFY(v.hasMoveDestination());
        s.local.hp=0;QTest::qWait(75);QVERIFY(!v.hasMoveDestination());
        const bool running=v.isRunning();QTest::keyClick(&v,Qt::Key_R);QCOMPARE(v.isRunning(),running);
    }
    void projectedMonsterSelection() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();
        for(int i=0;i<3;++i) {
            QTest::mouseClick(&v,Qt::LeftButton,Qt::NoModifier,v.projectWorld(s.monsters[5].position).toPoint());
            QCOMPARE(v.selectedMonster(),uint32_t(5));QVERIFY(!v.hasMoveDestination());drag(v,{250,280},{370,280});wheel(v,120);
        }
    }
    void cameraRelativeMovementPacketsBounded() {
        QTcpServer server;QVERIFY(server.listen(QHostAddress::LocalHost,0));GameSession s;
        s.wire.connected=[]{};s.wire.open(QStringLiteral("127.0.0.1"),server.serverPort());
        QTRY_VERIFY(server.hasPendingConnections());auto* peer=server.nextPendingConnection();QTRY_VERIFY(s.wire.isConnected());
        scene(s);WorldView v(s);v.resize(900,650);v.show();drag(v,{250,250},{460,250});
        const auto origin=v.projectWorld(s.local.position);QTest::keyPress(&v,Qt::Key_W);QTest::qWait(180);QTest::keyRelease(&v,Qt::Key_W);
        QTRY_VERIFY(peer->bytesAvailable()>0);QByteArray bytes=peer->readAll();int moves=0;
        while(bytes.size()>=int(sizeof(PacketHeader))) {
            PacketHeader h{};std::memcpy(&h,bytes.constData(),sizeof h);if(bytes.size()<int(sizeof h+h.size))break;
            if(h.type==PacketType::C2S_Move) {
                QCOMPARE(h.size,uint32_t(sizeof(C2S_Move)));C2S_Move m{};std::memcpy(&m,bytes.constData()+sizeof h,sizeof m);
                const QPointF p(m.x,m.y);QVERIFY(QLineF(s.local.position,p).length()<=double(PLAYER_MOVE_SPEED)*0.1001);
                const auto projected=v.projectWorld(p)-origin;QVERIFY(std::abs(projected.x())<0.01);QVERIFY(projected.y()<0);++moves;
            }
            bytes.remove(0,int(sizeof h+h.size));
        }
        QVERIFY(moves>0);s.wire.close();
    }
    void localPlayerParticipatesInDepthInsteadOfAlwaysLast() {
        GameSession s; scene(s); s.monsters.clear();
        Player remote = s.local; remote.id = 18; remote.name.clear();
        s.local.name.clear(); s.players.insert(remote.id,remote);
        // Even if an accidental local copy exists, it must not draw twice.
        Player duplicate = s.local; duplicate.name.clear(); s.players.insert(s.sessionId,duplicate);
        WorldView v(s); v.resize(900,650); v.show();
        QImage image(v.size(),QImage::Format_ARGB32); image.fill(Qt::transparent); v.render(&image);
        const auto foot = v.projectWorld(s.local.position).toPoint();
        const auto armor = image.pixelColor(foot+QPoint(0,-18));
        QVERIFY2(armor.red()>armor.green(),"same-foot larger-ID remote armor must cover local armor");
        s.players.remove(18); image.fill(Qt::transparent); v.render(&image);
        const auto localArmor = image.pixelColor(foot+QPoint(0,-18));
        QVERIFY2(localArmor.green()>localArmor.red(),"local armor remains visible without the front actor");
    }
    void explicitPresentationInstantKeepsLegacyFallbacks() {
        GameSession s; scene(s);
        const uint64_t instant = s.now();
        QCOMPARE(s.presentedPositionAt(1,s.sessionId,s.local.position,instant),s.local.position);
        QCOMPARE(s.presentedPositionAt(2,5,s.monsters[5].position,instant),s.monsters[5].position);
        s.motionReady=true; // no accepted snapshot/track: still the supplied fallback
        QCOMPARE(s.presentedPositionAt(2,5,{22,23},instant),QPointF(22,23));
        s.local.hp=0;
        QCOMPARE(s.presentedPositionAt(1,s.sessionId,{24,25},instant),QPointF(24,25));
    }
    void renderedOriginalCharacterAndScene() {
        GameSession s;scene(s);WorldView v(s);v.resize(900,650);v.show();drag(v,{350,300},{470,250});QTest::qWait(30);
        QImage image(v.size(),QImage::Format_ARGB32);image.fill(Qt::transparent);v.render(&image);
        int colorful=0;const QPoint center=v.projectWorld(s.local.position).toPoint();
        for(int y=center.y()-52;y<center.y()+18;++y)for(int x=center.x()-28;x<center.x()+28;++x) {
            const auto c=image.pixelColor(x,y);if(c.blue()>c.red()+15 && c.green()>100)++colorful;
        }
        QVERIFY2(colorful>10,"Visible original player must be rendered above terrain");
        const QString path=qEnvironmentVariable("MMO_CONTROL_RENDER");if(!path.isEmpty())QVERIFY(image.save(path));
    }
};
QTEST_MAIN(WorldControlsTests)
#include "qt_world_controls_tests.moc"
