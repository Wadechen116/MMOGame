#include "GameSession.h"
#include <ClientReleaseRules.h>
#include <QTcpServer>
#include <QPointer>
#include <QtTest>
#include <cstring>
using namespace mmo::qtclient;
namespace {
class Peer : public QObject {
public:
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray input;
    QList<PacketType> frames;
    QList<QByteArray> bodies;
    Peer() {
        listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket=listener.nextPendingConnection(); input.clear();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                input+=socket->readAll();
                while (input.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{}; std::memcpy(&h,input.constData(),sizeof h);
                    if (h.size>4096) { socket->abort(); return; }
                    if (input.size()<qsizetype(sizeof h)+h.size) return;
                    frames.append(h.type); bodies.append(input.mid(sizeof h,h.size));
                    input.remove(0,qsizetype(sizeof h)+h.size);
                }
            });
        });
    }
    void send(PacketType type,const QByteArray& body) {
        const PacketHeader h{type,uint32_t(body.size())};
        socket->write(QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+body);
    }
    void result(uint8_t code=0,uint32_t release=ClientReleaseRules::kReleaseProtocolVersion,
                uint32_t build=ClientReleaseRules::kClientBuildId) {
        ClientReleaseRules::ResultBytes bytes{};
        bytes[0]=code; ClientReleaseRules::detail::Write32(bytes.data()+1,release);
        ClientReleaseRules::detail::Write32(bytes.data()+5,build);
        send(PacketType::S2C_HelloResult,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size())));
    }
};
LoginRequest loginFor(Peer& peer,bool registration=false) {
    LoginRequest r; r.host=QStringLiteral("127.0.0.1"); r.port=peer.listener.serverPort();
    r.username=QStringLiteral("hello_user"); r.password=QStringLiteral("secret123");
    r.character=QStringLiteral("HelloHero"); r.createAccount=registration; return r;
}
}
class ReleaseHelloTests : public QObject {
    Q_OBJECT
private slots:
    void exactAcceptance_data() { QTest::addColumn<bool>("registration"); QTest::newRow("login")<<false; QTest::newRow("register")<<true; }
    void exactAcceptance() {
        QFETCH(bool,registration); Peer peer; GameSession session;
        QVERIFY(session.login(loginFor(peer,registration))); QTRY_COMPARE(peer.frames.size(),1);
        QCOMPARE(peer.frames.front(),PacketType::C2S_ClientHello);
        C2S_ClientHello hello{}; QVERIFY(ClientReleaseRules::DecodeHello(peer.bodies.front().constData(),size_t(peer.bodies.front().size()),hello));
        QCOMPARE(ClientReleaseRules::Classify(hello),ClientHelloResultCode::Ok);
        session.heartbeat(); QTest::qWait(100); QCOMPARE(peer.frames.size(),1);
        peer.result(); QTRY_COMPARE(peer.frames.size(),2);
        QCOMPARE(peer.frames.at(1),registration?PacketType::C2S_Register:PacketType::C2S_Login);
        session.logout();
    }
    void refusal_data() {
        QTest::addColumn<int>("code"); QTest::addColumn<uint>("release"); QTest::addColumn<uint>("build");
        constexpr uint release = ClientReleaseRules::kReleaseProtocolVersion;
        constexpr uint build = ClientReleaseRules::kClientBuildId;
        QTest::newRow("update")<<1<<release<<build; QTest::newRow("malformed")<<2<<release<<build;
        QTest::newRow("false-ok-release")<<0<<(release+1)<<build;
        QTest::newRow("false-ok-build")<<0<<release<<(build+1);
        if constexpr (build > 1) QTest::newRow("old-build")<<0<<release<<(build-1);
        else QTest::newRow("newer-build")<<0<<release<<(build+2);
        QTest::newRow("zero-release")<<0<<0u<<build; QTest::newRow("zero-build")<<0<<release<<0u;
        QTest::newRow("unknown-status")<<3<<release<<build;
    }
    void refusal() {
        QFETCH(int,code); QFETCH(uint,release); QFETCH(uint,build);
        Peer peer; GameSession session; int errors=0; session.error=[&](const QString&){++errors;};
        QVERIFY(session.login(loginFor(peer))); QTRY_COMPARE(peer.frames.size(),1);
        peer.result(uint8_t(code),release,build); QTRY_VERIFY(!session.busy && !session.wire.isConnected());
        QVERIFY(errors>0); session.heartbeat(); session.logout(); QTest::qWait(50); QCOMPARE(peer.frames.size(),1);
    }
    void invalidFrame_data() {
        QTest::addColumn<int>("kind"); QTest::newRow("short")<<0; QTest::newRow("long")<<1; QTest::newRow("early-login")<<2;
    }
    void invalidFrame() {
        QFETCH(int,kind); Peer peer; GameSession session;
        QVERIFY(session.login(loginFor(peer))); QTRY_COMPARE(peer.frames.size(),1);
        if (kind<2) peer.send(PacketType::S2C_HelloResult,QByteArray(kind==0?8:10,'\1'));
        else peer.send(PacketType::S2C_LoginResult,QByteArray(sizeof(S2C_LoginResult),'\0'));
        QTRY_VERIFY(!session.busy && !session.wire.isConnected()); QCOMPARE(peer.frames.size(),1);
    }
    void deadlineAndReconnect() {
        Peer peer; GameSession session;
        QVERIFY(session.login(loginFor(peer))); QTRY_COMPARE(peer.frames.size(),1);
        QTRY_VERIFY_WITH_TIMEOUT(!session.busy && !session.wire.isConnected(),6500);
        QCOMPARE(peer.frames.size(),1);
        QVERIFY(session.login(loginFor(peer))); QTRY_COMPARE(peer.frames.size(),2);
        QCOMPARE(peer.frames.back(),PacketType::C2S_ClientHello);
        QTest::qWait(100); QCOMPARE(peer.frames.size(),2);
        peer.result(); QTRY_COMPARE(peer.frames.size(),3); QCOMPARE(peer.frames.back(),PacketType::C2S_Login);
        session.logout();
    }
    void logoutWhileAwaiting() {
        Peer peer; GameSession session; QVERIFY(session.login(loginFor(peer)));
        QTRY_COMPARE(peer.frames.size(),1); session.logout(); QTest::qWait(50);
        QCOMPARE(peer.frames.size(),1); QVERIFY(!session.wire.isConnected());
    }
    void duplicateReply() {
        Peer peer; GameSession session; QVERIFY(session.login(loginFor(peer)));
        QTRY_COMPARE(peer.frames.size(),1); peer.result(); QTRY_COMPARE(peer.frames.size(),2);
        peer.result(); QTRY_VERIFY(!session.busy && !session.wire.isConnected());
        QCOMPARE(peer.frames.size(),2);
    }
};
QTEST_GUILESS_MAIN(ReleaseHelloTests)
#include "qt_release_hello_tests.moc"
