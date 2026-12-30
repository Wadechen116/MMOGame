#include "ReleaseHelloFixture.h"
#include "GameSession.h"
#include "WorldView.h"
#include "UiLocalization.h"
#include "AppFonts.h"
#include <EdinburghCityLayout.h>
#include <CompanionEffects.h>
#include <QPointer>
#include <QDir>
#include <QImage>
#include <QTcpServer>
#include <QtTest>
#include <cstring>

using namespace mmo::qtclient;
namespace {
QByteArray rawFrame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,std::uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<class T> QByteArray frame(PacketType type,const T& value)
{ return rawFrame(type,QByteArray(reinterpret_cast<const char*>(&value),sizeof value)); }
QByteArray cityGrid()
{
    QByteArray data(int(EdinburghCityLayout::Width*EdinburghCityLayout::Height),char(0));
    for (int y=0;y<int(EdinburghCityLayout::Height);++y)
        for (int x=0;x<int(EdinburghCityLayout::Width);++x)
            data[y*int(EdinburghCityLayout::Width)+x]=char(EdinburghCityLayout::TileAt(x,y));
    return data;
}
class CityPeer : public QObject {
public:
    CityPeer()
    {
        listening=server.listen(QHostAddress::LocalHost,0);
        connect(&server,&QTcpServer::newConnection,this,[this] {
            socket=server.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                input+=socket->readAll();
                while(input.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{};
                    const auto state=PacketValidation::InspectClientPacket(input.constData(),std::size_t(input.size()),header);
                    if(state==PacketValidation::FrameStatus::Incomplete)return;
                    if(state==PacketValidation::FrameStatus::Invalid){invalid=true;socket->abort();return;}
                    const auto body=input.mid(sizeof header,header.size);input.remove(0,qsizetype(sizeof header)+header.size);
                    if(test::ReplyReleaseHello(socket,header.type,body))continue;
                    if(header.type==PacketType::C2S_Login) {
                        S2C_LoginResult result{};result.success=1;result.accountId=42;send(PacketType::S2C_LoginResult,result);
                    } else if(header.type==PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
                        send(PacketType::S2C_MapData,S2C_MapData{1,100,100,0});
                        S2C_PlayerEnter player{};player.playerId=42;player.level=1;player.x=player.y=50;
                        std::memcpy(player.name,"CityHero",8);send(PacketType::S2C_PlayerEnter,player);
                        send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,50,50,10,5});
                    } else if(header.type==PacketType::C2S_Heartbeat)socket->write(rawFrame(PacketType::S2C_HeartbeatAck,body));
                }
            });
        });
    }
    template<class T> void send(PacketType type,const T& value){socket->write(frame(type,value));}
    void header(std::uint32_t id=3,std::uint32_t width=200,std::uint32_t height=200,std::uint32_t count=40000)
    {send(PacketType::S2C_MapData,S2C_MapData{id,width,height,count});}
    void grid(const QByteArray& data){socket->write(rawFrame(PacketType::S2C_MapData,data));}
    LoginRequest request()const {
        LoginRequest r;r.port=server.serverPort();r.username=QStringLiteral("city_tester");
        r.password=QStringLiteral("secret123");r.character=QStringLiteral("CityHero");return r;
    }
    bool listening=false,invalid=false;
    QTcpServer server;QPointer<QTcpSocket> socket;QByteArray input;
};
}
class EdinburghSessionTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase(){configureOffscreenFonts();}
    void mapIdentityWithoutCompleteGridCannotEnableCastle()
    {
        CityPeer peer;QVERIFY(peer.listening);GameSession session;QVERIFY(session.login(peer.request()));
        QTRY_VERIFY(session.inGame);QVERIFY(!session.edinburghCityLayoutReady());
        peer.header(3,200,200,0);QTRY_COMPARE(session.mapId,std::uint32_t(3));
        QVERIFY(!session.edinburghCityLayoutReady());QVERIFY(!peer.invalid);
    }
    void completeCanonicalGridIsRequiredAndHeaderRetiresPreviousLayout()
    {
        CityPeer peer;GameSession session;QVERIFY(session.login(peer.request()));QTRY_VERIFY(session.inGame);
        peer.header();QTRY_COMPARE(session.mapId,std::uint32_t(3));QVERIFY(!session.edinburghCityLayoutReady());
        const auto data=cityGrid();const auto bytes=rawFrame(PacketType::S2C_MapData,data);
        peer.socket->write(bytes.left(bytes.size()/2));QTest::qWait(30);QVERIFY(!session.edinburghCityLayoutReady());
        peer.socket->write(bytes.mid(bytes.size()/2));QTRY_VERIFY(session.edinburghCityLayoutReady());
        const auto artifactDirectory=qEnvironmentVariable("MMO_QT_EDINBURGH_ARTIFACT_DIR");
        if(!artifactDirectory.isEmpty()) {
            QVERIFY(QDir().mkpath(artifactDirectory));
            UiTranslator translator;qApp->installTranslator(&translator);
            WorldView view(session);view.resize(1000,700);
            QImage image(view.size(),QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);view.render(&image);
            const bool saved=image.save(QDir(artifactDirectory).filePath(QStringLiteral("edinburgh-worldview.png")));
            qApp->removeTranslator(&translator);QVERIFY(saved);
        }
        QCOMPARE(session.tile(22,24),std::uint8_t(TileType::Water));
        QCOMPARE(session.tile(22,50),std::uint8_t(TileType::Path));
        peer.header();QTRY_VERIFY(!session.edinburghCityLayoutReady());
        auto changed=data;changed[24*200+22]=char(TileType::Grass);peer.grid(changed);
        QTest::qWait(50);QVERIFY(session.inGame);QVERIFY(!session.edinburghCityLayoutReady());
        peer.header();peer.grid(data);QTRY_VERIFY(session.edinburghCityLayoutReady());
        QVERIFY(!peer.invalid);
    }
    void dimensionsAndOtherMapRejectIdenticalContent()
    {
        CityPeer peer;GameSession session;QVERIFY(session.login(peer.request()));QTRY_VERIFY(session.inGame);
        peer.header(4);peer.grid(cityGrid());QTRY_COMPARE(session.mapId,std::uint32_t(4));
        QTest::qWait(30);QVERIFY(!session.edinburghCityLayoutReady());
        peer.header(3,100,100,10000);peer.grid(QByteArray(10000,char(TileType::Grass)));
        QTRY_COMPARE(session.mapWidth,std::uint32_t(100));QVERIFY(!session.edinburghCityLayoutReady());
        QVERIFY(session.inGame);QVERIFY(!peer.invalid);
    }
    void disconnectAndLogoutRevokeAcceptedLayout()
    {
        CityPeer peer;GameSession session;QVERIFY(session.login(peer.request()));QTRY_VERIFY(session.inGame);
        peer.header();peer.grid(cityGrid());QTRY_VERIFY(session.edinburghCityLayoutReady());
        peer.socket->disconnectFromHost();QTRY_VERIFY(!session.inGame);QVERIFY(!session.edinburghCityLayoutReady());
        session.inGame=true;QVERIFY(!session.edinburghCityLayoutReady()); // stale bytes cannot revive a retired latch
        session.logout();QVERIFY(!session.edinburghCityLayoutReady());
    }
};
QTEST_MAIN(EdinburghSessionTests)
#include "qt_edinburgh_session_tests.moc"
