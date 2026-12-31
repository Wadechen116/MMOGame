#include "GameSession.h"
#include "AppFonts.h"
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <cstring>
#include <type_traits>

using namespace mmo::qtclient;
namespace aw = TownAdvancedWire;
namespace tw = TownServicesWire;
namespace ce = CompanionEffects;
namespace {
QByteArray frame(uint16_t opcode,const QByteArray& body)
{
    const PacketHeader h{static_cast<PacketType>(opcode),uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+body;
}
class Peer : public QObject {
public:
    QTcpServer listener; QPointer<QTcpSocket> socket; QByteArray input;
    bool valid = true; uint32_t helloBuild = 0;
    aw::GoddessRestore restore{}; aw::PetBuy buy{}; aw::PetSummon summon{}; aw::PetDismiss dismiss{};
    tw::Interact interact{}; unsigned restores = 0,buys = 0,summons = 0,dismisses = 0;
    Peer()
    {
        valid = listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            socket = listener.nextPendingConnection();
            connect(socket,&QTcpSocket::readyRead,this,[this] {
                input += socket->readAll();
                while (input.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{}; std::memcpy(&h,input.constData(),sizeof h);
                    if (h.size > 1024*1024) { valid = false; socket->abort(); return; }
                    if (input.size() < qsizetype(sizeof h)+h.size) return;
                    const auto body = input.mid(sizeof h,h.size); input.remove(0,sizeof h+h.size);
                    receive(h.type,body);
                }
            });
        });
    }
    void raw(PacketType type,const void* data,std::size_t size)
    { socket->write(frame(uint16_t(type),QByteArray(static_cast<const char*>(data),qsizetype(size)))); }
    template<class T> void legacy(PacketType type,const T& value) { raw(type,&value,sizeof value); }
    template<class T> void send(uint16_t opcode,const T& value)
    {
        if constexpr (std::is_same_v<T,aw::PetRoster> || std::is_same_v<T,aw::PetCatalog>) {
            std::vector<uint8_t> bytes; if (!aw::Encode(value,bytes)) { valid=false;return; }
            socket->write(frame(opcode,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
        } else {
            aw::Body<aw::detail::Size<T>::value> body{};
            if (!aw::Encode(value,body)) { valid=false;return; }
            socket->write(frame(opcode,QByteArray(reinterpret_cast<const char*>(body.data()),qsizetype(body.size()))));
        }
    }
    void wallet(uint64_t revision,uint64_t gold)
    {
        tw::WalletBody bytes{}; if (!tw::Encode(tw::Wallet{revision,{gold,100}},bytes)) { valid=false;return; }
        socket->write(frame(tw::kWalletOpcode,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()))));
    }
    void roster(uint64_t revision,uint64_t active,bool owned=true)
    {
        aw::PetRoster value;value.revision=revision;value.serverEpochMs=1000;value.activeUid=active;
        if (owned) value.pets.push_back({9001,5001,ce::CompanionKind::Pet,ce::Tenure::Permanent,0});
        send(aw::kPetRosterOpcode,value);
    }
    void spawn()
    {
        aw::NpcSpawnV2 npc; npc.npcId=1011;npc.mapId=3;npc.x=40;npc.y=39;
        npc.services=aw::Goddess|aw::Pet;aw::MakeName("Lumina",npc.name);send(aw::kNpcSpawnV2Opcode,npc);
    }
    void receive(PacketType type,const QByteArray& body)
    {
        const auto data=body.constData();const auto size=std::size_t(body.size());
        switch (uint16_t(type)) {
        case aw::kGoddessRestoreOpcode: valid &= aw::Decode(data,size,restore);++restores;return;
        case aw::kPetBuyOpcode: valid &= aw::Decode(data,size,buy);++buys;return;
        case aw::kPetSummonOpcode: valid &= aw::Decode(data,size,summon);++summons;return;
        case aw::kPetDismissOpcode: valid &= aw::Decode(data,size,dismiss);++dismisses;return;
        case tw::kInteractOpcode: {
            valid &= tw::Decode(data,size,interact);
            send(aw::kDialogOpenV2Opcode,aw::DialogOpenV2{interact.requestId,1011,123,aw::Goddess|aw::Pet,0});
            aw::PetCatalog catalog;catalog.npcId=1011;catalog.contextId=123;catalog.revision=1;
            aw::CatalogEntry pet;pet.catalogId=5001;aw::MakeName("Moon Cat",pet.name);pet.pricePermanent=20;
            catalog.entries.push_back(pet);send(aw::kPetCatalogOpcode,catalog);return;
        }
        default: break;
        }
        if (type==PacketType::C2S_ClientHello) {
            C2S_ClientHello hello{};valid &= ClientReleaseRules::DecodeHello(data,size,hello);helloBuild=hello.clientBuild;
            ClientReleaseRules::ResultBytes out{};
            valid &= ClientReleaseRules::EncodeResult(S2C_HelloResult{uint8_t(ClientHelloResultCode::Ok),1,6},out);
            raw(PacketType::S2C_HelloResult,out.data(),out.size());
        } else if (type==PacketType::C2S_Login) {
            S2C_LoginResult result{};result.success=1;result.accountId=42;legacy(PacketType::S2C_LoginResult,result);
        } else if (type==PacketType::C2S_CreateCharacter) {
            legacy(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
            legacy(PacketType::S2C_MapData,S2C_MapData{3,200,200,0});
            S2C_PlayerEnter player{};player.playerId=42;player.level=1;player.x=40;player.y=39;
            std::memcpy(player.name,"AdvancedHero",12);legacy(PacketType::S2C_PlayerEnter,player);
            legacy(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,45,100,12,50,10,5});
            spawn();wallet(1,500);roster(1,0,false);
        } else if (type==PacketType::C2S_Heartbeat) raw(PacketType::S2C_HeartbeatAck,data,size);
    }
};
LoginRequest loginFor(const Peer& peer)
{
    LoginRequest r;r.port=peer.listener.serverPort();r.username=QStringLiteral("AdvUser");
    r.character=QStringLiteral("AdvancedHero");r.password=QStringLiteral("fixture-pass");return r;
}
aw::PetResult bought(const Peer& peer)
{
    aw::PetResult result;result.requestId=peer.buy.requestId;result.operation=aw::PetOperation::Buy;
    result.code=aw::PetCode::Ok;result.npcId=1011;result.contextId=123;result.catalogId=5001;
    result.instanceUid=9001;result.rosterRevision=2;result.walletRevision=2;result.balance={480,100};return result;
}
}
class AdvancedSessionTests : public QObject {
    Q_OBJECT
private slots:
    void goddessUsesAuthorityOnly()
    {
        Peer p;QVERIFY(p.valid);GameSession s(TownAdvancedProfile::Profile::DevelopmentTownV2);
        QVERIFY(!s.restoreAtGoddess());QVERIFY(s.login(loginFor(p)));
        QTRY_VERIFY(s.inGame && s.townNpcs.contains(1011));QCOMPARE(p.helloBuild,uint32_t(6));
        QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townDialogOpen);
        QVERIFY(s.restoreAtGoddess());QTRY_COMPARE(p.restores,1u);QVERIFY(s.townRequestPending());
        p.send(aw::kGoddessResultOpcode,aw::GoddessResult{p.restore.requestId,1011,123,aw::GoddessCode::Ok,1,30000});
        QTRY_VERIFY(!s.townRequestPending());QCOMPARE(s.local.hp,45);QCOMPARE(s.local.mp,12);
        QCOMPARE(s.advancedTownState().CompletionSerial(),uint64_t(1));
        p.legacy(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,50,50,10,5});
        QTRY_COMPARE(s.local.hp,100);QCOMPARE(s.local.mp,50);QVERIFY(p.valid);
    }
    void buyWaitsForFullRosterAndWallet()
    {
        Peer p;GameSession s(TownAdvancedProfile::Profile::DevelopmentTownV2);QVERIFY(s.login(loginFor(p)));
        QTRY_VERIFY(s.townWalletKnown && s.advancedTownState().HasRoster());
        QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townPetCatalogKnown);
        QVERIFY(!s.buyTownPet(5001,ce::Tenure::SevenDays,TownItemRules::Currency::Gold));
        QVERIFY(!s.buyTownPet(5001,ce::Tenure::Permanent,TownItemRules::Currency::Points));
        QVERIFY(s.buyTownPet(5001,ce::Tenure::Permanent,TownItemRules::Currency::Gold));QTRY_COMPARE(p.buys,1u);
        p.send(aw::kPetResultOpcode,bought(p));QTRY_VERIFY(s.advancedTownState().BufferedPetResult().has_value());
        QCOMPARE(s.townWallet.balance.gold,uint64_t(500));QVERIFY(s.townRequestPending());
        p.roster(2,0);QTRY_COMPARE(s.advancedTownState().Roster().revision,uint64_t(2));QVERIFY(s.townRequestPending());
        bool prematureCompletion = false;
        s.changed = [&](unsigned) {
            if (s.advancedTownState().LastCompletion() == mmo::client::TownAdvancedState::Update::Completed &&
                s.townWallet.balance.gold != 480) prematureCompletion = true;
        };
        p.wallet(2,480);QTRY_VERIFY(!s.townRequestPending());QCOMPARE(s.townWallet.balance.gold,uint64_t(480));
        QVERIFY(!prematureCompletion);s.changed = {};
        QCOMPARE(s.advancedTownState().LastCompletion(),mmo::client::TownAdvancedState::Update::Completed);QVERIFY(p.valid);
    }
    void snapshotsBeforeResultAndAwayNpcActions()
    {
        Peer p;GameSession s(TownAdvancedProfile::Profile::DevelopmentTownV2);QVERIFY(s.login(loginFor(p)));
        QTRY_VERIFY(s.townWalletKnown && s.advancedTownState().HasRoster());
        QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townPetCatalogKnown);
        QVERIFY(s.buyTownPet(5001,ce::Tenure::Permanent,TownItemRules::Currency::Gold));QTRY_COMPARE(p.buys,1u);
        p.wallet(2,480);p.roster(2,0);QTRY_COMPARE(s.townWallet.balance.gold,uint64_t(480));QVERIFY(s.townRequestPending());
        p.send(aw::kPetResultOpcode,bought(p));QTRY_VERIFY(!s.townRequestPending());
        QVERIFY(s.closeTownDialog());QVERIFY(!s.townDialogOpen);QVERIFY(s.summonTownPet(9001));QTRY_COMPARE(p.summons,1u);
        aw::PetResult result;result.requestId=p.summon.requestId;result.operation=aw::PetOperation::Summon;
        result.code=aw::PetCode::Ok;result.instanceUid=9001;result.rosterRevision=3;
        p.send(aw::kPetResultOpcode,result);p.roster(3,9001);QTRY_VERIFY(!s.townRequestPending());
        QVERIFY(!s.summonTownPet(9001));
        QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townDialogOpen);
        QVERIFY(s.dismissTownPet(9001));QTRY_COMPARE(p.dismisses,1u);
        tw::DialogCloseBody closed{};QVERIFY(tw::Encode(tw::DialogClose{1011,123,tw::CloseReason::OutOfRange},closed));
        p.socket->write(frame(tw::kDialogCloseOpcode,QByteArray(reinterpret_cast<const char*>(closed.data()),qsizetype(closed.size()))));
        QTRY_VERIFY(!s.townDialogOpen);QVERIFY(s.townRequestPending());
        result.requestId=p.dismiss.requestId;result.operation=aw::PetOperation::Dismiss;result.rosterRevision=4;
        p.roster(4,0);p.send(aw::kPetResultOpcode,result);QTRY_VERIFY(!s.townRequestPending());
        QCOMPARE(s.advancedTownState().Roster().activeUid,uint64_t(0));QVERIFY(p.valid);
    }
    void refusalDoesNotEraseWallet()
    {
        Peer p;GameSession s(TownAdvancedProfile::Profile::DevelopmentTownV2);QVERIFY(s.login(loginFor(p)));
        QTRY_VERIFY(s.townWalletKnown);QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townPetCatalogKnown);
        QVERIFY(s.buyTownPet(5001,ce::Tenure::Permanent,TownItemRules::Currency::Gold));QTRY_COMPARE(p.buys,1u);
        aw::PetResult result;result.requestId=p.buy.requestId;result.operation=aw::PetOperation::Buy;
        result.npcId=1011;result.contextId=123;result.catalogId=5001;result.code=aw::PetCode::InsufficientGold;
        p.send(aw::kPetResultOpcode,result);QTRY_VERIFY(!s.townRequestPending());
        QCOMPARE(s.townWallet.balance.gold,uint64_t(500));QCOMPARE(s.advancedTownState().Wallet().balance.gold,uint64_t(500));
        QVERIFY(s.advancedTownState().Roster().pets.empty());QVERIFY(p.valid);
    }
    void lateResultsCannotReplaceNewPendingOrSurviveDeath()
    {
        Peer p;GameSession s(TownAdvancedProfile::Profile::DevelopmentTownV2);QVERIFY(s.login(loginFor(p)));
        QTRY_VERIFY(s.townWalletKnown);QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townDialogOpen);
        QVERIFY(s.restoreAtGoddess());QTRY_COMPARE(p.restores,1u);const auto old=p.restore;
        // The server closes the dialog while an operation is outstanding.
        tw::DialogCloseBody close{};QVERIFY(tw::Encode(tw::DialogClose{1011,123,tw::CloseReason::Replaced},close));
        p.socket->write(frame(tw::kDialogCloseOpcode,QByteArray(reinterpret_cast<const char*>(close.data()),close.size())));
        QTRY_VERIFY(!s.townDialogOpen);QVERIFY(!s.townRequestPending());
        QVERIFY(s.interactTownNpc(1011));QTRY_VERIFY(s.townDialogOpen);QVERIFY(s.restoreAtGoddess());QTRY_COMPARE(p.restores,2u);
        p.send(aw::kGoddessResultOpcode,aw::GoddessResult{old.requestId,1011,123,aw::GoddessCode::Ok,1,0});
        QTest::qWait(40);QVERIFY(s.inGame);QVERIFY(s.townRequestPending());
        p.legacy(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,0,100,12,50,10,5});QTRY_VERIFY(s.isDead());
        QVERIFY(!s.townRequestPending());QVERIFY(!s.restoreAtGoddess());
        p.send(aw::kGoddessResultOpcode,aw::GoddessResult{p.restore.requestId,1011,123,aw::GoddessCode::Ok,1,0});
        QTest::qWait(40);QCOMPARE(s.local.hp,0);QCOMPARE(s.advancedTownState().CompletionSerial(),uint64_t(0));QVERIFY(p.valid);
    }
};
int main(int argc,char** argv)
{
    QApplication app(argc,argv);mmo::qtclient::configureOffscreenFonts();AdvancedSessionTests test;return QTest::qExec(&test,argc,argv);
}
#include "qt_town_advanced_session_tests.moc"
