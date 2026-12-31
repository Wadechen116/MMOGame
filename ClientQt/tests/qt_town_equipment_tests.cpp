#include "GameWindow.h"
#include <QPushButton>
#include <QTableWidget>
#include <QTabWidget>
#include <QLabel>
#include "AppFonts.h"
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <cstring>
#include <limits>
#include <type_traits>

using namespace mmo::qtclient;
namespace tw = TownServicesWire;
namespace {
QByteArray frame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<class T> QByteArray legacyFrame(PacketType type,const T& value)
{ return frame(type,QByteArray(reinterpret_cast<const char*>(&value),sizeof value)); }
class EquipmentPeer : public QObject {
public:
    EquipmentPeer()
    {
        listening = listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket = listener.nextPendingConnection(); ++connections; incoming.clear();
            auto* connection = socket.data();
            connect(connection,&QTcpSocket::readyRead,this,[this,connection] {
                if (socket != connection) return;
                incoming += connection->readAll();
                while (incoming.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{}; std::memcpy(&header,incoming.constData(),sizeof header);
                    if (header.size > 1024*1024) { invalid = true; connection->abort(); return; }
                    if (incoming.size() < qsizetype(sizeof header)+qsizetype(header.size)) return;
                    const auto body = incoming.mid(sizeof header,header.size);
                    incoming.remove(0,qsizetype(sizeof header)+qsizetype(header.size));
                    const auto opcode = uint16_t(header.type);
                    if (opcode >= tw::kInteractOpcode && opcode <= tw::kSellOpcode) {
                        if (!TownFeatureProfile::AllowsClientFrame(TownFeatureProfile::Profile::DevelopmentTownV1,5,opcode,std::size_t(body.size()))) {
                            invalid = true; connection->abort(); return;
                        }
                        if (opcode == tw::kInteractOpcode) {
                            if (!tw::Decode(body.constData(),std::size_t(body.size()),lastInteract)) { invalid = true; return; }
                            requestIds.push_back(lastInteract.requestId); ++interacts;
                            if (autoDialog) openDialog();
                        } else if (opcode == tw::kBuyOpcode) {
                            if (!tw::Decode(body.constData(),std::size_t(body.size()),lastBuy)) { invalid = true; return; }
                            requestIds.push_back(lastBuy.requestId); ++buys;
                        } else if (opcode == tw::kSellOpcode) {
                            if (!tw::Decode(body.constData(),std::size_t(body.size()),lastSell)) { invalid = true; return; }
                            requestIds.push_back(lastSell.requestId); ++sells;
                        } else {
                            tw::CloseRequest request{};
                            if (!tw::Decode(body.constData(),std::size_t(body.size()),request)) { invalid = true; return; }
                            requestIds.push_back(request.requestId);
                            send(tw::kDialogCloseOpcode,tw::DialogClose{request.npcId,request.contextId,tw::CloseReason::PlayerClosed});
                        }
                        continue;
                    }
                    std::size_t expected = 0;
                    if (!PacketValidation::ExpectedClientPayloadSize(header.type,expected) || expected != std::size_t(body.size()) ||
                        !PacketValidation::ValidClientPayload(header.type,body.constData())) {
                        invalid = true; connection->abort(); return;
                    }
                    if (header.type == PacketType::C2S_ClientHello) {
                        C2S_ClientHello hello{};
                        if (!ClientReleaseRules::DecodeHello(body.constData(),std::size_t(body.size()),hello)) { invalid = true; return; }
                        helloBuild = hello.clientBuild;
                        const S2C_HelloResult result{uint8_t(ClientHelloResultCode::Ok),1,replyBuild};
                        ClientReleaseRules::ResultBytes encoded{};
                        if (!ClientReleaseRules::EncodeResult(result,encoded)) { invalid = true; return; }
                        connection->write(frame(PacketType::S2C_HelloResult,QByteArray(reinterpret_cast<const char*>(encoded.data()),qsizetype(encoded.size()))));
                    } else if (header.type == PacketType::C2S_Login) {
                        ++logins; S2C_LoginResult result{}; result.success = 1; result.accountId = 42;
                        connection->write(legacyFrame(PacketType::S2C_LoginResult,result));
                    } else if (header.type == PacketType::C2S_CreateCharacter) {
                        connection->write(legacyFrame(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42}));
                        connection->write(legacyFrame(PacketType::S2C_MapData,S2C_MapData{3,200,200,0}));
                        S2C_PlayerEnter player{}; player.playerId = 42; player.level = 1; player.x = 40; player.y = 39;
                        std::memcpy(player.name,"TownHero",8); connection->write(legacyFrame(PacketType::S2C_PlayerEnter,player));
                        connection->write(legacyFrame(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,50,50,10,5}));
                        spawn();
                    } else if (header.type == PacketType::C2S_EquipItem) {
                        C2S_EquipItem request{}; std::memcpy(&request,body.constData(),sizeof request);
                        equippedId=request.itemId; ++equips;
                    } else if (header.type == PacketType::C2S_UseItem) { ++uses;
                    } else if (header.type == PacketType::C2S_Heartbeat)
                        connection->write(frame(PacketType::S2C_HeartbeatAck,body));
                }
            });
        });
    }
    template<class T> void send(uint16_t opcode,const T& value)
    {
        QByteArray body;
        if constexpr (std::is_same_v<T,tw::ShopList>) {
            std::vector<uint8_t> bytes; if (!tw::Encode(value,bytes)) { invalid = true; return; }
            body = QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()));
        } else {
            // A caller-supplied opcode chooses the canonical fixed body below.
            switch (opcode) {
            case tw::kNpcSpawnOpcode: body = encodeFixed<T,tw::kNpcSpawnSize>(value); break;
            case tw::kNpcDespawnOpcode: body = encodeFixed<T,tw::kNpcDespawnSize>(value); break;
            case tw::kDialogOpenOpcode: body = encodeFixed<T,tw::kDialogOpenSize>(value); break;
            case tw::kDialogCloseOpcode: body = encodeFixed<T,tw::kDialogCloseSize>(value); break;
            case tw::kWalletOpcode: body = encodeFixed<T,tw::kWalletSize>(value); break;
            case tw::kEquipmentOpcode: body = encodeFixed<T,tw::kEquipmentSize>(value); break;
            case tw::kServiceResultOpcode: body = encodeFixed<T,tw::kServiceResultSize>(value); break;
            default: invalid = true; return;
            }
        }
        if (!body.isEmpty()) socket->write(frame(static_cast<PacketType>(opcode),body));
    }
    template<class T,std::size_t Size> QByteArray encodeFixed(const T& value)
    {
        // Encode overloads require exact sizes. The type establishes its body,
        // while the opcode switch checks that the caller chose that same size.
        std::vector<uint8_t> result;
        const auto append = [&result](const auto& bytes) { result.assign(bytes.begin(),bytes.end()); };
        if constexpr (std::is_same_v<T,tw::NpcSpawn>) { tw::NpcSpawnBody b{}; if (tw::Encode(value,b)) append(b); }
        else if constexpr (std::is_same_v<T,tw::NpcDespawn>) { tw::NpcDespawnBody b{}; if (tw::Encode(value,b)) append(b); }
        else if constexpr (std::is_same_v<T,tw::DialogOpen>) { tw::DialogOpenBody b{}; if (tw::Encode(value,b)) append(b); }
        else if constexpr (std::is_same_v<T,tw::DialogClose>) { tw::DialogCloseBody b{}; if (tw::Encode(value,b)) append(b); }
        else if constexpr (std::is_same_v<T,tw::Wallet>) { tw::WalletBody b{}; if (tw::Encode(value,b)) append(b); }
        else if constexpr (std::is_same_v<T,tw::Equipment>) { tw::EquipmentBody b{}; if (tw::Encode(value,b)) append(b); }
        else if constexpr (std::is_same_v<T,tw::ServiceResult>) { tw::ServiceResultBody b{}; if (tw::Encode(value,b)) append(b); }
        if (result.size() != Size) { invalid = true; return {}; }
        return QByteArray(reinterpret_cast<const char*>(result.data()),qsizetype(result.size()));
    }
    void spawn(uint32_t map=3)
    {
        tw::NpcSpawn npc{}; npc.npcId = 1001; npc.mapId = map; npc.x = 40; npc.y = 38;
        npc.services = tw::Shop; npc.shopTableId = 1; npc.facing = 90; npc.radius = 3;
        tw::MakeName("Armsmaster Kael",npc.name); send(tw::kNpcSpawnOpcode,npc);
    }
    void openDialog()
    {
        context = ++contextSequence;
        send(tw::kDialogOpenOpcode,tw::DialogOpen{lastInteract.requestId,1001,context,tw::Shop,1});
        std::vector<tw::Offer> offers;
        const auto add=[&](uint32_t id,ItemType type,WeaponClass weapon,uint8_t mask,uint16_t level,const char* name) {
            tw::Offer offer{}; offer.itemId=id; tw::MakeName(name,offer.name);
            offer.itemType=type; offer.weaponClass=weapon; offer.classMask=mask; offer.requiredLevel=level;
            offer.quantityLimit=99; offer.goldPrice=100; offer.currencies=1; offers.push_back(offer);
        };
        add(2001,ItemType::Weapon,WeaponClass::OneHandSword,1,1,"Town Sword");
        add(2002,ItemType::Weapon,WeaponClass::TwoHandSword,1,1,"Great Sword");
        add(2003,ItemType::Weapon,WeaponClass::TwoHandSword,1,5,"Veteran Sword");
        add(2007,ItemType::Weapon,WeaponClass::OneHandBow,4,1,"Other Class Bow");
        add(2102,ItemType::Armor,WeaponClass::None,31,1,"Town Chest");
        add(2104,ItemType::Gloves,WeaponClass::None,31,1,"Town Gloves");
        add(2401,ItemType::Potion,WeaponClass::None,31,1,"Town Potion");
        send(tw::kShopListOpcode,tw::ShopList{1001,context,1,offers});
        send(tw::kWalletOpcode,tw::Wallet{1,{gold,points}});
    }
    void buyReply(uint64_t walletRevision,uint64_t inventoryRevision,uint64_t newGold,uint64_t uid=0xf100000000000001ULL,
                  uint8_t slot=0,uint32_t quantity=1,bool legacy=true)
    {
        tw::ServiceResult result{}; result.requestId = lastBuy.requestId; result.npcId = lastBuy.npcId; result.contextId = lastBuy.contextId;
        result.operation = tw::Operation::Buy; result.code = tw::ResultCode::Ok;
        result.walletRevision = walletRevision; result.inventoryRevision = inventoryRevision; result.balance = {newGold,points};
        result.inventorySlot = slot; result.item = {uid,lastBuy.itemId,quantity,0,0,{},0};
        send(tw::kServiceResultOpcode,result);
        if (legacy) {
            send(tw::kWalletOpcode,tw::Wallet{walletRevision,result.balance});
            S2C_InventoryUpdate item{}; item.slotIndex = slot; item.itemId = result.item.itemId; item.quantity = quantity;
            item.itemType = uint8_t(ItemType::Weapon); std::memcpy(item.itemName,"Town Sword",10);
            socket->write(legacyFrame(PacketType::S2C_InventoryUpdate,item));
        }
    }
    void inventory(int slot,uint32_t id,uint32_t quantity,uint8_t type=0,const char* name="Town Sword") {
        S2C_InventoryUpdate value{}; value.slotIndex=uint8_t(slot); value.itemId=id; value.quantity=quantity;
        value.itemType=type; std::strncpy(value.itemName,name,sizeof(value.itemName)-1);
        socket->write(legacyFrame(PacketType::S2C_InventoryUpdate,value));
    }
    void equipment(int slot,uint32_t id,const char* name="Town Sword") {
        S2C_EquipUpdate value{}; value.playerId=42; value.slotIndex=uint8_t(slot); value.itemId=id;
        std::strncpy(value.itemName,name,sizeof(value.itemName)-1);
        socket->write(legacyFrame(PacketType::S2C_EquipUpdate,value));
    }
    void stats(int attack=10,int defense=5,int hp=100) {
        socket->write(legacyFrame(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,hp,hp,50,50,attack,defense}));
    }
    void reject() {
        S2C_Error value{}; value.errorCode=403; std::strcpy(value.message,"Class cannot equip this item");
        socket->write(legacyFrame(PacketType::S2C_Error,value));
    }
    int equips=0,uses=0; uint32_t equippedId=0;
    LoginRequest request() const
    {
        LoginRequest value; value.port = listener.serverPort(); value.username = QStringLiteral("town_tester");
        value.password = QStringLiteral("secret123"); value.character = QStringLiteral("TownHero"); return value;
    }
    bool listening = false,invalid = false,autoDialog = true;
    uint32_t replyBuild = 5,helloBuild = 0;
    int connections = 0,logins = 0,interacts = 0,buys = 0,sells = 0;
    uint64_t gold = 100,points = 0,context = 0,contextSequence = 40;
    QTcpServer listener; QPointer<QTcpSocket> socket; QByteArray incoming;
    tw::Interact lastInteract{}; tw::Buy lastBuy{}; tw::Sell lastSell{}; QVector<uint64_t> requestIds;
};
}
class TownEquipmentTests : public QObject {
    Q_OBJECT
private:
    static void start(EquipmentPeer& peer,GameSession& session) {
        QVERIFY(peer.listening); QVERIFY(session.login(peer.request()));
        QTRY_VERIFY(session.inGame && session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_COMPARE(session.townCatalog.size(),7);
    }
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void uiSelectionSingleFrameAndAuthoritativeStats() {
        EquipmentPeer peer; GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1);
        auto& session=window.session(); start(peer,session); window.show();
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,1);
        peer.buyReply(2,1,0); QTRY_COMPARE(session.inventory[0].itemId,uint32_t(2001));
        auto* items=window.findChild<QTableWidget*>("inventoryItems");
        auto* equip=window.findChild<QPushButton*>("inventoryEquip");
        auto* tabs=window.findChild<QTabWidget*>("gameTabs");
        QVERIFY(items && equip && tabs); tabs->setCurrentWidget(window.findChild<QWidget*>("inventoryPage"));
        items->selectRow(0); QTRY_VERIFY(equip->isEnabled());
        equip->click(); equip->click(); QTRY_COMPARE(peer.equips,1);
        QCOMPARE(peer.equippedId,uint32_t(2001)); QVERIFY(session.equipmentRequestPending()); QVERIFY(!equip->isEnabled());
        auto* summary=window.findChild<QLabel*>("equipmentStatsSummary"); QVERIFY(summary);
        const auto beforeLabel=summary->text();
        QCOMPARE(session.local.attack,10); QCOMPARE(session.inventory[0].quantity,uint32_t(1));
        QCOMPARE(session.equipment[0].itemId,uint32_t(0));
        peer.inventory(0,0,0); QTRY_COMPARE(session.inventory[0].itemId,uint32_t(0));
        QVERIFY(session.equipmentRequestPending()); peer.equipment(0,2001);
        QTRY_VERIFY(session.equipmentLastSuccess); QVERIFY(!session.equipmentRequestPending());
        QCOMPARE(session.equipmentActionSerial,uint64_t(1)); QCOMPARE(session.equipmentLastItemId,uint32_t(2001));
        QCOMPARE(session.equipmentLastSlot,uint8_t(0)); QCOMPARE(session.local.attack,10);
        QCOMPARE(summary->text(),beforeLabel);
        const auto before=session.equipmentStatsUpdateSequence; peer.stats(20);
        QTRY_COMPARE(session.local.attack,20); QVERIFY(session.equipmentStatsUpdateSequence>before);
        QTRY_VERIFY(summary->text()!=beforeLabel); QVERIFY(summary->text().contains("20"));
        QVERIFY(!session.townEquipmentKnown); QCOMPARE(session.townInventory[0].instanceUid,uint64_t(0)); QVERIFY(!peer.invalid);
    }
    void reversedAcknowledgmentsAndEqualStatReplacement() {
        EquipmentPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1); start(peer,session);
        peer.equipment(0,1,"Legacy sword"); peer.inventory(0,2001,1);
        QTRY_COMPARE(session.inventory[0].itemId,uint32_t(2001)); QVERIFY(session.requestEquipItem(2001));
        QTRY_COMPARE(peer.equips,1); peer.equipment(0,2001); QTRY_COMPARE(session.equipment[0].itemId,uint32_t(2001));
        QVERIFY(session.equipmentRequestPending()); peer.inventory(0,1,1,0,"Legacy sword");
        QTRY_VERIFY(session.equipmentLastSuccess); QCOMPARE(session.local.attack,10); QVERIFY(!peer.invalid);
    }
    void classLevelUnsupportedSlotAndUseFeedback() {
        EquipmentPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1); start(peer,session);
        QString feedback; session.error=[&](const QString& value){feedback=value;};
        peer.inventory(0,2007,1); peer.inventory(1,2003,1); peer.inventory(2,2104,1,uint8_t(ItemType::Gloves));
        peer.inventory(3,2401,1,uint8_t(ItemType::Potion)); QTRY_COMPARE(session.inventory[3].itemId,uint32_t(2401));
        for (auto id:{2007u,2003u,2104u}) { QVERIFY(!session.canEquipItem(id)); QVERIFY(!session.requestEquipItem(id)); QVERIFY(!feedback.isEmpty()); }
        QVERIFY(!session.canUseItem(2401)); feedback.clear(); session.useItem(2401); QVERIFY(!feedback.isEmpty());
        QCOMPARE(peer.equips,0); QCOMPARE(peer.uses,0); QVERIFY(!session.equipmentRequestPending());
    }
    void twoHandConflictIsExplicit() {
        EquipmentPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1); start(peer,session);
        peer.inventory(0,2002,1); peer.equipment(3,10,"Legacy Shield");
        QTRY_COMPARE(session.equipment[3].itemId,uint32_t(10));
        QVERIFY(!session.requestEquipItem(2002)); QVERIFY(session.equipItemUnavailableReason(2002).contains("Two-handed"));
        QCOMPARE(peer.equips,0);
    }
    void serverRefusalAndTimeoutReleasePendingWithoutInventingState() {
        EquipmentPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1); start(peer,session);
        QString feedback; session.error=[&](const QString& value){feedback=value;};
        peer.inventory(0,2001,1); QTRY_COMPARE(session.inventory[0].itemId,uint32_t(2001));
        QVERIFY(session.requestEquipItem(2001)); QTRY_COMPARE(peer.equips,1); peer.reject();
        QTRY_VERIFY(!session.equipmentRequestPending()); QVERIFY(!session.equipmentLastSuccess); QCOMPARE(session.local.attack,10);
        QVERIFY(session.requestEquipItem(2001)); QTRY_COMPARE(peer.equips,2);
        QTRY_VERIFY_WITH_TIMEOUT(!session.equipmentRequestPending(),6500); QVERIFY(feedback.contains("timed out"));
        QCOMPARE(session.inventory[0].quantity,uint32_t(1)); QCOMPARE(session.equipment[0].itemId,uint32_t(0)); QCOMPARE(session.local.attack,10);
    }
    void mapResetCancelsPending() {
        EquipmentPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1); start(peer,session);
        peer.inventory(0,2001,1); QTRY_COMPARE(session.inventory[0].itemId,uint32_t(2001)); QVERIFY(session.requestEquipItem(2001));
        QTRY_COMPARE(peer.equips,1); peer.socket->write(legacyFrame(PacketType::S2C_MapData,S2C_MapData{2,200,200,0}));
        QTRY_VERIFY(!session.equipmentRequestPending()); QVERIFY(!session.equipmentLastSuccess);
    }
    void disconnectCancelsPending() {
        EquipmentPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1); start(peer,session);
        peer.inventory(0,2001,1); QTRY_COMPARE(session.inventory[0].itemId,uint32_t(2001)); QVERIFY(session.requestEquipItem(2001));
        QTRY_COMPARE(peer.equips,1); peer.socket->disconnectFromHost(); QTRY_VERIFY(!session.inGame);
        QVERIFY(!session.equipmentRequestPending()); QVERIFY(!session.equipmentLastSuccess);
    }
    void allItemTypesHaveNamesInBag() {
        EquipmentPeer peer; GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1); auto& session=window.session(); start(peer,session);
        for (int type=0;type<=20;++type) peer.inventory(type,3000+uint32_t(type),1,uint8_t(type),"Typed Item");
        QTRY_COMPARE(session.inventory[20].itemId,uint32_t(3020));
        auto* bag=window.findChild<QTableWidget*>("inventoryItems"); QVERIFY(bag); QTRY_COMPARE(bag->rowCount(),21);
        QSet<QString> types;
        for (int row=0;row<21;++row) { QVERIFY(bag->item(row,3)); QVERIFY(!bag->item(row,3)->text().isEmpty()); types.insert(bag->item(row,3)->text()); }
        QCOMPARE(types.size(),21);
    }
    void legacyFourSlotMappingAndReloadNames() {
        EquipmentPeer peer; GameWindow window(TownFeatureProfile::Profile::DevelopmentTownV1); auto& session=window.session(); start(peer,session);
        peer.inventory(0,2102,1,uint8_t(ItemType::Armor),"Town Chest"); peer.equipment(1,2102,"Town Chest");
        QTRY_VERIFY(session.legacyEquipmentKnown[1]);
        auto* table=window.findChild<QTableWidget*>("townAuthoritativeEquipment"); QVERIFY(table);
        QTRY_VERIFY(table->item(3,1) && table->item(3,1)->text()=="Town Chest");
        QCOMPARE(table->item(3,1)->data(Qt::UserRole).toULongLong(),qulonglong(0)); QVERIFY(!session.townEquipmentKnown);
        auto* bag=window.findChild<QTableWidget*>("inventoryItems"); QVERIFY(bag); QTRY_COMPARE(bag->item(0,1)->text(),QString("Town Chest"));
        peer.inventory(1,12,1,uint8_t(ItemType::Potion),"Health Potion"); QTRY_COMPARE(session.inventory[1].itemId,uint32_t(12));
        QVERIFY(session.canUseItem(12)); session.useItem(12); QTRY_COMPARE(peer.uses,1);
        session.townCatalog.clear(); QVERIFY(!session.canEquipItem(2102));
        QVERIFY(session.equipItemUnavailableReason(2102).contains("already equipped"));
        peer.equipment(1,0,""); QTRY_COMPARE(session.equipment[1].itemId,uint32_t(0));
        QVERIFY(session.equipItemUnavailableReason(2102).contains("shop"));
    }
};
QTEST_MAIN(TownEquipmentTests)
#include "qt_town_equipment_tests.moc"
