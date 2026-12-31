#include "ReleaseHelloFixture.h"
#include "AppFonts.h"
#include "WorldView.h"
#include <HitEventRules.h>

#include <QImage>
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <cstring>

using namespace mmo::qtclient;

namespace {
constexpr uint32_t LocalId = 42, SharedId = 7;

template<class T> QByteArray Frame(PacketType type,const T& value)
{
    const PacketHeader header{type,uint32_t(sizeof value)};
    QByteArray result(reinterpret_cast<const char*>(&header),sizeof header);
    result.append(reinterpret_cast<const char*>(&value),sizeof value);
    return result;
}

class HitServer : public QObject {
public:
    HitServer()
    {
        listening = listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket = listener.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                incoming += socket->readAll();
                while (incoming.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{};
                    const auto status = PacketValidation::InspectClientPacket(incoming.constData(),size_t(incoming.size()),header);
                    if (status == PacketValidation::FrameStatus::Incomplete) return;
                    if (status == PacketValidation::FrameStatus::Invalid) { invalid = true; socket->abort(); return; }
                    const auto body = incoming.mid(sizeof header,header.size);
                    incoming.remove(0,qsizetype(sizeof header)+header.size);
                    if (test::ReplyReleaseHello(socket,header.type,body)) continue;
                    if (header.type == PacketType::C2S_Login) {
                        S2C_LoginResult result{}; result.success = 1; result.accountId = LocalId;
                        Send(PacketType::S2C_LoginResult,result);
                    } else if (header.type == PacketType::C2S_CreateCharacter) {
                        Send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{LocalId});
                        Send(PacketType::S2C_MapData,S2C_MapData{1,100,100,0});
                        Enter(LocalId,"HitHero",50,50);
                        Enter(SharedId,"RemoteHero",46,53);
                        Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{LocalId,1,100,100,40,40,10,5});
                        Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{SharedId,1,80,100,40,40,10,5});
                        Send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{SharedId,0,55,50,1,100,100});
                    } else if (header.type == PacketType::C2S_MotionCapabilities) {
                        Send(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,90,3000});
                    } else if (header.type == PacketType::C2S_Heartbeat) {
                        const PacketHeader response{PacketType::S2C_HeartbeatAck,uint32_t(body.size())};
                        QByteArray bytes(reinterpret_cast<const char*>(&response),sizeof response); socket->write(bytes+body);
                    }
                }
            });
        });
    }

    template<class T> void Send(PacketType type,const T& value) { socket->write(Frame(type,value)); }
    void Enter(uint32_t id,const char* name,float x,float y)
    {
        S2C_PlayerEnter value{}; value.playerId = id; value.level = 1; value.x = x; value.y = y;
        std::memcpy(value.name,name,std::strlen(name)); Send(PacketType::S2C_PlayerEnter,value);
    }
    void Hit(uint8_t attackerKind,uint32_t attacker,uint8_t targetKind,uint32_t target,int32_t damage,uint8_t flags = 0)
    { Send(PacketType::S2C_HitEvent,S2C_HitEvent{attacker,attackerKind,target,targetKind,damage,flags}); }
    LoginRequest Request() const
    {
        LoginRequest request; request.port = listener.serverPort(); request.username = QStringLiteral("hit_tester");
        request.password = QStringLiteral("secret123"); request.character = QStringLiteral("HitHero"); return request;
    }
    void RemoteOnlyKeyframe()
    {
        const S2C_WorldSnapshot snapshot{100,1,1,0,1};
        const MotionEntity remote{SharedId,1,46*64,53*64,0,0};
        QByteArray body(reinterpret_cast<const char*>(&snapshot),sizeof snapshot);
        body.append(reinterpret_cast<const char*>(&remote),sizeof remote);
        const PacketHeader header{PacketType::S2C_WorldSnapshot,uint32_t(body.size())};
        QByteArray bytes(reinterpret_cast<const char*>(&header),sizeof header); socket->write(bytes+body);
    }
    bool listening = false,invalid = false;
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray incoming;
};

QImage Render(WorldView& view)
{
    QImage image(view.size(),QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent);
    view.render(&image); return image;
}

// Count newly painted hit-colored pixels in a scene region. Comparing against
// a no-hit render excludes scenery, HP bars and character/name colors.
int ColoredChanges(const QImage& before,const QImage& after,QRect region,bool red)
{
    int count = 0;
    region = region.intersected(after.rect());
    for (int y = region.top(); y <= region.bottom(); ++y)
        for (int x = region.left(); x <= region.right(); ++x) {
            const auto pixel = after.pixelColor(x,y);
            if (pixel == before.pixelColor(x,y)) continue;
            const int r = pixel.red(),g = pixel.green(),b = pixel.blue();
            if (red ? r > 110 && r > g*3/2 && r > b*3/2
                    : r > 90 && g > 90 && b > 90 && b >= r && std::max({r,g,b})-std::min({r,g,b}) < 45) ++count;
        }
    return count;
}
constexpr uint8_t PlayerKind = uint8_t(HitEntityKind::Player), MonsterKind = uint8_t(HitEntityKind::Monster);
}

class HitEventTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }

    void typedWireEventsRenderInSeparateNamespaces()
    {
        HitServer server; QVERIFY(server.listening);
        GameSession session; WorldView view(session); view.resize(800,600); view.show();
        QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.inGame && session.motionReady && session.players.contains(SharedId) && session.monsters.contains(SharedId));
        QCOMPARE(session.floatingDamage.Entries().size(),std::size_t(0));

        // Ordinary state changes and an old damage packet do not invent labels.
        server.Send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{LocalId,1,90,100,40,40,10,5});
        server.Send(PacketType::S2C_DamageResult,S2C_DamageResult{LocalId,SharedId,3,false,false});
        QTRY_COMPARE(session.local.hp,90); QTRY_COMPARE(session.monsters[SharedId].hp,97);
        QVERIFY(session.floatingDamage.Entries().empty());
        const auto before = Render(view);
        server.Hit(PlayerKind,LocalId,MonsterKind,SharedId,17);
        server.Hit(MonsterKind,SharedId,PlayerKind,LocalId,8);
        server.Hit(MonsterKind,SharedId,PlayerKind,SharedId,31,HitEventRules::Critical);
        QTRY_COMPARE(session.floatingDamage.Entries().size(),std::size_t(3));
        const auto& hits = session.floatingDamage.Entries();
        QCOMPARE(int(hits[0].kind),int(mmo::client::HitTargetKind::Monster));
        QCOMPARE(hits[0].id,SharedId); QCOMPARE(hits[0].damage,17); QVERIFY(!hits[0].critical);
        QCOMPARE(hits[0].x,55.0); QCOMPARE(hits[0].y,50.0);
        QCOMPARE(int(hits[1].kind),int(mmo::client::HitTargetKind::Player));
        QCOMPARE(hits[1].id,LocalId); QCOMPARE(hits[1].damage,8);
        QCOMPARE(hits[1].x,50.0); QCOMPARE(hits[1].y,50.0);
        QCOMPARE(hits[2].id,SharedId); QCOMPARE(hits[2].damage,31); QVERIFY(hits[2].critical);
        QCOMPARE(int(hits[2].kind),int(mmo::client::HitTargetKind::Player));
        QCOMPARE(hits[2].x,46.0); QCOMPARE(hits[2].y,53.0);
        QCOMPARE(session.local.hp,90); QCOMPARE(session.players[SharedId].hp,80); QCOMPARE(session.monsters[SharedId].hp,97);

        const auto after = Render(view);
        // Local=(400,300), monster=(560,300), remote=(272,396).
        // Regions intentionally exclude model HP bars and names.
        QVERIFY2(ColoredChanges(before,after,QRect(485,180,150,50),true) > 6,"Expected red damage above the monster");
        QVERIFY2(ColoredChanges(before,after,QRect(418,265,150,60),false) > 6,"Expected gray damage beside the local player");
        QVERIFY2(ColoredChanges(before,after,QRect(290,361,150,60),false) > 6,"Expected gray critical damage beside the remote player");
        const auto preview = qEnvironmentVariable("MMO_QT_HIT_PREVIEW");
        if (!preview.isEmpty()) QVERIFY(after.save(preview));
        QVERIFY(!server.invalid); session.logout(); QVERIFY(session.floatingDamage.Entries().empty());
    }

    void revocationDoesNotConfuseEqualIdsAndKillingBlowExpires()
    {
        HitServer server; QVERIFY(server.listening);
        GameSession session; WorldView view(session); view.resize(800,600); view.show();
        QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady && session.monsters.contains(SharedId) && session.players.contains(SharedId));
        const auto noHit = Render(view);
        server.Hit(PlayerKind,LocalId,MonsterKind,SharedId,50);
        server.Hit(MonsterKind,SharedId,PlayerKind,SharedId,9);
        QTRY_COMPARE(session.floatingDamage.Entries().size(),std::size_t(2));
        server.Send(PacketType::S2C_PlayerLeave,S2C_PlayerLeave{SharedId});
        QTRY_VERIFY(!session.players.contains(SharedId));
        QCOMPARE(session.floatingDamage.Entries().size(),std::size_t(1));
        QCOMPARE(int(session.floatingDamage.Entries().front().kind),int(mmo::client::HitTargetKind::Monster));
        server.Send(PacketType::S2C_MonsterDie,S2C_MonsterDie{SharedId,LocalId,0,0});
        QTRY_VERIFY(!session.monsters.contains(SharedId));
        QCOMPARE(session.floatingDamage.Entries().size(),std::size_t(1));
        const auto killingBlow = Render(view);
        QVERIFY2(ColoredChanges(noHit,killingBlow,QRect(485,180,150,50),true) > 6,
                 "Killing-blow red label must remain painted after MonsterDie removes metadata");
        QCOMPARE(session.floatingDamage.Entries().size(),std::size_t(1));
        QTest::qWait(int(mmo::client::FloatingDamageQueue::LifetimeMs)+30);
        const auto expired = Render(view); QVERIFY(session.floatingDamage.Entries().empty());
        QCOMPARE(ColoredChanges(noHit,expired,QRect(485,180,150,50),true),0);
        QVERIFY(!server.invalid); session.logout();
    }

    void largeBodySelectionAndKillingPopupKeepTheirScale()
    {
        HitServer server; QVERIFY(server.listening);
        // Planted-foot boss artwork grows fully upward; retain room for its head popup.
        GameSession session; WorldView view(session); view.resize(800,1200); view.show();
        QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady && session.monsters.contains(SharedId));
        server.Send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{SharedId,6,55,50,80,5000,5000});
        QTRY_COMPARE(session.monsters[SharedId].type,uint8_t(6));
        // Boss ground selection footprint retains its existing 10-tile extent.
        // This selects the world footprint, independently of feet-anchored artwork.
        QTest::mouseClick(&view,Qt::LeftButton,Qt::NoModifier,view.projectWorld(session.presentedPosition(2,SharedId,session.monsters[SharedId].position)+QPointF(0,3.75)).toPoint());
        QCOMPARE(view.selectedMonster(),SharedId);
        const auto before = Render(view);
        server.Hit(PlayerKind,LocalId,MonsterKind,SharedId,123);
        QTRY_COMPARE(session.floatingDamage.Entries().size(),std::size_t(1));
        QCOMPARE(session.floatingDamage.Entries().front().monsterType,uint16_t(6));
        QCOMPARE(session.floatingDamage.Entries().front().bodyLength,10.0);
        // A diagnostic catalog ID alone must not drive label geometry. Reuse
        // this accepted hit with a synthetic future ID and its resolved size;
        // the pixel assertion below catches a renderer that looks up the ID.
        const auto acceptedHit = session.floatingDamage.Entries().front();
        session.floatingDamage.Clear();
        QVERIFY(session.floatingDamage.Add(acceptedHit.kind,acceptedHit.id,acceptedHit.damage,acceptedHit.critical,
            acceptedHit.x,acceptedHit.y,acceptedHit.bornMs,65535,acceptedHit.bodyLength));
        // Live presentation metadata can be replaced after hit acceptance. The
        // existing label retains its original dimensions through death.
        session.monsters[SharedId].type = 0;
        QCOMPARE(session.floatingDamage.Entries().front().bodyLength,10.0);
        server.Send(PacketType::S2C_MonsterDie,S2C_MonsterDie{SharedId,LocalId,0,0});
        QTRY_VERIFY(!session.monsters.contains(SharedId));
        QCOMPARE(session.floatingDamage.Entries().front().bodyLength,10.0);
        QVERIFY2(ColoredChanges(before,Render(view),QRect(485,140,150,80),true) > 6,
                 "Boss killing popup must retain its full-body head offset after metadata leaves");
        session.logout(); QVERIFY(session.floatingDamage.Entries().empty());
        QVERIFY(!server.invalid);
    }

    void ignoredHitsAoiRemovalAndMapChange()
    {
        HitServer server; QVERIFY(server.listening);
        GameSession session; WorldView view(session); view.resize(800,600); view.show();
        QVERIFY(session.login(server.Request()));
        QTRY_VERIFY(session.motionReady && session.monsters.contains(SharedId) && session.players.contains(SharedId));
        server.Hit(PlayerKind,LocalId,MonsterKind,999,30);
        server.Hit(MonsterKind,SharedId,PlayerKind,999,30);
        server.Hit(PlayerKind,LocalId,MonsterKind,SharedId,0);
        QTest::qWait(50); QVERIFY(session.floatingDamage.Entries().empty());
        QVERIFY(!session.players.contains(999) && !session.monsters.contains(999));
        server.Hit(PlayerKind,LocalId,MonsterKind,SharedId,13);
        server.Hit(MonsterKind,SharedId,PlayerKind,SharedId,6);
        QTRY_COMPARE(session.floatingDamage.Entries().size(),std::size_t(2));
        server.RemoteOnlyKeyframe(); QTRY_VERIFY(!session.monsters.contains(SharedId));
        QCOMPARE(session.floatingDamage.Entries().size(),std::size_t(1));
        QCOMPARE(int(session.floatingDamage.Entries().front().kind),int(mmo::client::HitTargetKind::Player));
        server.Send(PacketType::S2C_MapData,S2C_MapData{2,100,100,0});
        QTRY_COMPARE(session.mapId,uint32_t(2)); QVERIFY(session.floatingDamage.Entries().empty());
        server.Hit(MonsterKind,SharedId,PlayerKind,LocalId,4);
        QTRY_COMPARE(session.floatingDamage.Entries().size(),std::size_t(1));
        session.logout(); QVERIFY(session.floatingDamage.Entries().empty());
        QVERIFY(!server.invalid);
    }
};

QTEST_MAIN(HitEventTests)
#include "qt_hit_event_tests.moc"
