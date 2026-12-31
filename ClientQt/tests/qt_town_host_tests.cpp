#include "GameWindow.h"
#include "AppFonts.h"
#include <ClientReleaseRules.h>
#include <EdinburghCityLayout.h>
#include <TownServicesWire.h>
#include <QComboBox>
#include <QDialog>
#include <QImage>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QStandardItemModel>
#include <QTableWidget>
#include <QTabWidget>
#include <QTcpServer>
#include <QtTest>
#include <cmath>
#include <cstring>

using namespace mmo::qtclient;
namespace tw=TownServicesWire;
namespace {
QByteArray rawFrame(PacketType type,const QByteArray& body)
{const PacketHeader h{type,std::uint32_t(body.size())};return QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+body;}
template<class T> QByteArray frame(PacketType type,const T& v)
{return rawFrame(type,QByteArray(reinterpret_cast<const char*>(&v),sizeof v));}
QByteArray cityGrid()
{
    QByteArray data(40000,char(0));
    for(int y=0;y<200;++y)for(int x=0;x<200;++x)data[y*200+x]=char(EdinburghCityLayout::TileAt(x,y));
    return data;
}
class TownPeer:public QObject {
public:
    TownPeer()
    {
        listening=server.listen(QHostAddress::LocalHost,0);
        connect(&server,&QTcpServer::newConnection,this,[this] {
            socket=server.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                input+=socket->readAll();
                while(input.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{};std::memcpy(&h,input.constData(),sizeof h);
                    if(h.size>1024*1024){invalid=true;socket->abort();return;}
                    if(input.size()<qsizetype(sizeof h)+h.size)return;
                    const auto body=input.mid(sizeof h,h.size);input.remove(0,qsizetype(sizeof h)+h.size);
                    const auto op=std::uint16_t(h.type);
                    if(op>=81&&op<=84) {
                        if(!TownFeatureProfile::AllowsClientFrame(TownFeatureProfile::Profile::DevelopmentTownV1,5,op,std::size_t(body.size()))) {invalid=true;socket->abort();return;}
                    } else {
                        PacketHeader checked{};
                        const auto bytes=rawFrame(h.type,body);
                        if(PacketValidation::InspectClientPacket(bytes.constData(),std::size_t(bytes.size()),checked)!=PacketValidation::FrameStatus::Ready){invalid=true;socket->abort();return;}
                    }
                    handle(h.type,body);
                }
            });
        });
    }
    template<class T> void send(PacketType t,const T& v){socket->write(frame(t,v));}
    template<class Body,class T> void town(std::uint16_t op,const T& v)
    {
        Body bytes{};if(!tw::Encode(v,bytes)){invalid=true;return;}
        socket->write(rawFrame(PacketType(op),QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
    }
    void spawn()
    {
        tw::NpcSpawn npc;npc.npcId=1001;npc.mapId=3;npc.x=npcX;npc.y=npcY;npc.services=tw::Shop;npc.shopTableId=1;
        npc.facing=180;npc.radius=npcRadius;if(!tw::MakeName("Town Armsmaster",npc.name)){invalid=true;return;}
        town<tw::NpcSpawnBody>(tw::kNpcSpawnOpcode,npc);
    }
    void open(const tw::Interact& request)
    {
        town<tw::DialogOpenBody>(tw::kDialogOpenOpcode,tw::DialogOpen{request.requestId,1001,9001,tw::Shop,1});
        tw::Offer offer;offer.itemId=2001;tw::MakeName("Training Sword",offer.name);offer.itemType=ItemType::Weapon;
        offer.weaponClass=WeaponClass::OneHandSword;offer.requiredLevel=1;offer.classMask=1;offer.quantityLimit=9999;
        offer.goldPrice=12;offer.currencies=1;tw::ShopList shop{1001,9001,1,{offer}};
        std::vector<std::uint8_t> bytes;if(!tw::Encode(shop,bytes)){invalid=true;return;}
        socket->write(rawFrame(PacketType::S2C_TownShopList,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
        town<tw::WalletBody>(tw::kWalletOpcode,tw::Wallet{1,{2000,points}});
    }
    void completeBuy()
    {
        tw::ServiceResult result;result.requestId=buy.requestId;result.npcId=1001;result.contextId=9001;
        result.operation=tw::Operation::Buy;result.code=tw::ResultCode::Ok;result.inventoryRevision=2;result.walletRevision=2;
        result.balance={2000-12*buy.quantity,points};result.inventorySlot=0;
        result.item.instanceUid=0xf000000000000123ULL;result.item.itemId=2001;result.item.quantity=buy.quantity;
        town<tw::ServiceResultBody>(tw::kServiceResultOpcode,result);
        town<tw::WalletBody>(tw::kWalletOpcode,tw::Wallet{2,result.balance});
    }
    void moveLocal(float x,float y)
    {localX=x;localY=y;send(PacketType::S2C_PlayerMove,S2C_PlayerMove{42,x,y,3});}
    void handle(PacketType type,const QByteArray& body)
    {
        if(type==PacketType::C2S_ClientHello) {
            C2S_ClientHello hello{};if(!ClientReleaseRules::DecodeHello(body.constData(),std::size_t(body.size()),hello)){invalid=true;return;}
            const auto result=ClientReleaseRules::ResultFor(hello,5);ClientReleaseRules::ResultBytes bytes{};
            ClientReleaseRules::EncodeResult(result,bytes);
            socket->write(rawFrame(PacketType::S2C_HelloResult,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
        } else if(type==PacketType::C2S_Login) {
            S2C_LoginResult result{};result.success=1;result.accountId=42;send(PacketType::S2C_LoginResult,result);
        } else if(type==PacketType::C2S_CreateCharacter) {
            send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
            send(PacketType::S2C_MapData,S2C_MapData{3,200,200,40000});socket->write(rawFrame(PacketType::S2C_MapData,cityGrid()));
            S2C_PlayerEnter player{};player.playerId=42;player.level=1;player.x=localX;player.y=localY;std::memcpy(player.name,"TownHero",8);
            send(PacketType::S2C_PlayerEnter,player);send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,50,50,10,5});
            spawn();town<tw::WalletBody>(tw::kWalletOpcode,tw::Wallet{1,{2000,points}});
        } else if(type==PacketType::C2S_Heartbeat) socket->write(rawFrame(PacketType::S2C_HeartbeatAck,body));
        else if(type==PacketType::C2S_Move) {
            C2S_Move move{};std::memcpy(&move,body.constData(),sizeof move);++moves;
            constexpr float radius=20.0f/64.0f;
            for(const auto offset:{QPointF(-radius,-radius),QPointF(radius,-radius),QPointF(-radius,radius),QPointF(radius,radius)})
                if(!EdinburghCityLayout::Walkable(EdinburghCityLayout::TileAt(int(std::floor(move.x+offset.x())),int(std::floor(move.y+offset.y())))))badMove=true;
            moveLocal(move.x,move.y);
        } else if(type==PacketType::C2S_TownNpcInteract) {
            tw::Interact request;if(!tw::Decode(body.constData(),std::size_t(body.size()),request)){invalid=true;return;}
            ++interactions;moveCountAtInteract=moves;
            if(std::hypot(qreal(localX)-npcX,qreal(localY)-npcY)>npcRadius+0.01)badRange=true;
            open(request);
        } else if(type==PacketType::C2S_TownShopBuy) {
            if(!tw::Decode(body.constData(),std::size_t(body.size()),buy)){invalid=true;return;}
            ++buys;if(!holdBuy)completeBuy();
        } else if(type==PacketType::C2S_TownNpcClose) {
            tw::CloseRequest request;if(!tw::Decode(body.constData(),std::size_t(body.size()),request)){invalid=true;return;}
            town<tw::DialogCloseBody>(tw::kDialogCloseOpcode,tw::DialogClose{1001,9001,tw::CloseReason::PlayerClosed});
        }
    }
    LoginRequest request()const
    {LoginRequest r;r.port=server.serverPort();r.username=QStringLiteral("town_host");r.password=QStringLiteral("fixture123");r.character=QStringLiteral("TownHero");return r;}
    bool listening=false,invalid=false,holdBuy=false,badRange=false,badMove=false;
    float localX=50,localY=50,npcX=52,npcY=50,npcRadius=3;
    int interactions=0,buys=0,moves=0,moveCountAtInteract=0;
    std::uint64_t points=(std::uint64_t{1}<<40)+9;
    tw::Buy buy{};QTcpServer server;QPointer<QTcpSocket> socket;QByteArray input;
};
WorldView* world(GameWindow& window){return dynamic_cast<WorldView*>(window.findChild<QWidget*>(QStringLiteral("worldView")));}
QImage render(WorldView& view)
{QImage image(view.size(),QImage::Format_ARGB32_Premultiplied);image.fill(Qt::transparent);view.render(&image);return image;}
}

class TownHostTests:public QObject {
    Q_OBJECT
private slots:
    void initTestCase(){configureOffscreenFonts();}
    void defaultClassSelectorKeepsUnsupportedSniperDisabled()
    {
        GameWindow window;auto* selector=window.findChild<QComboBox*>(QStringLiteral("townClassSelector"));QVERIFY(selector);QCOMPARE(selector->count(),5);
        auto* model=qobject_cast<QStandardItemModel*>(selector->model());QVERIFY(model);QVERIFY(!model->item(4)->isEnabled());
    }
    void clickNpcOpensShopAndPurchaseWaitsForAuthority()
    {
        TownPeer peer;peer.holdBuy=true;QVERIFY(peer.listening);
        GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townAccepted()&&window.session().townNpcs.contains(1001));
        auto* view=world(window);QVERIFY(view);QVERIFY(window.session().edinburghCityLayoutReady());
        const auto point=view->projectWorld(window.session().townNpcs[1001].position).toPoint()+QPoint(0,-24);
        QTest::mouseClick(view,Qt::LeftButton,Qt::NoModifier,point);QTRY_COMPARE(peer.interactions,1);
        auto* dialog=window.findChild<QDialog*>(QStringLiteral("townServiceDialog"));QVERIFY(dialog);QTRY_VERIFY(dialog->isVisible());
        auto* rows=dialog->findChild<QTableWidget*>(QStringLiteral("townShopItems"));QVERIFY(rows);QTRY_COMPARE(rows->rowCount(),1);rows->setCurrentCell(0,0);
        auto* buy=dialog->findChild<QPushButton*>(QStringLiteral("townBuy"));QVERIFY(buy);QTRY_VERIFY(buy->isEnabled());
        auto* points=dialog->findChild<QLabel*>(QStringLiteral("townPoints"));QVERIFY(points);QVERIFY(points->text().contains(QString::number(qulonglong(peer.points))));
        QTest::mouseClick(buy,Qt::LeftButton);QTRY_COMPARE(peer.buys,1);QCOMPARE(window.session().townWallet.balance.gold,std::uint64_t(2000));QVERIFY(!buy->isEnabled());
        peer.completeBuy();QTRY_COMPARE(window.session().townWallet.balance.gold,std::uint64_t(1988));
        QCOMPARE(window.session().townInventory[0].instanceUid,std::uint64_t(0xf000000000000123ULL));QVERIFY(!peer.invalid);
    }
    void distantNpcApproachUsesOrdinaryMovementBeforeInteraction()
    {
        TownPeer peer;peer.npcX=56;peer.npcRadius=1.5;
        GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townNpcs.contains(1001));auto* view=world(window);QVERIFY(view);
        QVERIFY(view->approachTownNpc(1001));QVERIFY(view->hasMoveDestination());
        QTRY_COMPARE_WITH_TIMEOUT(peer.interactions,1,10000);QVERIFY(peer.moveCountAtInteract>0);QVERIFY(!peer.badRange);QVERIFY(!peer.badMove);QVERIFY(!peer.invalid);
    }
    void disconnectClosesShopAndForcedButtonCannotSend()
    {
        TownPeer peer;GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townNpcs.contains(1001));QVERIFY(world(window)->approachTownNpc(1001));
        QTRY_VERIFY(window.session().townDialogOpen);auto* dialog=window.findChild<QDialog*>(QStringLiteral("townServiceDialog"));QVERIFY(dialog);
        auto* buy=dialog->findChild<QPushButton*>(QStringLiteral("townBuy"));QVERIFY(buy);
        peer.socket->disconnectFromHost();QTRY_VERIFY(!window.session().inGame);QVERIFY(!dialog->isVisible());QVERIFY(!buy->isEnabled());
        QVERIFY(QMetaObject::invokeMethod(buy,"clicked",Qt::DirectConnection,Q_ARG(bool,false)));QCOMPARE(peer.buys,0);
    }
    void aoiDespawnRemovesTheRenderedNpcAndSelection()
    {
        TownPeer peer;GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townNpcs.contains(1001));auto* view=world(window);QVERIFY(view);
        const auto foot=view->projectWorld(window.session().townNpcs[1001].position).toPoint();const auto before=render(*view);
        peer.town<tw::NpcDespawnBody>(tw::kNpcDespawnOpcode,tw::NpcDespawn{1001});QTRY_VERIFY(window.session().townNpcs.isEmpty());
        const auto after=render(*view);int changed=0;const auto area=QRect(foot+QPoint(-18,-50),QSize(36,52)).intersected(after.rect());
        for(int y=area.top();y<=area.bottom();++y)for(int x=area.left();x<=area.right();++x)if(before.pixel(x,y)!=after.pixel(x,y))++changed;
        QVERIFY(changed>60);QCOMPARE(view->selectedTownNpc(),std::uint32_t(0));
    }
    void cityMovementPredictionStopsBeforeMoat()
    {
        TownPeer peer;GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().edinburghCityLayoutReady());auto* view=world(window);QVERIFY(view);
        peer.moveLocal(21.5f,47.5f);QTRY_VERIFY(std::abs(window.session().local.position.x()-21.5)<0.01);
        view->setFocus();QTest::keyPress(view,Qt::Key_D);QTest::qWait(600);QTest::keyRelease(view,Qt::Key_D);
        QVERIFY(peer.moves>0);QVERIFY(!peer.badMove);QVERIFY(peer.localX<22.0f-20.0f/64.0f);
    }
    void unknownEquipmentMetadataKeepsAuthoritativeUidVisible()
    {
        TownPeer peer;GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townNpcs.contains(1001));QVERIFY(world(window)->approachTownNpc(1001));QTRY_VERIFY(window.session().townDialogOpen);
        tw::Equipment gear;gear.revision=1;gear.entries[3].instanceUid=0xe000000000000009ULL;gear.entries[3].itemId=3001;gear.entries[3].quantity=1;
        peer.town<tw::EquipmentBody>(tw::kEquipmentOpcode,gear);QTRY_VERIFY(window.session().townEquipmentKnown);
        auto* table=window.findChild<QTableWidget*>(QStringLiteral("townAuthoritativeEquipment"));QVERIFY(table);QCOMPARE(table->rowCount(),20);
        QCOMPARE(table->item(3,1)->text(),QStringLiteral("Item 3001"));QCOMPARE(table->columnCount(),3);QCOMPARE(table->item(3,1)->data(Qt::UserRole).toULongLong(),qulonglong(0xe000000000000009ULL));
        QVERIFY(!(table->item(17,0)->flags()&Qt::ItemIsEnabled));
        auto* tabs=window.findChild<QTabWidget*>(QStringLiteral("townTabs"));QVERIFY(tabs);QVERIFY(!tabs->isTabVisible(1));
    }
    void rotatedCameraStillSelectsAuthoritativeNpc()
    {
        TownPeer peer;GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);window.show();window.setLoginRequest(peer.request());window.startLogin();
        QTRY_VERIFY(window.session().inGame&&window.session().townNpcs.contains(1001));auto* view=world(window);QVERIFY(view);
        QTest::mousePress(view,Qt::RightButton,Qt::NoModifier,QPoint(100,100));QTest::mouseMove(view,QPoint(180,110));QTest::mouseRelease(view,Qt::RightButton,Qt::NoModifier,QPoint(180,110));
        QVERIFY(std::abs(view->cameraYaw())>0.1);const auto foot=view->projectWorld(window.session().townNpcs[1001].position).toPoint();
        QTest::mouseClick(view,Qt::LeftButton,Qt::NoModifier,foot+QPoint(0,-24));QTRY_COMPARE(peer.interactions,1);QVERIFY(!peer.badRange);QVERIFY(!peer.invalid);
    }
};
QTEST_MAIN(TownHostTests)
#include "qt_town_host_tests.moc"
