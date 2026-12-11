#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "AppFonts.h"

#include <QImage>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QTcpServer>
#include <QtTest>
#include <limits>

using namespace mmo::qtclient;
namespace {
template<class T> QByteArray frame(PacketType type,const T& value)
{
    const PacketHeader header{type,sizeof value}; QByteArray bytes(reinterpret_cast<const char*>(&header),sizeof header);
    bytes.append(reinterpret_cast<const char*>(&value),sizeof value); return bytes;
}
QByteArray rawFrame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,uint32_t(body.size())}; QByteArray bytes(reinterpret_cast<const char*>(&header),sizeof header);
    return bytes+body;
}
class StubServer : public QObject {
public:
    StubServer()
    {
        listening = listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket = listener.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                incoming.append(socket->readAll());
                while (incoming.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{};
                    const auto status = PacketValidation::InspectClientPacket(incoming.constData(),size_t(incoming.size()),header);
                    if (status == PacketValidation::FrameStatus::Incomplete) return;
                    if (status == PacketValidation::FrameStatus::Invalid) { invalid = true; socket->abort(); return; }
                    const auto body = incoming.mid(sizeof header,header.size); incoming.remove(0,qsizetype(sizeof header)+header.size);
                    if (test::ReplyReleaseHello(socket,header.type,body)) continue;
                    requests.push_back(header.type);
                    if (request) request(header.type,body);
                }
            });
        });
    }
    void scenario()
    {
        request = [this](PacketType type,const QByteArray& body) {
            if (type == PacketType::C2S_Register || type == PacketType::C2S_Login) {
                S2C_LoginResult result{}; result.success = 1; result.accountId = 42; std::memcpy(result.message,"OK",2);
                socket->write(frame(type == PacketType::C2S_Register ? PacketType::S2C_RegisterResult : PacketType::S2C_LoginResult,result));
            } else if (type == PacketType::C2S_CreateCharacter) {
                socket->write(frame(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42}));
                socket->write(frame(PacketType::S2C_MapData,S2C_MapData{7,100,100,0}));
                S2C_PlayerEnter player{}; player.playerId = 42; player.level = 1; player.x = player.y = 50; std::memcpy(player.name,"TestHero",8);
                socket->write(frame(PacketType::S2C_PlayerEnter,player));
                socket->write(frame(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,40,40,10,5}));
                socket->write(frame(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{7,0,53,51,1,100,100}));
                S2C_InventoryUpdate item{}; item.slotIndex = 2; item.itemId = 1; item.itemType = 4; item.quantity = 3; std::memcpy(item.itemName,"Potion",6);
                socket->write(frame(PacketType::S2C_InventoryUpdate,item));
            } else if (type == PacketType::C2S_Heartbeat) socket->write(rawFrame(PacketType::S2C_HeartbeatAck,body));
            else if (type == PacketType::C2S_SocialCapabilities) {
                socket->write(frame(PacketType::S2C_SocialReady,S2C_SocialReady{1,1,99}));
                S2C_SocialDelivery delivery{}; delivery.world = 1; delivery.recipientCharacter = 99; delivery.senderCharacter = 77;
                delivery.serverHi = 5; delivery.serverLo = 6; delivery.recipientSeq = 1; delivery.scope = 2; delivery.target = 4;
                std::memcpy(delivery.senderName,"Alice",5); const auto text = QStringLiteral("你好 Qt").toUtf8();
                delivery.textLength = uint16_t(text.size()); std::memcpy(delivery.text,text.constData(),size_t(text.size()));
                socket->write(frame(PacketType::S2C_SocialDelivery,delivery)); socket->write(frame(PacketType::S2C_SocialDelivery,delivery));
            } else if (type == PacketType::C2S_SocialReceipt) ++receipts;
            else if (type == PacketType::C2S_SocialPublish) lastPublish = body;
        };
    }
    quint16 port() const { return listener.serverPort(); }
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray incoming,lastPublish;
    QVector<PacketType> requests;
    std::function<void(PacketType,const QByteArray&)> request;
    bool listening = false,invalid = false;
    int receipts = 0;
};
LoginRequest credentials(quint16 port)
{
    LoginRequest request; request.port = port; request.username = QStringLiteral("test_account");
    request.password = QStringLiteral("secret123"); request.character = QStringLiteral("TestHero"); request.createAccount = true; return request;
}
}
class ClientTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void framingAndLimits()
    {
        StubServer server; QVERIFY(server.listening);
        WireClient wire; int received = 0,errors = 0;
        wire.packet = [&](PacketType type,const QByteArray& body) { if (type == PacketType::S2C_HeartbeatAck && body == QByteArray(1,'\1')) ++received; };
        wire.error = [&](const QString&) { ++errors; };
        wire.open(QStringLiteral("127.0.0.1"),server.port()); QTRY_VERIFY(wire.isConnected() && server.socket);
        const auto bytes = rawFrame(PacketType::S2C_HeartbeatAck,QByteArray(1,'\1'));
        server.socket->write(bytes.left(3)); QTest::qWait(20); QCOMPARE(received,0);
        server.socket->write(bytes.mid(3,3)); QTest::qWait(20); QCOMPARE(received,0);
        server.socket->write(bytes.right(1)); QTRY_COMPARE(received,1);
        const PacketHeader invalid{PacketType::S2C_MapData,uint32_t(WireClient::MaxFrame+1)};
        server.socket->write(reinterpret_cast<const char*>(&invalid),sizeof invalid);
        QTRY_COMPARE(errors,1); QVERIFY(!wire.isConnected());
    }
    void loginStateAndReceipts()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameSession session; QVERIFY(session.login(credentials(server.port())));
        QTRY_VERIFY(session.inGame && session.socialReady && session.heartbeatAcks > 0);
        QTRY_COMPARE(server.receipts,2); QCOMPARE(session.history.size(),qsizetype(1));
        QCOMPARE(session.socialDeliveries,uint64_t(1)); QCOMPARE(session.socialReceipts,uint64_t(2));
        QVERIFY(session.history.front().contains(QStringLiteral("你好 Qt")));
        QCOMPARE(session.local.name,QStringLiteral("TestHero")); QCOMPARE(session.local.hp,100);
        QCOMPARE(session.mapId,uint32_t(7)); QVERIFY(session.monsters.contains(7)); QCOMPARE(session.inventory[2].quantity,uint32_t(3));
        QVERIFY(session.chat(ChatChannel::Guild,QStringLiteral("跨平台聊天")));
        QTRY_VERIFY(!server.lastPublish.isEmpty());
        C2S_SocialPublish publish{}; std::memcpy(&publish,server.lastPublish.constData(),sizeof publish);
        QVERIFY(SocialPlayerRules::Valid(publish)); QCOMPARE(publish.scope,uint8_t(2));
        session.move({50.1,50},3); session.attack(7); session.pickup(9); session.skill(0,7,{53,51});
        session.useItem(1); session.equipItem(5); session.setGuildRank(51,1); session.transferGuild(51);
        QTRY_VERIFY(server.requests.contains(PacketType::C2S_Move) && server.requests.contains(PacketType::C2S_GuildTransferLeader));
        QVERIFY(!server.invalid); session.logout(); QTRY_VERIFY(server.requests.contains(PacketType::C2S_Logout));
    }
    void itemLeaveRemovesOnlyVisibilityAndAllowsReentry()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        S2C_ItemDrop drop{}; drop.itemEntityId = 71; drop.itemId = 5;
        drop.x = 50; drop.y = 51; std::memcpy(drop.itemName,"Ground",6);
        server.socket->write(frame(PacketType::S2C_ItemDrop,drop)); QTRY_VERIFY(session.items.contains(71));
        const auto inventory = session.inventory;
        int worldChanges = 0;
        session.changed = [&](unsigned flags) { if (flags & GameSession::World) ++worldChanges; };
        server.socket->write(frame(PacketType::S2C_ItemLeave,S2C_ItemLeave{71}));
        QTRY_VERIFY(!session.items.contains(71)); QVERIFY(worldChanges > 0);
        QCOMPARE(session.inventory[2].itemId,inventory[2].itemId);
        QCOMPARE(session.inventory[2].quantity,inventory[2].quantity);
        // Leave may race a pickup or a previous leave; unknown IDs are harmless.
        server.socket->write(frame(PacketType::S2C_ItemLeave,S2C_ItemLeave{71}));
        server.socket->write(frame(PacketType::S2C_ItemDrop,drop)); QTRY_VERIFY(session.items.contains(71));
        session.logout();
    }
    void itemLeaveRejectsMalformedBody_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("short") << QByteArray(3,'x');
        QTest::newRow("long") << QByteArray(5,'x');
        QTest::newRow("zero-id") << QByteArray(4,'\0');
    }
    void itemLeaveRejectsMalformedBody()
    {
        QFETCH(QByteArray,body);
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameSession session; int errors = 0; session.error = [&](const QString&) { ++errors; };
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        server.socket->write(rawFrame(PacketType::S2C_ItemLeave,body));
        QTRY_COMPARE(errors,1); QVERIFY(!session.inGame); QVERIFY(session.items.isEmpty());
    }
    void callbackReconnectDiscardsOldBytes()
    {
        StubServer first,second; QVERIFY(first.listening && second.listening);
        WireClient wire; QByteArray seen; int errors = 0;
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType,const QByteArray& body) {
            seen.append(body);
            if (seen == QByteArray("A")) wire.open(QStringLiteral("127.0.0.1"),second.port());
        };
        wire.open(QStringLiteral("127.0.0.1"),first.port()); QTRY_VERIFY(first.socket && wire.isConnected());
        first.socket->write(rawFrame(PacketType::S2C_HeartbeatAck,QByteArray("A"))+
                            rawFrame(PacketType::S2C_HeartbeatAck,QByteArray("B")));
        QTRY_VERIFY(second.socket && wire.isConnected()); QCOMPARE(seen,QByteArray("A"));
        second.socket->write(rawFrame(PacketType::S2C_HeartbeatAck,QByteArray("C")));
        QTRY_COMPARE(seen,QByteArray("AC")); QCOMPARE(errors,0); wire.close();
    }
    void windowPreservesTlsProfile()
    {
        StubServer server; QVERIFY(server.listening);
        auto request = credentials(server.port());
        request.transport.tls = true;
        request.transport.caFile = QStringLiteral(":/does-not-exist/ca.pem");
        request.transport.peerName = QStringLiteral("node1.mmo.internal");
        GameWindow window; window.setLoginRequest(request); window.startLogin();
        QTRY_VERIFY(!window.session().busy);
        QTest::qWait(50);
        QVERIFY(!server.socket); QVERIFY(!window.session().wire.isConnected());
    }
    void immediateLoginAfterLogoutKeepsNewCredentials()
    {
        StubServer first,second; QVERIFY(first.listening && second.listening);
        first.scenario(); second.scenario();
        bool receivedCredentials = false;
        const auto scenario = second.request;
        second.request = [&](PacketType type,const QByteArray& body) {
            if (type == PacketType::C2S_Register && body.size() == qsizetype(sizeof(C2S_Register))) {
                C2S_Register value{}; std::memcpy(&value,body.constData(),sizeof value);
                receivedCredentials = QByteArray(value.password) == credentials(second.port()).password.toUtf8();
            }
            scenario(type,body);
        };
        GameSession session; QVERIFY(session.login(credentials(first.port()))); QTRY_VERIFY(session.inGame);
        session.logout(); QVERIFY(session.login(credentials(second.port())));
        QTRY_VERIFY(receivedCredentials && session.inGame); QVERIFY(!second.invalid); session.logout();
    }
    void malformedStatePacket()
    {
        StubServer server; QVERIFY(server.listening); GameSession session; int errors = 0;
        session.error = [&](const QString&) { ++errors; };
        session.wire.open(QStringLiteral("127.0.0.1"),server.port()); QTRY_VERIFY(server.socket);
        server.socket->write(rawFrame(PacketType::S2C_PlayerUpdate,QByteArray(3,'x')));
        QTRY_COMPARE(errors,1); QVERIFY(!session.inGame);
    }
    void snapshotTimingOptIn_data()
    {
        QTest::addColumn<bool>("adaptive");
        QTest::newRow("fixed-default") << false;
        QTest::newRow("adaptive-opt-in") << true;
    }
    void snapshotTimingOptIn()
    {
        QFETCH(bool,adaptive);
        StubServer server; QVERIFY(server.listening); server.scenario();
        const auto scenario = server.request;
        server.request = [&,scenario](PacketType type,const QByteArray& body) {
            if (type == PacketType::C2S_MotionCapabilities)
                server.socket->write(frame(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,90,3000}));
            else scenario(type,body);
        };
        GameWindow window; auto request = credentials(server.port()); request.adaptiveInterpolation = adaptive;
        window.setLoginRequest(request); window.startLogin(); auto& session = window.session();
        QTRY_VERIFY(session.motionReady && session.monsters.contains(7));
        const auto part = [&](uint32_t tick,uint16_t index,uint16_t count,bool populated) {
            const S2C_WorldSnapshot header{tick,uint16_t(populated ? 1 : 0),1,index,count};
            QByteArray body(reinterpret_cast<const char*>(&header),sizeof header);
            if (populated) {
                const MotionEntity entity{7,2,53*64,51*64,3,0};
                body.append(reinterpret_cast<const char*>(&entity),sizeof entity);
            }
            server.socket->write(rawFrame(PacketType::S2C_WorldSnapshot,body));
        };
        part(100,0,2,true); QTest::qWait(30);
        QCOMPARE(session.motionSnapshots,uint64_t(0)); QVERIFY(!session.interpolationCadenceKnown());
        QCOMPARE(session.interpolationDelayMs(),uint32_t(100));
        part(100,1,2,false); part(102,0,1,true); part(104,0,1,true); part(106,0,1,true);
        QTRY_COMPARE(session.motionSnapshots,uint64_t(4));
        QCOMPARE(session.interpolationCadenceKnown(),adaptive);
        QCOMPARE(session.interpolationDelayMs(),adaptive ? uint32_t(134) : uint32_t(100));
        // Empty and sparse keyframes must not become a one-second jitter estimate.
        part(200,0,1,false);
        server.socket->write(frame(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{7,0,53,51,1,100,100}));
        part(260,0,1,true); QTRY_COMPARE(session.motionSnapshots,uint64_t(6));
        QCOMPARE(session.interpolationDelayMs(),adaptive ? uint32_t(134) : uint32_t(100));
        session.logout(); QVERIFY(!session.interpolationCadenceKnown());
        QCOMPARE(session.interpolationDelayMs(),uint32_t(100));
    }
    void motionNegotiationAndAtomicSnapshot()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        const auto legacy = server.request;
        server.request = [&,legacy](PacketType type,const QByteArray& body) {
            if (type == PacketType::C2S_MotionCapabilities)
                server.socket->write(frame(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,90,3000}));
            else if (type == PacketType::C2S_MoveInput) {
                C2S_MoveInput input{}; std::memcpy(&input,body.constData(),sizeof input);
                server.socket->write(frame(PacketType::S2C_SelfAck,S2C_SelfAck{input.seq,91,49,50,1}));
            } else if (type == PacketType::C2S_ActionV1) {
                C2S_ActionV1 input{}; std::memcpy(&input,body.constData(),sizeof input);
                server.socket->write(frame(PacketType::S2C_ActionResult,S2C_ActionResult{input.castSeq,2,91,0}));
            } else legacy(type,body);
        };
        GameSession session; QVERIFY(session.login(credentials(server.port())));
        QTRY_VERIFY(session.motionReady && session.local.hp == 100);
        QTest::qWait(50); session.move({50.15,50},3);
        QVERIFY(session.movementOrigin().x() > 50);
        QTRY_COMPARE(session.motionAcks,uint64_t(1)); QCOMPARE(session.local.position,QPointF(49,50));
        session.attack(7); QVERIFY(session.actionStartedAt);
        QTRY_VERIFY(!session.actionStartedAt);
        const auto sendPart = [&](uint32_t tick,uint16_t index,uint16_t count,std::initializer_list<MotionEntity> entities) {
            S2C_WorldSnapshot header{tick,uint16_t(entities.size()),1,index,count};
            QByteArray body(reinterpret_cast<const char*>(&header),sizeof header);
            for (const auto& entity : entities) body.append(reinterpret_cast<const char*>(&entity),sizeof entity);
            server.socket->write(rawFrame(PacketType::S2C_WorldSnapshot,body));
        };
        sendPart(100,0,2,{{7,2,54*64,51*64,3,1}}); QTest::qWait(30);
        QCOMPARE(session.monsters[7].position,QPointF(53,51)); QCOMPARE(session.motionSnapshots,uint64_t(0));
        sendPart(100,1,2,{{88,1,50*64,51*64,3,0}});
        QTRY_COMPARE(session.motionSnapshots,uint64_t(1)); QCOMPARE(session.monsters[7].position,QPointF(54,51));
        QVERIFY(!session.players.contains(88)); // No synthetic metadata from snapshots.
        sendPart(101,0,1,{}); QTRY_VERIFY(session.monsters.isEmpty());
        session.logout();
    }
    void deathOverlayAndRespawn()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        const auto scenario = server.request;
        QVector<QByteArray> respawns;
        server.request = [&](PacketType type,const QByteArray& body) {
            if (type == PacketType::C2S_MotionCapabilities)
                server.socket->write(frame(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,90,3000}));
            else if (type == PacketType::C2S_Respawn) respawns.push_back(body);
            else scenario(type,body);
        };
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session = window.session();
        QTRY_VERIFY(session.inGame && session.motionReady && session.local.hp == 100);
        auto* world = static_cast<WorldView*>(window.findChild<QWidget*>(QStringLiteral("worldView"))); QVERIFY(world);
        auto* panel = window.findChild<QWidget*>(QStringLiteral("deathPanel")); QVERIFY(panel);
        auto* respawn = window.findChild<QPushButton*>(QStringLiteral("respawnButton")); QVERIFY(respawn);
        auto* label = window.findChild<QLabel*>(QStringLiteral("deathStatus")); QVERIFY(label);
        QVERIFY(!panel->isVisible());
        QTest::qWait(50); session.move({50.1,50},3);
        QVERIFY(session.movementOrigin().x() > 50);
        QTest::keyPress(world,Qt::Key_D); QTest::qWait(80);
        const S2C_WorldSnapshot oldPart{100,0,1,0,2};
        server.socket->write(frame(PacketType::S2C_WorldSnapshot,oldPart));
        server.socket->write(frame(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,0,100,0,40,10,5}));
        QTRY_VERIFY(session.isDead() && panel->isVisible());
        QVERIFY(!respawn->isEnabled()); QVERIFY(!label->text().isEmpty());
        QCOMPARE(session.movementOrigin(),session.local.position);
        QTest::qWait(80); const auto before = server.requests.size();
        session.move({52,50},3); session.attack(7); session.skill(0,7,{53,51});
        session.pickup(9); session.useItem(1); session.equipItem(5);
        session.joinGuild(1); session.leaveGuild(); session.setGuildRank(51,1); session.transferGuild(51);
        QVERIFY(!session.createGuild(QStringLiteral("DeadGuild")));
        world->attack(); world->pickup(); QTest::keyClick(world,Qt::Key_Space); QTest::keyClick(world,Qt::Key_1);
        session.respawn(); QVERIFY(!session.respawnPending);
        QVERIFY(session.chat(ChatChannel::Normal,QStringLiteral("Still here")));
        QTRY_COMPARE(server.requests.size(),before+1);
        QCOMPARE(server.requests.last(),PacketType::C2S_Chat);
        QTRY_VERIFY_WITH_TIMEOUT(respawn->isEnabled(),4000);
        QTest::mouseClick(respawn,Qt::LeftButton); session.respawn();
        QTRY_COMPARE(respawns.size(),qsizetype(1)); QVERIFY(respawns.front().isEmpty());
        QVERIFY(session.respawnPending && !respawn->isEnabled());
        const S2C_PlayerRespawn restored{42,20,21,100,100,40,40};
        server.socket->write(frame(PacketType::S2C_PlayerRespawn,restored));
        QTRY_VERIFY(!session.isDead() && !session.respawnPending && !panel->isVisible());
        QCOMPARE(session.local.position,QPointF(20,21)); QCOMPARE(session.local.hp,100);
        QCOMPARE(session.movementOrigin(),QPointF(20,21));
        QCOMPARE(session.presentedPosition(1,42,session.local.position),QPointF(20,21));
        const S2C_WorldSnapshot oldTail{100,0,1,1,2};
        server.socket->write(frame(PacketType::S2C_WorldSnapshot,oldTail));
        QTest::qWait(50); QCOMPARE(session.motionSnapshots,uint64_t(0));
        const S2C_WorldSnapshot freshSnapshot{101,0,1,0,1};
        server.socket->write(frame(PacketType::S2C_WorldSnapshot,freshSnapshot));
        QTRY_COMPARE(session.motionSnapshots,uint64_t(1));
        const auto moves = server.requests.count(PacketType::C2S_MoveInput);
        QTest::qWait(100); QCOMPARE(server.requests.count(PacketType::C2S_MoveInput),moves); // Held key/destination cleared.
        QTest::qWait(50); session.move({20.1,21},3); QVERIFY(session.movementOrigin().x() > 20);
        const auto predicted = session.movementOrigin();
        server.socket->write(frame(PacketType::S2C_PlayerRespawn,restored)); QTest::qWait(50);
        QCOMPARE(session.movementOrigin(),predicted); // Duplicate does not discard new prediction.
        QVERIFY(!server.invalid); session.logout();
    }
    void respawnTimeoutAllowsManualRetry()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameSession session; QVERIFY(session.login(credentials(server.port())));
        QTRY_VERIFY(session.inGame && session.local.hp == 100);
        server.socket->write(frame(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,0,100,0,40,10,5}));
        QTRY_VERIFY(session.isDead());
        QTRY_COMPARE_WITH_TIMEOUT(session.respawnDelayMs(),0,4000);
        session.respawn(); session.respawn();
        QTRY_COMPARE(server.requests.count(PacketType::C2S_Respawn),1);
        QVERIFY(session.respawnPending);
        QTRY_VERIFY_WITH_TIMEOUT(!session.respawnPending,6000);
        QCOMPARE(server.requests.count(PacketType::C2S_Respawn),1); // No automatic resend.
        session.respawn(); QTRY_COMPARE(server.requests.count(PacketType::C2S_Respawn),2);
        QVERIFY(session.respawnPending);
        session.logout(); QVERIFY(!session.respawnPending);
        QTRY_VERIFY(server.requests.contains(PacketType::C2S_Logout));
    }
    void respawnForeignMetadata()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameSession session; QVERIFY(session.login(credentials(server.port())));
        QTRY_VERIFY(session.inGame && session.local.hp == 100);
        const auto local = session.local.position;
        server.socket->write(frame(PacketType::S2C_PlayerRespawn,S2C_PlayerRespawn{77,20,21,80,100,20,40}));
        QTest::qWait(50); QVERIFY(session.players.isEmpty()); QCOMPARE(session.local.position,local);
        S2C_PlayerEnter known{}; known.playerId = 77; known.level = 5; known.x = known.y = 30;
        std::memcpy(known.name,"KnownPlayer",11);
        server.socket->write(frame(PacketType::S2C_PlayerEnter,known)); QTRY_VERIFY(session.players.contains(77));
        const auto reply = frame(PacketType::S2C_PlayerRespawn,S2C_PlayerRespawn{77,20,21,80,100,20,40});
        server.socket->write(reply+reply);
        QTRY_COMPARE(session.players.value(77).hp,80);
        QCOMPARE(session.players.value(77).position,QPointF(20,21));
        QCOMPARE(session.players.value(77).name,QStringLiteral("KnownPlayer"));
        QCOMPARE(session.players.value(77).level,uint16_t(5));
        QCOMPARE(session.local.position,local); QVERIFY(session.inGame); session.logout();
    }
    void invalidRespawn_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::newRow("short") << QByteArray(3,'x');
        S2C_PlayerRespawn value{42,20,21,100,100,40,40};
        const auto add = [](const char* name,const S2C_PlayerRespawn& packet) {
            QTest::newRow(name) << QByteArray(reinterpret_cast<const char*>(&packet),sizeof packet);
        };
        value.playerId = 0; add("zero-id",value); value.playerId = 42;
        value.hp = 0; add("dead-reply",value); value.hp = 101; add("hp-over-max",value); value.hp = 100;
        value.mp = 41; add("mp-over-max",value); value.mp = 40;
        value.x = std::numeric_limits<float>::quiet_NaN(); add("nan",value);
        value.x = 0; add("outside-min",value); value.x = 100; add("outside-max",value);
    }
    void invalidRespawn()
    {
        QFETCH(QByteArray,body);
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameSession session; int errors = 0; session.error = [&](const QString&) { ++errors; };
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame && session.local.hp == 100);
        server.socket->write(rawFrame(PacketType::S2C_PlayerRespawn,body));
        QTRY_COMPARE(errors,1); QVERIFY(!session.inGame && !session.wire.isConnected() && !session.respawnPending);
    }
    void offscreenGameWindow()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.resize(1280,820); window.setLoginRequest(credentials(server.port())); window.show();
        auto* create = window.findChild<QPushButton*>(QStringLiteral("registerButton")); QVERIFY(create);
        QTest::mouseClick(create,Qt::LeftButton);
        QTRY_VERIFY(window.session().inGame && window.session().local.hp == 100);
        QTRY_COMPARE(server.receipts,2);
        auto* chat = window.findChild<QPlainTextEdit*>(QStringLiteral("chatHistory")); QVERIFY(chat);
        QVERIFY(chat->toPlainText().contains(QStringLiteral("你好 Qt")));
        QImage image(window.size(),QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent); window.render(&image);
        QVERIFY(image.save(QStringLiteral("qt-client-test-game.png")));
        window.session().logout();
    }
};
QTEST_MAIN(ClientTests)
#include "qt_client_tests.moc"
