#include "GameSession.h"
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
class TownPeer : public QObject {
public:
    TownPeer()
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
        tw::Offer offer{}; offer.itemId = 2001; tw::MakeName("Town Sword",offer.name);
        offer.itemType = ItemType::Weapon; offer.weaponClass = WeaponClass::OneHandSword;
        offer.requiredLevel = 1; offer.classMask = 9; offer.quantityLimit = 9999; offer.goldPrice = 10; offer.currencies = 1;
        send(tw::kShopListOpcode,tw::ShopList{1001,context,1,{offer}});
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
class TownSessionTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void exactTownHelloNpcDialogAndAtomicBuy()
    {
        TownPeer peer; QVERIFY(peer.listening); GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.inGame && session.townNpcs.contains(1001));
        QCOMPARE(peer.helloBuild,uint32_t(5)); QVERIFY(session.townAccepted()); QVERIFY(!session.townWalletKnown);
        QVERIFY(!session.interactTownNpc(9999)); QVERIFY(session.interactTownNpc(1001));
        QTRY_VERIFY(session.townDialogOpen && session.townWalletKnown && session.townShop.offers.size()==1);
        QCOMPARE(session.townWallet.balance.gold,uint64_t(100)); QVERIFY(!session.townEquipmentKnown);
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,1);
        QVERIFY(!session.buyTownItem(2001,1,TownItemRules::Currency::Gold));
        QCOMPARE(session.townWallet.balance.gold,uint64_t(100)); QCOMPARE(session.inventory[0].itemId,uint32_t(0));
        const auto requestId = peer.lastBuy.requestId;
        tw::ServiceResult refusal{}; refusal.requestId = requestId; refusal.npcId = 1001; refusal.contextId = peer.context;
        refusal.operation = tw::Operation::Buy; refusal.code = tw::ResultCode::Forbidden;
        peer.send(tw::kServiceResultOpcode,refusal); QTRY_VERIFY(!session.townRequestPending());
        QCOMPARE(session.townWallet.balance.gold,uint64_t(100)); QVERIFY(session.townWalletKnown);
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,2);
        QVERIFY(peer.lastBuy.requestId > requestId); peer.buyReply(2,2,90);
        QTRY_COMPARE(session.townWallet.balance.gold,uint64_t(90));
        QCOMPARE(session.townInventory[0].instanceUid,uint64_t(0xf100000000000001ULL));
        QCOMPARE(session.inventory[0].itemId,uint32_t(2001)); QCOMPARE(session.inventory[0].quantity,uint32_t(1));
        QVERIFY(!session.townRequestPending()); QVERIFY(!peer.invalid);
        peer.buyReply(2,2,90); QTest::qWait(30); QCOMPARE(session.townWallet.balance.gold,uint64_t(90));
        peer.send(tw::kWalletOpcode,tw::Wallet{1,{100,0}}); QTest::qWait(30); QCOMPARE(session.townWallet.balance.gold,uint64_t(90));
    }
    void staleContextAndMapCannotApplyEconomicResult()
    {
        TownPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_VERIFY(session.townDialogOpen && session.townWalletKnown);
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,1);
        peer.send(tw::kDialogCloseOpcode,tw::DialogClose{1001,peer.context,tw::CloseReason::OutOfRange});
        QTRY_VERIFY(!session.townDialogOpen); peer.buyReply(2,2,90,123,0,1,false);
        QTest::qWait(30); QCOMPARE(session.townWallet.balance.gold,uint64_t(100)); QCOMPARE(session.townInventory[0].instanceUid,uint64_t(0));
        peer.spawn(2); QTest::qWait(30); QCOMPARE(session.townNpcs[1001].mapId,uint32_t(3));
        peer.send(tw::kNpcDespawnOpcode,tw::NpcDespawn{1001}); QTRY_VERIFY(!session.townNpcs.contains(1001));
        QVERIFY(!session.interactTownNpc(1001)); peer.spawn(); QTRY_VERIFY(session.townNpcs.contains(1001));
        peer.socket->write(legacyFrame(PacketType::S2C_MapData,S2C_MapData{3,200,200,0}));
        QTRY_VERIFY(session.townNpcs.isEmpty()); QVERIFY(!session.townWalletKnown); QVERIFY(!session.townDialogOpen);
        QVERIFY(!peer.invalid);
    }
    void wrongHelloTupleNeverAuthenticatesTown()
    {
        TownPeer peer; peer.replyBuild = 2; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_COMPARE(peer.helloBuild,uint32_t(5));
        QTRY_VERIFY(!session.busy); QVERIFY(!session.townAccepted()); QVERIFY(!session.inGame); QCOMPARE(peer.logins,0);
    }
    void reconnectUsesIndependentRequestIdentity()
    {
        TownPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_COMPARE(peer.interacts,1); const auto first = peer.lastInteract.requestId;
        session.logout(); QTRY_VERIFY(!session.inGame && !session.wire.isConnected());
        QVERIFY(!session.townAccepted()); QVERIFY(session.townNpcs.isEmpty());
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(peer.connections==2 && session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_COMPARE(peer.interacts,2);
        QVERIFY(first && peer.lastInteract.requestId && peer.lastInteract.requestId != first); QVERIFY(!peer.invalid);
    }
    void walletAndEquipmentRetainHighBitsAndMonotonicRevisions()
    {
        TownPeer peer; peer.gold = TownItemRules::kMaxBalance-7; peer.points = (uint64_t{1}<<44)+19;
        GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_VERIFY(session.townWalletKnown);
        QCOMPARE(session.townWallet.balance.gold,peer.gold); QCOMPARE(session.townWallet.balance.points,peer.points);
        tw::Equipment gear{}; gear.revision = 3; gear.entries[0] = {0xe100000000000001ULL,2001,1,0,0,{},0};
        peer.send(tw::kEquipmentOpcode,gear); QTRY_VERIFY(session.townEquipmentKnown);
        QCOMPARE(session.townEquipment.entries[0].instanceUid,uint64_t(0xe100000000000001ULL));
        auto older = gear; older.revision = 2; older.entries = {}; peer.send(tw::kEquipmentOpcode,older);
        QTest::qWait(30); QCOMPARE(session.townEquipment.revision,uint64_t(3));
        peer.send(tw::kWalletOpcode,tw::Wallet{2,{peer.gold-1,peer.points}});
        QTRY_COMPARE(session.townWallet.revision,uint64_t(2));
        peer.send(tw::kWalletOpcode,tw::Wallet{2,{peer.gold-2,peer.points}});
        QTRY_VERIFY(!session.inGame); QVERIFY(!session.townWalletKnown); QVERIFY(!session.townEquipmentKnown);
    }
    void legacyInventoryWithoutUidCannotBeSoldAndPointsSellIsRefused()
    {
        TownPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_VERIFY(session.townDialogOpen && session.townWalletKnown);
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,1);
        peer.buyReply(2,2,90,12345); QTRY_COMPARE(session.townInventory[0].instanceUid,uint64_t(12345));
        QVERIFY(!session.sellTownItem(0,12345,1,TownItemRules::Currency::Points)); QVERIFY(!session.sellTownItem(0,12346,1));
        QVERIFY(session.sellTownItem(0,12345,1)); QTRY_COMPARE(peer.sells,1);
        QCOMPARE(session.townWallet.balance.gold,uint64_t(90)); QCOMPARE(session.townInventory[0].quantity,uint32_t(1));
        tw::ServiceResult sold{}; sold.requestId = peer.lastSell.requestId; sold.npcId = 1001; sold.contextId = peer.context;
        sold.operation = tw::Operation::Sell; sold.code = tw::ResultCode::Ok; sold.inventoryRevision = sold.walletRevision = 3;
        sold.balance = {91,0}; sold.inventorySlot = 0; peer.send(tw::kServiceResultOpcode,sold);
        QTRY_COMPARE(session.townWallet.balance.gold,uint64_t(91)); QCOMPARE(session.townInventory[0].instanceUid,uint64_t(0));
        S2C_InventoryUpdate legacy{}; legacy.slotIndex = 0; legacy.itemId = 2001; legacy.itemType = uint8_t(ItemType::Weapon); legacy.quantity = 2;
        std::memcpy(legacy.itemName,"Town Sword",10); peer.socket->write(legacyFrame(PacketType::S2C_InventoryUpdate,legacy));
        QTRY_COMPARE(session.inventory[0].quantity,uint32_t(2)); QVERIFY(!session.sellTownItem(0,12345,1)); QVERIFY(!peer.invalid);
    }
    void duplicateInstanceResultCannotPartiallyCommit()
    {
        TownPeer peer; GameSession session(TownFeatureProfile::Profile::DevelopmentTownV1);
        QVERIFY(session.login(peer.request())); QTRY_VERIFY(session.townNpcs.contains(1001));
        QVERIFY(session.interactTownNpc(1001)); QTRY_VERIFY(session.townWalletKnown);
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,1);
        peer.buyReply(2,2,90,99); QTRY_COMPARE(session.townInventory[0].instanceUid,uint64_t(99));
        QVERIFY(session.buyTownItem(2001,1,TownItemRules::Currency::Gold)); QTRY_COMPARE(peer.buys,2);
        peer.buyReply(3,3,80,99,1,1,false); QTRY_VERIFY(!session.inGame);
        QCOMPARE(session.inventory[1].itemId,uint32_t(0)); QVERIFY(!session.townWalletKnown); QVERIFY(session.townNpcs.isEmpty());
    }
};
QTEST_MAIN(TownSessionTests)
#include "qt_town_session_tests.moc"
