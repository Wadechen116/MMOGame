#include "GameSession.h"
#include <QElapsedTimer>
#include <QLineF>
#include <QtTest>
#include <QUuid>
#include <cmath>

using namespace mmo::qtclient;

namespace {
LoginRequest credentials(quint16 port,const QString& suffix,const QString& label)
{
    LoginRequest request;
    request.port = port; request.username = label+suffix;
    request.password = QStringLiteral("fixture_")+suffix;
    request.email = QStringLiteral("follow@example.invalid");
    request.character = QStringLiteral("Pc")+label+suffix;
    request.createAccount = true; request.partyVersion = 2;
    return request;
}
struct Trace {
    uint32_t sync = 0;
    uint64_t rejected = 0;
};
void observe(GameSession& session,Trace& trace)
{
    const auto receive = session.wire.packet;
    session.wire.packet = [receive,&trace](PacketType type,const QByteArray& bytes) {
        receive(type,bytes);
        if (type == PacketType::S2C_SelfAck && bytes.size() == qsizetype(sizeof(S2C_SelfAck))) {
            S2C_SelfAck ack{}; std::memcpy(&ack,bytes.constData(),sizeof ack);
            if (ack.flags & 2u) ++trace.rejected;
        }
        if (type == PacketType::S2C_TimeSync && bytes.size() == qsizetype(sizeof(S2C_TimeSync))) {
            S2C_TimeSync result{}; std::memcpy(&result,bytes.constData(),sizeof result);
            trace.sync = result.clientTimeMs;
        }
    };
}
bool barrier(GameSession& session,Trace& trace,uint32_t marker)
{
    if (!session.wire.send(PacketType::C2S_TimeSync,C2S_TimeSync{marker})) return false;
    QElapsedTimer deadline; deadline.start();
    while (trace.sync != marker && deadline.elapsed() < 3000) QTest::qWait(5);
    return trace.sync == marker;
}
bool walk(GameSession& session,QPointF destination)
{
    QElapsedTimer deadline; deadline.start();
    while (session.inGame && QLineF(session.local.position,destination).length() > 0.12 && deadline.elapsed() < 6000) {
        const auto origin = session.movementOrigin();
        const double dx = destination.x()-origin.x(),dy = destination.y()-origin.y();
        const double length = std::hypot(dx,dy);
        if (length > 0.001) {
            const double step = std::min(0.08,length);
            const uint8_t direction = std::abs(dx) > std::abs(dy) ? uint8_t(dx < 0 ? 2 : 3) : uint8_t(dy < 0 ? 0 : 1);
            session.move(origin+QPointF(dx*step/length,dy*step/length),direction);
        }
        QTest::qWait(40);
    }
    return session.inGame && QLineF(session.local.position,destination).length() <= 0.12;
}
}

// The Python wrapper owns the SQLite server and port. Every membership, AOI
// position and movement acknowledgement here comes from that real server.
class FollowProcessTests : public QObject {
    Q_OBJECT
private slots:
    void sameMapFollowLifecycle()
    {
        bool configured = false;
        const auto port = qEnvironmentVariable("MMO_QT_FOLLOW_PORT").toUInt(&configured);
        if (!configured) QSKIP("Owned real-server fixture is not configured.");
        QVERIFY(port > 0 && port <= 65535 && port != 19001);
        const auto suffix = QUuid::createUuid().toString(QUuid::Id128).left(8);
        Trace aTrace,bTrace;
        GameSession a,b;
        observe(a,aTrace); observe(b,bTrace);
        int errors = 0;
        a.error = b.error = [&errors](const QString&) { ++errors; };
        QVERIFY(a.login(credentials(quint16(port),suffix,QStringLiteral("fa"))));
        QVERIFY(b.login(credentials(quint16(port),suffix,QStringLiteral("fb"))));
        QTRY_VERIFY_WITH_TIMEOUT(a.inGame && b.inGame && a.partyVitalsReady && b.partyVitalsReady &&
                                a.motionReady && b.motionReady && a.local.hp > 0 && b.local.hp > 0,15000);
        QVERIFY(a.sessionId && b.sessionId && a.sessionId != b.sessionId);
        QCOMPARE(a.mapId,b.mapId); QVERIFY(a.mapId != 0);
        QVERIFY(a.createParty()); QTRY_VERIFY_WITH_TIMEOUT(a.party.id != 0,5000);
        const auto party = a.party.id;
        QVERIFY(a.inviteParty(b.sessionId)); QTRY_VERIFY_WITH_TIMEOUT(b.partyInvitation.id != 0,5000);
        QVERIFY(b.respondParty(true));
        QTRY_VERIFY_WITH_TIMEOUT(a.party.id == party && b.party.id == party && a.party.members.size() == 2 &&
                                b.party.members.size() == 2 && a.partyVitalsReady && b.partyVitalsReady,5000);
        QCOMPARE(b.party.leader,a.sessionId); QVERIFY(b.party.leader != b.sessionId);
        QTRY_VERIFY_WITH_TIMEOUT(a.canFollowParty(b.sessionId) && b.canFollowParty(a.sessionId),5000);

        // Set up a real separation using normal, paced user movement. No DB
        // teleport or synthetic PlayerMove/WorldSnapshot is injected.
        const auto destination = a.local.position+QPointF(4,0);
        QVERIFY(walk(a,destination));
        QTRY_VERIFY_WITH_TIMEOUT(b.players.contains(a.sessionId) &&
                                QLineF(b.players[a.sessionId].position,a.local.position).length() < 0.2,5000);
        QVERIFY(QLineF(a.local.position,b.local.position).length() > 3.5);
        const auto bOrigin = b.local.position;
        const auto beforeFollow = b.motionAcks;
        QVERIFY(b.followParty(a.sessionId));
        QTRY_VERIFY_WITH_TIMEOUT(b.motionAcks > beforeFollow && QLineF(bOrigin,b.local.position).length() > 0.2,5000);
        QTRY_VERIFY_WITH_TIMEOUT(QLineF(a.local.position,b.local.position).length() <= 1.65,6000);
        QCOMPARE(b.followTarget(),a.sessionId);
        QVERIFY(barrier(b,bTrace,1000001)); QTest::qWait(250);
        const auto nearbyAcks = b.motionAcks;
        QTest::qWait(300); QCOMPARE(b.motionAcks,nearbyAcks);
        const auto stoppedGap = QLineF(a.local.position,b.local.position).length();
        QVERIFY(stoppedGap >= 1.35 && stoppedGap <= 1.65);

        // A manual intent stops only that session. A fresh barrier plus a quiet
        // window drains the preceding accepted input before checking for more.
        b.move(b.movementOrigin()+QPointF(0,0.08),1);
        QCOMPARE(b.followTarget(),uint32_t(0));
        QVERIFY(barrier(b,bTrace,1000002)); QTest::qWait(250);
        const auto manualAcks = b.motionAcks;
        const auto manualPosition = b.local.position;
        QTest::qWait(300); QCOMPARE(b.motionAcks,manualAcks);
        QVERIFY(QLineF(manualPosition,b.local.position).length() < 0.02);

        QVERIFY(a.followParty(b.sessionId)); QVERIFY(b.followParty(a.sessionId));
        QCOMPARE(a.followTarget(),b.sessionId); QCOMPARE(b.followTarget(),a.sessionId);
        b.stopFollowing(); QCOMPARE(b.followTarget(),uint32_t(0)); QCOMPARE(a.followTarget(),b.sessionId);
        const auto aBeforePeerWalk = a.motionAcks;
        QVERIFY(walk(b,b.local.position+QPointF(0,2)));
        QTRY_VERIFY_WITH_TIMEOUT(a.motionAcks > aBeforePeerWalk,5000);
        QCOMPARE(a.followTarget(),b.sessionId); QCOMPARE(b.followTarget(),uint32_t(0));

        QVERIFY(b.leaveParty());
        QTRY_VERIFY_WITH_TIMEOUT(!b.party.id && a.party.id == party && a.party.members.size() == 1 &&
                                a.followTarget() == 0 && b.followTarget() == 0,5000);
        QVERIFY(barrier(a,aTrace,1000003)); QTest::qWait(250);
        const auto afterLeave = a.motionAcks;
        const auto afterLeavePosition = a.local.position;
        QTest::qWait(300); QCOMPARE(a.motionAcks,afterLeave);
        QVERIFY(QLineF(afterLeavePosition,a.local.position).length() < 0.02);
        QVERIFY(!a.canFollowParty(b.sessionId));
        QCOMPARE(aTrace.rejected,uint64_t(0)); QCOMPARE(bTrace.rejected,uint64_t(0)); QCOMPARE(errors,0);
        QVERIFY(a.leaveParty()); QTRY_VERIFY(!a.party.id);
        a.logout(); b.logout();
        QVERIFY(!a.inGame && !b.inGame && !a.followTarget() && !b.followTarget());
    }
};

QTEST_MAIN(FollowProcessTests)
#include "qt_follow_process_tests.moc"
