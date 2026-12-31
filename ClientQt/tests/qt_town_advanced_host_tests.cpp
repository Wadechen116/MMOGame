#include "GameWindow.h"
#include "AppFonts.h"
#include <ClientReleaseRules.h>
#include <EdinburghCityLayout.h>
#include <QDialog>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QTcpServer>
#include <QTcpSocket>
#include <QtTest>
#include <cstring>

using namespace mmo::qtclient;
namespace {
namespace aw=TownAdvancedWire;
namespace tw=TownServicesWire;
QByteArray frame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,std::uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<class T> QByteArray legacy(PacketType type,const T& value)
{ return frame(type,QByteArray(reinterpret_cast<const char*>(&value),sizeof value)); }

class AdvancedHostPeer : public QObject {
public:
    explicit AdvancedHostPeer(std::uint32_t required=6) : requiredBuild(required)
    {
        listening=server.listen(QHostAddress::LocalHost,0);
        connect(&server,&QTcpServer::newConnection,this,[this] {
            socket=server.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                input+=socket->readAll();
                while (input.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{}; std::memcpy(&header,input.constData(),sizeof header);
                    if (header.size>1024*1024) { invalid=true; socket->abort(); return; }
                    if (input.size()<qsizetype(sizeof header)+header.size) return;
                    const auto body=input.mid(sizeof header,header.size); input.remove(0,qsizetype(sizeof header)+header.size);
                    handle(header.type,body);
                }
            });
        });
    }
    template<class T> void send(PacketType type,const T& value) { socket->write(legacy(type,value)); }
    template<class Body,class T> void advanced(std::uint16_t opcode,const T& value)
    {
        Body body{}; if (!aw::Encode(value,body)) { invalid=true; return; }
        socket->write(frame(PacketType(opcode),QByteArray(reinterpret_cast<const char*>(body.data()),qsizetype(body.size()))));
    }
    void enter()
    {
        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
        send(PacketType::S2C_MapData,S2C_MapData{3,200,200,40000});
        QByteArray grid(40000,char(0));
        for (int y=0;y<200;++y) for (int x=0;x<200;++x) grid[y*200+x]=char(EdinburghCityLayout::TileAt(x,y));
        socket->write(frame(PacketType::S2C_MapData,grid));
        S2C_PlayerEnter player{}; player.playerId=42; player.level=1; player.x=50; player.y=50;
        std::memcpy(player.name,"AdvancedHero",12); send(PacketType::S2C_PlayerEnter,player);
        send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,50,100,10,50,10,5});
        aw::NpcSpawnV2 npc{}; npc.npcId=1011; npc.mapId=3; npc.x=52; npc.y=50; npc.radius=3;
        npc.services=aw::Goddess; aw::MakeName("Starlight Goddess",npc.name);
        advanced<aw::NpcSpawnV2Body>(aw::kNpcSpawnV2Opcode,npc);
    }
    void finishRestore(aw::GoddessCode code=aw::GoddessCode::Ok)
    {
        aw::GoddessResult result{restore.requestId,restore.npcId,restore.contextId,code,0,0};
        advanced<aw::GoddessResultBody>(aw::kGoddessResultOpcode,result);
    }
    void handle(PacketType type,const QByteArray& body)
    {
        if (type==PacketType::C2S_ClientHello) {
            C2S_ClientHello hello{};
            if (!ClientReleaseRules::DecodeHello(body.constData(),std::size_t(body.size()),hello)) { invalid=true; return; }
            clientBuild=hello.clientBuild;
            const auto result=ClientReleaseRules::ResultFor(hello,requiredBuild); ClientReleaseRules::ResultBytes bytes{};
            if (!ClientReleaseRules::EncodeResult(result,bytes)) { invalid=true; return; }
            socket->write(frame(PacketType::S2C_HelloResult,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
        } else if (type==PacketType::C2S_Login) {
            ++logins; S2C_LoginResult result{}; result.success=1; result.accountId=42; send(PacketType::S2C_LoginResult,result);
        } else if (type==PacketType::C2S_CreateCharacter) enter();
        else if (type==PacketType::C2S_Heartbeat) socket->write(frame(PacketType::S2C_HeartbeatAck,body));
        else if (std::uint16_t(type)==tw::kInteractOpcode) {
            tw::Interact request{}; if (!tw::Decode(body.constData(),std::size_t(body.size()),request)) { invalid=true; return; }
            ++interactions;
            advanced<aw::DialogOpenV2Body>(aw::kDialogOpenV2Opcode,aw::DialogOpenV2{request.requestId,1011,9001,aw::Goddess,0});
        } else if (std::uint16_t(type)==aw::kGoddessRestoreOpcode) {
            if (!aw::Decode(body.constData(),std::size_t(body.size()),restore)) { invalid=true; return; }
            ++restores;
        } else if (std::uint16_t(type)>=85 && std::uint16_t(type)<=88) ++unexpectedAdvanced;
    }
    LoginRequest request() const
    {
        LoginRequest value; value.port=server.serverPort(); value.username=QStringLiteral("advanced_host");
        value.password=QStringLiteral("fixture123"); value.character=QStringLiteral("AdvancedHero"); return value;
    }
    QTcpServer server; QPointer<QTcpSocket> socket; QByteArray input;
    bool listening=false,invalid=false; std::uint32_t requiredBuild=6,clientBuild=0;
    int logins=0,interactions=0,restores=0,unexpectedAdvanced=0; aw::GoddessRestore restore{};
};
TownAdvancedPanel* panel(GameWindow& window)
{
    auto* dialog=window.findChild<QDialog*>(QStringLiteral("townServiceDialog"));
    return dialog ? dynamic_cast<TownAdvancedPanel*>(dialog->findChild<QWidget*>(QStringLiteral("townAdvancedPanel"))) : nullptr;
}
void forceClick(TownAdvancedPanel& widget,const char* object)
{
    auto* button=widget.findChild<QPushButton*>(QString::fromLatin1(object)); QVERIFY(button);
    QVERIFY(QMetaObject::invokeMethod(button,"clicked",Qt::DirectConnection,Q_ARG(bool,false)));
}
}

class TownAdvancedHostTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }

    void constructorsKeepAdvancedActionsHiddenUntilExactAcceptance()
    {
        GameWindow standard; GameWindow town(TownFeatureProfile::Profile::DevelopmentTownV1);
        GameWindow advanced(TownAdvancedProfile::Profile::DevelopmentTownV2);
        for (auto* window : {&standard,&town,&advanced}) {
            auto* widget=panel(*window); QVERIFY(widget); QVERIFY(widget->isHidden());
            QVERIFY(!window->session().advancedTownAccepted()); QVERIFY(!widget->view().accepted);
            for (const auto* object : {"advancedRestore","advancedBuy","advancedSummon","advancedDismiss"}) forceClick(*widget,object);
            QVERIFY(!window->session().townRequestPending()); QCOMPARE(window->session().townLastRequestId,std::uint64_t(0));
        }
    }

    void exactSixGoddessDialogBindsCallbackAndWaitsWithoutPredictingVitals()
    {
        AdvancedHostPeer peer; QVERIFY(peer.listening);
        GameWindow window(TownAdvancedProfile::Profile::DevelopmentTownV2); window.show();
        window.setLoginRequest(peer.request()); window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().advancedTownAccepted()&&window.session().townNpcs.contains(1011));
        QCOMPARE(peer.clientBuild,std::uint32_t(6)); QVERIFY(!peer.invalid);
        auto* widget=panel(window); QVERIFY(widget); QVERIFY(widget->isHidden());
        QVERIFY(window.session().interactTownNpc(1011)); QTRY_VERIFY(window.session().townDialogOpen);
        auto* dialog=window.findChild<QDialog*>(QStringLiteral("townServiceDialog")); QVERIFY(dialog);
        QTRY_VERIFY(dialog->isVisible()); QTRY_VERIFY(widget->isVisible());
        QVERIFY(widget->view().accepted); QCOMPARE(widget->view().services,aw::Goddess);
        auto* restore=widget->findChild<QPushButton*>(QStringLiteral("advancedRestore")); QVERIFY(restore); QVERIFY(restore->isEnabled());
        forceClick(*widget,"advancedRestore"); QTRY_COMPARE(peer.restores,1);
        QCOMPARE(peer.restore.npcId,std::uint32_t(1011)); QCOMPARE(peer.restore.contextId,std::uint64_t(9001));
        QVERIFY(window.session().townRequestPending()); QVERIFY(!restore->isEnabled());
        QCOMPARE(window.session().local.hp,50); QCOMPARE(window.session().local.mp,10);
        forceClick(*widget,"advancedRestore"); QTest::qWait(20); QCOMPARE(peer.restores,1);
        peer.finishRestore(); QTRY_VERIFY(!window.session().townRequestPending());
        QCOMPARE(window.session().local.hp,50); QCOMPARE(window.session().local.mp,10);
        QVERIFY(widget->findChild<QLabel*>(QStringLiteral("advancedStatus"))->text().contains(QStringLiteral("伺服器已確認")));
        QVERIFY(!peer.invalid); QCOMPARE(peer.unexpectedAdvanced,0);
    }

    void disconnectRevokesHostPanelAndForcedSignalsCannotSend()
    {
        AdvancedHostPeer peer; QVERIFY(peer.listening);
        GameWindow window(TownAdvancedProfile::Profile::DevelopmentTownV2); window.show(); window.setLoginRequest(peer.request()); window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townNpcs.contains(1011));
        QVERIFY(window.session().interactTownNpc(1011)); QTRY_VERIFY(window.session().townDialogOpen);
        auto* widget=panel(window); QVERIFY(widget); QTRY_VERIFY(widget->isVisible());
        peer.socket->disconnectFromHost(); QTRY_VERIFY(!window.session().inGame);
        QVERIFY(widget->isHidden()); QVERIFY(!widget->view().accepted);
        for (const auto* object : {"advancedRestore","advancedBuy","advancedSummon","advancedDismiss"}) forceClick(*widget,object);
        QTest::qWait(20); QCOMPARE(peer.restores,0); QCOMPARE(peer.unexpectedAdvanced,0); QVERIFY(!window.session().townRequestPending());
    }

    void advancedProfileRefusesTownFiveHelloBeforeLoginOrAnyService()
    {
        AdvancedHostPeer peer(5); QVERIFY(peer.listening);
        GameWindow window(TownAdvancedProfile::Profile::DevelopmentTownV2); window.setLoginRequest(peer.request()); window.startLogin();
        QTRY_COMPARE(peer.clientBuild,std::uint32_t(6)); QTRY_VERIFY(!window.session().busy);
        QVERIFY(!window.session().inGame); QVERIFY(!window.session().advancedTownAccepted()); QCOMPARE(peer.logins,0);
        auto* widget=panel(window); QVERIFY(widget); QVERIFY(widget->isHidden());
        forceClick(*widget,"advancedRestore"); QCOMPARE(peer.restores,0); QCOMPARE(peer.unexpectedAdvanced,0); QVERIFY(!peer.invalid);
    }
};
QTEST_MAIN(TownAdvancedHostTests)
#include "qt_town_advanced_host_tests.moc"
