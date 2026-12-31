#include "GameSession.h"
#include "WorldView.h"
#include "AppFonts.h"
#include <EdinburghOutskirtsLayout.h>
#include <QDir>
#include <QImage>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
#include <cstring>

using namespace mmo::qtclient;
namespace {
namespace outskirts=EdinburghOutskirtsLayout;
QByteArray rawFrame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,std::uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<class T> QByteArray frame(PacketType type,const T& value)
{ return rawFrame(type,QByteArray(reinterpret_cast<const char*>(&value),sizeof value)); }
QByteArray grid(bool expanded=true)
{
    const int width=expanded ? int(outskirts::Width) : int(EdinburghCityLayout::Width);
    const int height=expanded ? int(outskirts::Height) : int(EdinburghCityLayout::Height);
    QByteArray result(width*height,char(0));
    for (int y=0;y<height;++y) for (int x=0;x<width;++x)
        result[y*width+x]=char(expanded ? outskirts::TileAt(x,y) : EdinburghCityLayout::TileAt(x,y));
    return result;
}
class OutskirtsPeer : public QObject {
public:
    explicit OutskirtsPeer(std::uint32_t required=7) : requiredBuild(required)
    {
        listening=server.listen(QHostAddress::LocalHost,0);
        connect(&server,&QTcpServer::newConnection,this,[this] {
            socket=server.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                input+=socket->readAll();
                while (input.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{};
                    const auto state=PacketValidation::InspectClientPacket(input.constData(),std::size_t(input.size()),header);
                    if (state==PacketValidation::FrameStatus::Incomplete) return;
                    if (state==PacketValidation::FrameStatus::Invalid) { invalid=true; socket->abort(); return; }
                    const auto body=input.mid(sizeof header,header.size); input.remove(0,qsizetype(sizeof header)+header.size);
                    if (header.type==PacketType::C2S_ClientHello) {
                        C2S_ClientHello hello{};
                        if (!ClientReleaseRules::DecodeHello(body.constData(),std::size_t(body.size()),hello)) { invalid=true; return; }
                        clientBuild=hello.clientBuild;
                        const auto result=ClientReleaseRules::ResultFor(hello,requiredBuild); ClientReleaseRules::ResultBytes bytes{};
                        if (!ClientReleaseRules::EncodeResult(result,bytes)) { invalid=true; return; }
                        socket->write(rawFrame(PacketType::S2C_HelloResult,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
                    } else if (header.type==PacketType::C2S_Login) {
                        ++logins; S2C_LoginResult result{}; result.success=1; result.accountId=42; send(PacketType::S2C_LoginResult,result);
                    } else if (header.type==PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
                        send(PacketType::S2C_MapData,S2C_MapData{1,100,100,0});
                        S2C_PlayerEnter player{}; player.playerId=42; player.level=1; player.x=player.y=50;
                        std::memcpy(player.name,"FieldHero",9); send(PacketType::S2C_PlayerEnter,player);
                        send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,50,50,10,5});
                    } else if (header.type==PacketType::C2S_Heartbeat) socket->write(rawFrame(PacketType::S2C_HeartbeatAck,body));
                }
            });
        });
    }
    template<class T> void send(PacketType type,const T& value) { socket->write(frame(type,value)); }
    void header(std::uint32_t id=outskirts::MapId,std::uint32_t width=outskirts::Width,
                std::uint32_t height=outskirts::Height,std::uint32_t count=outskirts::Width*outskirts::Height)
    { send(PacketType::S2C_MapData,S2C_MapData{id,width,height,count}); }
    void tiles(const QByteArray& value) { socket->write(rawFrame(PacketType::S2C_MapData,value)); }
    void move(QPointF position)
    { send(PacketType::S2C_PlayerMove,S2C_PlayerMove{42,float(position.x()),float(position.y()),1}); }
    void npc(QPointF position)
    {
        TownServicesWire::NpcSpawn value{}; value.npcId=1001; value.mapId=outskirts::MapId;
        value.x=float(position.x()); value.y=float(position.y()); value.radius=1.5;
        value.services=TownServicesWire::Shop; value.shopTableId=1;
        TownServicesWire::MakeName("Field Guide",value.name); TownServicesWire::NpcSpawnBody bytes{};
        if (!TownServicesWire::Encode(value,bytes)) { invalid=true; return; }
        socket->write(rawFrame(PacketType(TownServicesWire::kNpcSpawnOpcode),QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
    }
    LoginRequest request() const
    {
        LoginRequest value; value.port=server.serverPort(); value.username=QStringLiteral("outskirts_tester");
        value.password=QStringLiteral("fixture123"); value.character=QStringLiteral("FieldHero"); return value;
    }
    bool listening=false,invalid=false;
    std::uint32_t requiredBuild=7,clientBuild=0; int logins=0;
    QTcpServer server; QPointer<QTcpSocket> socket; QByteArray input;
};
QImage render(WorldView& view)
{
    QImage image(view.size(),QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent); view.render(&image); return image;
}
bool saveArtifact(const QImage& image,const QString& name)
{
    const auto directory=qEnvironmentVariable("MMO_QT_EDINBURGH_OUTSKIRTS_ARTIFACT_DIR");
    return directory.isEmpty() || (QDir().mkpath(directory)&&image.save(QDir(directory).filePath(name)));
}
QPointF plaza() { return {qreal(outskirts::Plaza.x),qreal(outskirts::Plaza.y)}; }
}

class EdinburghOutskirtsTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }

    void exactSevenProfileRefusesOldFiveAndSixBeforeLogin()
    {
        for (const auto required : {std::uint32_t(5),std::uint32_t(6)}) {
            OutskirtsPeer peer(required); QVERIFY(peer.listening);
            GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1);
            QVERIFY(session.login(peer.request())); QTRY_COMPARE(peer.clientBuild,std::uint32_t(7));
            QTRY_VERIFY(!session.busy); QCOMPARE(peer.logins,0);
            QVERIFY(!session.edinburghOutskirtsAccepted()); QVERIFY(!session.inGame); QVERIFY(!peer.invalid);
        }
    }
    void identityAndHeaderAloneNeverEnableExpandedScenery()
    {
        OutskirtsPeer peer; QVERIFY(peer.listening); GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        peer.header(outskirts::MapId,outskirts::Width,outskirts::Height,0);
        QTRY_COMPARE(session.mapWidth,outskirts::Width);
        QVERIFY(session.edinburghOutskirtsAccepted());
        QVERIFY(!session.edinburghCityLayoutReady()); QVERIFY(!session.edinburghOutskirtsLayoutReady()); QVERIFY(!peer.invalid);
    }

    void full360000TileFrameMayArriveInPiecesAndOnlyFinalByteAdmitsIt()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1); QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        peer.header(); QTRY_COMPARE(session.mapWidth,outskirts::Width);
        const auto data=grid(); QCOMPARE(data.size(),qsizetype(360000));
        const auto bytes=rawFrame(PacketType::S2C_MapData,data); const auto prefix=bytes.size()-1;
        peer.socket->write(bytes.left(prefix)); QTest::qWait(40);
        QVERIFY(!session.edinburghCityLayoutReady()); QVERIFY(!session.edinburghOutskirtsLayoutReady());
        peer.socket->write(bytes.right(1)); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady());
        QVERIFY(session.edinburghCityLayoutReady());
        QCOMPARE(session.tile(outskirts::CoreOffsetX+22,outskirts::CoreOffsetY+24),std::uint8_t(TileType::Water));
        QCOMPARE(session.tile(outskirts::CoreOffsetX+22,outskirts::CoreOffsetY+50),std::uint8_t(TileType::Path));
        QCOMPARE(session.tile(0,300),std::uint8_t(TileType::Wall));
        QCOMPARE(session.monsters.size(),0); QCOMPARE(session.townNpcs.size(),0); QVERIFY(!peer.invalid);
    }

    void singleMismatchesInFieldOrLastCellRevokeTheWholeLayout()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1); QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        const auto canonical=grid(); peer.header(); peer.tiles(canonical); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady());
        peer.header(); QTRY_VERIFY(!session.edinburghCityLayoutReady());
        auto changed=canonical; changed[100*int(outskirts::Width)+100]=char(TileType::Water); peer.tiles(changed);
        QTest::qWait(40); QVERIFY(session.inGame); QVERIFY(!session.edinburghOutskirtsLayoutReady());
        peer.header(); changed=canonical; changed[changed.size()-1]=char(TileType::Grass); peer.tiles(changed);
        QTest::qWait(40); QVERIFY(!session.edinburghCityLayoutReady());
        peer.header(); peer.tiles(canonical); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady()); QVERIFY(!peer.invalid);
    }

    void mapAndDimensionsMustMatchEvenWithCanonicalBytes()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1); QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        peer.header(4); peer.tiles(grid()); QTRY_COMPARE(session.mapId,std::uint32_t(4));
        QTest::qWait(40); QVERIFY(!session.edinburghOutskirtsLayoutReady());
        peer.header(outskirts::MapId,600,599,600*599); peer.tiles(QByteArray(600*599,char(TileType::Grass)));
        QTRY_COMPARE(session.mapHeight,std::uint32_t(599)); QTest::qWait(40);
        QVERIFY(session.inGame); QVERIFY(!session.edinburghCityLayoutReady()); QVERIFY(!peer.invalid);
    }

    void legacy200GridSurvivesTransitionsToAndFromExpandedGrid()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1); QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        peer.header(3,200,200,40000); peer.tiles(grid(false)); QTRY_VERIFY(session.edinburghCityLayoutReady());
        QVERIFY(!session.edinburghOutskirtsLayoutReady()); QCOMPARE(session.tile(22,24),std::uint8_t(TileType::Water));
        peer.header(); QTRY_VERIFY(!session.edinburghCityLayoutReady()); peer.tiles(grid()); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady());
        peer.header(3,200,200,40000); QTRY_VERIFY(!session.edinburghOutskirtsLayoutReady()); peer.tiles(grid(false));
        QTRY_VERIFY(session.edinburghCityLayoutReady()); QVERIFY(!session.edinburghOutskirtsLayoutReady()); QVERIFY(!peer.invalid);
    }

    void disconnectAndLogoutRetireExpandedAdmissionPermanently()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1); QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        peer.header(); peer.tiles(grid()); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady());
        peer.socket->disconnectFromHost(); QTRY_VERIFY(!session.inGame); QVERIFY(!session.edinburghCityLayoutReady());
        session.inGame=true; QVERIFY(!session.edinburghOutskirtsLayoutReady()); session.logout();
        QVERIFY(!session.edinburghCityLayoutReady()); QVERIFY(!session.edinburghOutskirtsLayoutReady());
    }

    void translatedCityAndOpenFieldsRenderWithAuthoritativeLevelOneSlimeOnly()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1); QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame);
        peer.header(); peer.tiles(grid()); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady());
        peer.move(plaza()); QTRY_COMPARE(session.local.position,plaza());
        WorldView view(session); view.resize(1000,700); QCOMPARE(view.mapTitle(),QStringLiteral("愛丁堡城"));
        QVERIFY((view.projectWorld(plaza())-QPointF(500,350)).manhattanLength()<0.01);
        QVERIFY((view.unprojectScreen(view.projectWorld(plaza()+QPointF(13,7)))-plaza()-QPointF(13,7)).manhattanLength()<0.01);
        QVERIFY(saveArtifact(render(view),QStringLiteral("outskirts-city-plaza.png")));
        const QPointF westGate(outskirts::CoreOffsetX+25,outskirts::CoreOffsetY+50);
        peer.move(westGate); QTRY_COMPARE(session.local.position,westGate);
        QVERIFY(saveArtifact(render(view),QStringLiteral("outskirts-west-bridge.png")));
        const QPointF field(100,110); peer.move(field); QTRY_COMPARE(session.local.position,field);
        QCOMPARE(view.mapTitle(),QStringLiteral("愛丁堡郊野"));
        QCOMPARE(session.monsters.size(),0); QCOMPARE(session.townNpcs.size(),0);
        peer.send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{7001,0,103,111,1,30,30});
        QTRY_VERIFY(session.monsters.contains(7001)); QCOMPARE(session.monsters[7001].level,std::uint16_t(1));
        QCOMPARE(session.monsters[7001].type,std::uint8_t(0));
        QVERIFY(saveArtifact(render(view),QStringLiteral("outskirts-field-level1-slime.png")));
        QCOMPARE(session.monsters.size(),1); QCOMPARE(session.townNpcs.size(),0);
        const QPointF oldPerimeter(outskirts::CoreOffsetX,outskirts::Plaza.y);
        peer.move(oldPerimeter); QTRY_COMPARE(session.local.position,oldPerimeter);
        QCOMPARE(session.tile(int(oldPerimeter.x()),int(oldPerimeter.y())),std::uint8_t(TileType::Path));
        QVERIFY(saveArtifact(render(view),QStringLiteral("outskirts-old-perimeter-open.png"))); QVERIFY(!peer.invalid);
    }

    void npcNavigationStartsBeyondOld200BoundsAndCrossesFormerPerimeter()
    {
        OutskirtsPeer peer; GameSession session(EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame&&session.townAccepted());
        peer.header(); peer.tiles(grid()); QTRY_VERIFY(session.edinburghOutskirtsLayoutReady());
        const QPointF start(outskirts::CoreOffsetX-2,outskirts::Plaza.y+0.5);
        const QPointF target(outskirts::CoreOffsetX+5,outskirts::Plaza.y+0.5);
        peer.move(start); peer.npc(target); QTRY_COMPARE(session.local.position,start); QTRY_VERIFY(session.townNpcs.contains(1001));
        WorldView view(session); view.resize(1000,700);
        QVERIFY(start.x()>200); QVERIFY(view.approachTownNpc(1001)); QVERIFY(view.hasMoveDestination());
        view.stopActions(); QVERIFY(!view.hasMoveDestination()); QVERIFY(!peer.invalid);
    }
};
QTEST_MAIN(EdinburghOutskirtsTests)
#include "qt_edinburgh_outskirts_tests.moc"
