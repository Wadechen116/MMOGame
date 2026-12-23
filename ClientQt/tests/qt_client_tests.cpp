#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "AppFonts.h"
#include "UiLocalization.h"
#include <QComboBox>
#include <QMessageBox>
#include <QThread>
#include <QTableWidget>
#include <QStatusBar>

#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QTabWidget>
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
namespace {
template<size_t N> QByteArray guildFrame(PacketType type,const std::array<uint8_t,N>& body)
{ return rawFrame(type,QByteArray(reinterpret_cast<const char*>(body.data()),qsizetype(N))); }
QByteArray guildReadyFrame(bool available=true)
{
    std::array<uint8_t,7> body{};
    GuildInviteWire::EncodeReady(available ? GuildInviteWire::Ready{1,60000,5} : GuildInviteWire::Ready{},body);
    return guildFrame(PacketType::S2C_GuildReady,body);
}
QByteArray guildOfferFrame(uint32_t id=7,uint32_t ttl=60000)
{
    GuildInviteWire::Notify value; value.inviteId=id; value.guildId=9; value.inviterAlias=51; value.ttlMs=ttl;
    std::memcpy(value.guildName.data(),"TestGuild",9); std::memcpy(value.inviterName.data(),"Inviter",7);
    std::array<uint8_t,80> body{}; GuildInviteWire::EncodeNotify({1,true,true,true},value,body);
    return guildFrame(PacketType::S2C_GuildInviteNotify,body);
}
QByteArray guildClosedFrame(uint32_t id,uint8_t reason)
{
    std::array<uint8_t,5> body{}; GuildInviteWire::EncodeClosed({1,true,true,true},{id,reason},body);
    return guildFrame(PacketType::S2C_GuildInviteClosed,body);
}
}
class ClientTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void guildInviteFrameBuildAndSizeGate()
    {
        for(const auto& bytes : {guildReadyFrame(),guildOfferFrame(),guildClosedFrame(7,0)}) {
            mmo::client::PacketStream build2(2); QVERIFY(build2.Append(bytes.constData(),size_t(bytes.size())));
            mmo::client::ServerFrame output; QCOMPARE(build2.Next(output),mmo::client::PacketStream::Result::Ready);
            mmo::client::PacketStream build1(1); QVERIFY(!build1.Append(bytes.constData(),size_t(bytes.size())));
        }
        const auto bad=rawFrame(PacketType::S2C_GuildInviteNotify,QByteArray(79,'\0'));
        mmo::client::PacketStream stream(2); QVERIFY(!stream.Append(bad.constData(),size_t(bad.size())));
    }
    void lootReservationNoticeUsesExactServerContract()
    {
        UiTranslator translator; QVERIFY(qApp->installTranslator(&translator));
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session=window.session(); QTRY_VERIFY(session.inGame && session.inventory[2].quantity==3);
        session.pickup(55); QTRY_COMPARE(server.requests.count(PacketType::C2S_PickupItem),1);
        const auto hp=session.local.hp; const auto quantity=session.inventory[2].quantity;
        S2C_Error err{}; err.errorCode=409; std::memcpy(err.message,"Not your loot yet",17);
        server.socket->write(frame(PacketType::S2C_Error,err));
        auto* label=window.findChild<QLabel*>(QStringLiteral("loginError")); QVERIFY(label);
        const auto notice=QStringLiteral("此掉落暫由其他玩家或其隊伍保留。");
        QTRY_COMPARE(label->text(),notice); QCOMPARE(label->textFormat(),Qt::PlainText);
        QCOMPARE(window.statusBar()->currentMessage(),notice);
        QVERIFY(session.history.join(QLatin1Char('\n')).contains(QStringLiteral("伺服器：")+notice));
        QVERIFY(session.inGame && session.wire.isConnected()); QCOMPARE(session.local.hp,hp); QCOMPARE(session.inventory[2].quantity,quantity);
    }
    void lootNoticeDoesNotClassifyOtherErrors_data()
    {
        QTest::addColumn<quint32>("code"); QTest::addColumn<QString>("message"); QTest::addColumn<QString>("expected");
        QTest::newRow("403-exact-text")<<quint32(403)<<QStringLiteral("Not your loot yet")<<QStringLiteral("Not your loot yet");
        QTest::newRow("400-exact-text")<<quint32(400)<<QStringLiteral("Not your loot yet")<<QStringLiteral("Not your loot yet");
        QTest::newRow("409-suffix")<<quint32(409)<<QStringLiteral("Not your loot yet!")<<QStringLiteral("Not your loot yet!");
        QTest::newRow("409-prefix")<<quint32(409)<<QStringLiteral("Busy: Not your loot yet")<<QStringLiteral("Busy: Not your loot yet");
        QTest::newRow("409-case")<<quint32(409)<<QStringLiteral("not your loot yet")<<QStringLiteral("not your loot yet");
        QTest::newRow("403-guild")<<quint32(403)<<QStringLiteral("This guild is invite-only: no live invite from it")<<QStringLiteral("This guild is invite-only: no live invite from it");
        QTest::newRow("409-other-localized")<<quint32(409)<<QStringLiteral("Inventory full")<<QStringLiteral("背包已滿");
        QTest::newRow("409-markup-fallback")<<quint32(409)<<QStringLiteral("<b>Reserved</b><a href='x'>text</a>")<<QStringLiteral("<b>Reserved</b><a href='x'>text</a>");
    }
    void lootNoticeDoesNotClassifyOtherErrors()
    {
        QFETCH(quint32,code); QFETCH(QString,message); QFETCH(QString,expected);
        UiTranslator translator; QVERIFY(qApp->installTranslator(&translator));
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.startLogin();
        auto& session=window.session(); QTRY_VERIFY(session.inGame);
        S2C_Error err{};err.errorCode=code;const auto raw=message.toUtf8();QVERIFY(raw.size()<qsizetype(sizeof(err.message)));
        std::memcpy(err.message,raw.constData(),size_t(raw.size()));server.socket->write(frame(PacketType::S2C_Error,err));
        auto* label=window.findChild<QLabel*>(QStringLiteral("loginError"));QVERIFY(label);
        QTRY_COMPARE(label->text(),expected);QCOMPARE(label->textFormat(),Qt::PlainText);
        QVERIFY(session.history.join(QLatin1Char('\n')).contains(expected));QVERIFY(session.inGame);
        QVERIFY(!isLootReservationError(code,message));
    }
    void lootNoticeIsNotAnAuthenticationErrorMapping()
    {
        UiTranslator translator; QVERIFY(qApp->installTranslator(&translator));
        StubServer server;QVERIFY(server.listening);
        server.request=[&](PacketType type,const QByteArray&) {
            if(type==PacketType::C2S_Register){S2C_Error err{};err.errorCode=409;std::memcpy(err.message,"Not your loot yet",17);server.socket->write(frame(PacketType::S2C_Error,err));}
        };
        GameSession session;QString error;session.error=[&](const QString& value){error=value;};
        QVERIFY(session.login(credentials(server.port())));QTRY_COMPARE(error,QStringLiteral("Not your loot yet"));
        QVERIFY(!session.inGame);QTRY_VERIFY(!session.wire.isConnected());
    }
    void lootNoticeWithoutTranslatorHasReadableFallback()
    {
        QVERIFY(isLootReservationError(409,QStringLiteral("Not your loot yet")));
        QCOMPARE(serverErrorUiText(409,QStringLiteral("Not your loot yet")),QStringLiteral("This loot is temporarily reserved for another player or their party."));
        QCOMPARE(serverErrorUiText(403,QStringLiteral("Not your loot yet")),QStringLiteral("Not your loot yet"));
        QCOMPARE(serverUiText(QStringLiteral("Not your loot yet")),QStringLiteral("Not your loot yet"));
    }
    void guildInviteAcceptAndAuthoritativeMembership()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session=window.session(); QTRY_VERIFY(session.inGame);
        QTRY_COMPARE(server.requests.count(PacketType::C2S_GuildCapabilities),1);
        QVERIFY(!session.guildInviteReady); QVERIFY(!session.respondGuild(7,true));
        server.socket->write(guildReadyFrame()+guildOfferFrame());
        QTRY_VERIFY(session.guildInviteReady); QTRY_COMPARE(session.guildInvitation.id,uint32_t(7));
        auto* box=window.findChild<QMessageBox*>(QStringLiteral("guildInviteDialog")); QVERIFY(box); QVERIFY(!box->isModal());
        QTest::mouseClick(box->button(QMessageBox::Yes),Qt::LeftButton);
        QTRY_COMPARE(server.requests.count(PacketType::C2S_GuildInviteReply),1);
        QVERIFY(session.guildResponding); QVERIFY(!session.respondGuild(7,true)); QCOMPARE(session.guild.id,uint32_t(0));
        server.socket->write(guildOfferFrame()); QTest::qWait(20);
        QVERIFY(session.guildResponding); QVERIFY(!session.respondGuild(7,true));
        server.socket->write(guildClosedFrame(7,0)); QTRY_COMPARE(session.guildInvitation.id,uint32_t(0));
        QCOMPARE(session.guild.id,uint32_t(0)); // Consumed does not mean durable join success (R31).
        S2C_GuildInfo info{}; info.guildId=9; info.masterId=51; info.memberCount=2; info.maxMembers=50;
        std::memcpy(info.guildName,"TestGuild",9); std::memcpy(info.masterName,"Inviter",7);
        server.socket->write(frame(PacketType::S2C_GuildInfo,info)); QTRY_COMPARE(session.guild.id,uint32_t(9));
    }
    void guildInviteDeclineAndUnrelatedClose()
    {
        StubServer server; QVERIFY(server.listening); server.scenario(); GameSession session;
        QByteArray reply; const auto old=server.request;
        server.request=[&](PacketType type,const QByteArray& body) { if(type==PacketType::C2S_GuildInviteReply)reply=body; old(type,body); };
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        server.socket->write(guildReadyFrame()+guildOfferFrame()); QTRY_COMPARE(session.guildInvitation.id,uint32_t(7));
        server.socket->write(guildClosedFrame(6,1)); QTest::qWait(20); QCOMPARE(session.guildInvitation.id,uint32_t(7));
        QVERIFY(session.respondGuild(7,false)); QTRY_COMPARE(reply.size(),qsizetype(5));
        GuildInviteWire::Reply decoded; QVERIFY(GuildInviteWire::DecodeReply(reply.constData(),size_t(reply.size()),decoded));
        QCOMPARE(decoded.inviteId,uint32_t(7)); QCOMPARE(decoded.accept,uint8_t(0));
        server.socket->write(guildClosedFrame(7,1)+guildOfferFrame()); QTRY_COMPARE(session.guildInvitation.id,uint32_t(0));
        QVERIFY(!session.respondGuild(7,true)); QVERIFY(session.inGame);
    }
    void guildInviteExpiryAndRefresh()
    {
        StubServer server; QVERIFY(server.listening); server.scenario(); GameSession session;
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        server.socket->write(guildReadyFrame()+guildOfferFrame(7,300)); QTRY_COMPARE(session.guildInvitation.id,uint32_t(7));
        const auto deadline=session.guildInvitation.deadline;
        QTest::qWait(50); server.socket->write(guildOfferFrame(7,500));
        QTRY_VERIFY(session.guildInvitation.deadline>deadline); // Server refresh reuses id.
        QThread::msleep(550); // Block timer; receive must enforce absolute expiry before refresh.
        QVERIFY(!session.respondGuild(7,true));
        session.wire.packet(PacketType::S2C_GuildInviteNotify,guildOfferFrame(7).mid(sizeof(PacketHeader)));
        QCOMPARE(session.guildInvitation.id,uint32_t(0)); QVERIFY(!session.respondGuild(7,true));
    }
    void guildInviteDisconnectClosesPopup()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session=window.session(); QTRY_VERIFY(session.inGame);
        server.socket->write(guildReadyFrame()+guildOfferFrame()); QTRY_COMPARE(session.guildInvitation.id,uint32_t(7));
        QPointer<QMessageBox> old=window.findChild<QMessageBox*>(QStringLiteral("guildInviteDialog")); QVERIFY(old);
        const auto generation=session.guildInviteGeneration(); session.logout();
        QTRY_VERIFY(!old); QVERIFY(!session.guildInviteReady); QVERIFY(session.guildInviteGeneration()!=generation);
        QCOMPARE(session.guildInvitation.id,uint32_t(0)); QVERIFY(!session.respondGuild(7,true));
    }
    void guildInviteMalformedAndUnnegotiated_data()
    {
        QTest::addColumn<int>("scenario");
        for(int i=0;i<4;++i)QTest::newRow(qPrintable(QString::number(i)))<<i;
    }
    void guildInviteMalformedAndUnnegotiated()
    {
        QFETCH(int,scenario); StubServer server; QVERIFY(server.listening); server.scenario(); GameSession session;
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        if(scenario==0)server.socket->write(guildOfferFrame());
        if(scenario==1)server.socket->write(guildReadyFrame(false)+guildOfferFrame());
        if(scenario==2)server.socket->write(rawFrame(PacketType::S2C_GuildReady,QByteArray(6,'\0')));
        if(scenario==3)server.socket->write(guildReadyFrame()+rawFrame(PacketType::S2C_GuildInviteNotify,QByteArray(80,'\0')));
        QTRY_VERIFY(!session.inGame); QVERIFY(!session.guildInviteReady); QCOMPARE(session.guildInvitation.id,uint32_t(0));
    }
    void guildInviteSendingPermissions()
    {
        StubServer server; QVERIFY(server.listening); server.scenario(); GameSession session;
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        session.guild.id=9; session.guild.members.insert(42,GuildMember{42,QStringLiteral("Me"),3});
        Player target; target.id=51; target.name=QStringLiteral("Target"); session.players.insert(51,target);
        QVERIFY(!session.canInviteGuild(51)); server.socket->write(guildReadyFrame()); QTRY_VERIFY(session.guildInviteReady);
        QVERIFY(session.canInviteGuild(51)); QVERIFY(!session.canInviteGuild(42)); QVERIFY(!session.canInviteGuild(99));
        session.guild.members[42].rank=0; QVERIFY(!session.canInviteGuild(51));
        session.guild.members[42].rank=1; QVERIFY(session.canInviteGuild(51));
        session.players[51].guildId=10; QVERIFY(!session.canInviteGuild(51)); session.players[51].guildId=0;
        QVERIFY(session.inviteGuild(51)); QTRY_COMPARE(server.requests.count(PacketType::C2S_GuildInvite),1);
    }
    void guildKickPermissionsAndClearedState()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.inGame);
        session.guild.id=9; session.guild.leader=42; session.guild.count=3;
        session.guild.members.insert(42,GuildMember{42,QStringLiteral("Me"),3});
        session.guild.members.insert(51,GuildMember{51,QStringLiteral("Officer"),1});
        session.guild.members.insert(52,GuildMember{52,QStringLiteral("Member"),0});
        QVERIFY(!session.canKickGuildMember(0)); QVERIFY(!session.canKickGuildMember(42));
        QVERIFY(!session.canKickGuildMember(99)); QVERIFY(session.canKickGuildMember(51));
        QVERIFY(session.canKickGuildMember(52));
        session.guild.members[42].rank=1;
        QVERIFY(!session.canKickGuildMember(51)); QVERIFY(session.canKickGuildMember(52));
        session.guild.members[51].rank=3; QVERIFY(!session.canKickGuildMember(51));
        session.guild.members[42].rank=0; QVERIFY(!session.kickGuildMember(52));
        session.guild.members[42].rank=3; session.local.hp=0; QVERIFY(!session.kickGuildMember(52));
        session.local.hp=100; session.inGame=false; QVERIFY(!session.kickGuildMember(52)); session.inGame=true;
        session.guild.members[42].rank=1; session.guild.members[52].rank=2; QVERIFY(session.canKickGuildMember(52));
        session.guild.members[42].rank=2; QVERIFY(!session.canKickGuildMember(52)); session.guild.members[42].rank=3;
        QByteArray sentKick; const auto priorRequest=server.request;
        server.request=[&](PacketType type,const QByteArray& body) { if(type==PacketType::C2S_GuildKick) sentKick=body; priorRequest(type,body); };
        // Notify through a real server packet to exercise GameWindow refresh and selection.
        S2C_GuildMemberUpdate update{}; update.guildId=9; update.memberId=52; update.rank=0;
        std::memcpy(update.memberName,"Member",6); server.socket->write(frame(PacketType::S2C_GuildMemberUpdate,update));
        auto* table=window.findChild<QTableWidget*>(QStringLiteral("guildMembers"));
        auto* kick=window.findChild<QPushButton*>(QStringLiteral("guildKickButton")); QVERIFY(table && kick);
        QTRY_COMPARE(table->rowCount(),3);
        for(int row=0;row<table->rowCount();++row) if(table->item(row,0)->data(Qt::UserRole).toUInt()==52) table->setCurrentCell(row,0);
        QVERIFY(kick->isEnabled()); QTest::mouseClick(kick,Qt::LeftButton);
        QTRY_COMPARE(server.requests.count(PacketType::C2S_GuildKick),1);
        QCOMPARE(sentKick.size(),qsizetype(sizeof(C2S_GuildKick))); C2S_GuildKick kickBody{};
        std::memcpy(&kickBody,sentKick.constData(),sizeof kickBody); QCOMPARE(kickBody.targetId,uint32_t(52));
        QCOMPARE(session.guild.members.size(),3); // Wait for authoritative acknowledgement.
        server.socket->write(frame(PacketType::S2C_GuildInfo,S2C_GuildInfo{}));
        QTRY_COMPARE(session.guild.id,uint32_t(0)); QTRY_COMPARE(table->rowCount(),0);
        QVERIFY(!kick->isEnabled()); QVERIFY(!session.kickGuildMember(52));
    }
    void gameplayHudAndInputFocus()
    {
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.inGame && session.monsters.contains(7));
        auto* world = static_cast<WorldView*>(window.findChild<QWidget*>(QStringLiteral("worldView"))); QVERIFY(world);
        auto* attack = window.findChild<QPushButton*>(QStringLiteral("attackButton")); QVERIFY(attack);
        auto* pickup = window.findChild<QPushButton*>(QStringLiteral("pickupButton")); QVERIFY(pickup);
        auto* skill = window.findChild<QPushButton*>(QStringLiteral("skillButton1")); QVERIFY(skill);
        auto* target = window.findChild<QLabel*>(QStringLiteral("targetName")); QVERIFY(target);
        auto* health = window.findChild<QProgressBar*>(QStringLiteral("targetHealth")); QVERIFY(health);
        auto* tabs = window.findChild<QTabWidget*>(QStringLiteral("gameTabs")); QVERIFY(tabs);
        auto* chat = window.findChild<QLineEdit*>(QStringLiteral("chatInput")); QVERIFY(chat);
        QTRY_VERIFY(skill->isEnabled() && skill->text().contains(QStringLiteral("Slash")));
        QVERIFY(!attack->isEnabled()); QVERIFY(!pickup->isEnabled());
        QTest::mouseClick(world,Qt::LeftButton,Qt::NoModifier,world->projectWorld(session.monsters[7].position).toPoint());
        QTRY_COMPARE(world->selectedMonster(),uint32_t(7));
        QTRY_VERIFY(attack->isEnabled() && health->isVisible());
        QCOMPARE(health->value(),100); QVERIFY(target->text().contains(QStringLiteral("Slime")));
        QTest::mouseClick(attack,Qt::LeftButton); QTRY_COMPARE(server.requests.count(PacketType::C2S_Attack),1);
        QTest::mouseClick(skill,Qt::LeftButton); QTRY_COMPARE(server.requests.count(PacketType::C2S_UseSkill),1);
        server.socket->write(frame(PacketType::S2C_DamageResult,S2C_DamageResult{42,7,25,false,false}));
        QTRY_COMPARE(health->value(),75);
        S2C_ItemDrop drop{}; drop.itemEntityId = 9; drop.itemId = 1; drop.x = 51; drop.y = 50;
        std::memcpy(drop.itemName,"Potion",6); server.socket->write(frame(PacketType::S2C_ItemDrop,drop));
        QTRY_VERIFY(pickup->isEnabled()); QTest::mouseClick(pickup,Qt::LeftButton);
        QTRY_COMPARE(server.requests.count(PacketType::C2S_PickupItem),1);
        drop.x = 52.25f; server.socket->write(frame(PacketType::S2C_ItemDrop,drop));
        QTRY_VERIFY(!pickup->isEnabled()); const auto pickups = server.requests.count(PacketType::C2S_PickupItem);
        world->pickup(); QTest::qWait(50); QCOMPARE(server.requests.count(PacketType::C2S_PickupItem),pickups);
        drop.x = 52; server.socket->write(frame(PacketType::S2C_ItemDrop,drop)); QTRY_VERIFY(pickup->isEnabled());
        // A zero/unknown maximum must never turn into a busy progress bar.
        session.monsters[7].maxHp = 0; session.changed(GameSession::World);
        QCOMPARE(health->maximum(),1); QVERIFY(health->format().contains(QStringLiteral("Unknown")));
        session.monsters.remove(7); session.changed(GameSession::World);
        QVERIFY(!attack->isEnabled()); QVERIFY(!health->isVisible());
        QCOMPARE(target->text(),QStringLiteral("Choose a target"));
        const auto moves = server.requests.count(PacketType::C2S_Move),attacks = server.requests.count(PacketType::C2S_Attack);
        const QPoint radar(world->width()-80,85);
        QTest::mouseClick(world,Qt::LeftButton,Qt::NoModifier,radar);
        QTest::mouseDClick(world,Qt::LeftButton,Qt::NoModifier,radar); QTest::qWait(100);
        QCOMPARE(server.requests.count(PacketType::C2S_Move),moves); QCOMPARE(server.requests.count(PacketType::C2S_Attack),attacks);
        world->setFocus(); QTest::keyClick(world,Qt::Key_B);
        QTRY_COMPARE(tabs->currentWidget()->objectName(),QStringLiteral("inventoryPage"));
        // Tables and combo boxes own their keys (including Escape).
        auto* bagTable = window.findChild<QWidget*>(QStringLiteral("inventoryPage"))->findChild<QTableWidget*>(); QVERIFY(bagTable);
        bagTable->setFocus(); QTest::keyClick(bagTable,Qt::Key_G); QTest::keyClick(bagTable,Qt::Key_Escape);
        QCOMPARE(tabs->currentWidget()->objectName(),QStringLiteral("inventoryPage")); QVERIFY(!world->hasFocus());
        world->setFocus(); QTest::keyClick(world,Qt::Key_I);
        QCOMPARE(tabs->currentWidget()->objectName(),QStringLiteral("inventoryPage"));
        world->setFocus(); QTest::keyClick(world,Qt::Key_G);
        QTRY_COMPARE(tabs->currentWidget()->objectName(),QStringLiteral("guildPage"));
        QTest::keyClick(QApplication::focusWidget(),Qt::Key_B);
        QCOMPARE(tabs->currentWidget()->objectName(),QStringLiteral("guildPage")); // Guild-name typing is not a bag shortcut.
        QTest::keyClick(QApplication::focusWidget(),Qt::Key_Escape); QTRY_VERIFY(world->hasFocus());
        QTest::keyClick(world,Qt::Key_Return); QTRY_VERIFY(chat->hasFocus());
        QCOMPARE(tabs->currentWidget()->objectName(),QStringLiteral("chatPage"));
        auto* channel = window.findChild<QComboBox*>(QStringLiteral("chatChannel")); QVERIFY(channel);
        channel->setFocus(); QTest::keyClick(channel,Qt::Key_B); QTest::keyClick(channel,Qt::Key_Return);
        QCOMPARE(tabs->currentWidget()->objectName(),QStringLiteral("chatPage")); QVERIFY(!world->hasFocus());
        channel->setCurrentIndex(0); chat->setFocus();
        const auto skills = server.requests.count(PacketType::C2S_UseSkill);
        QTest::keyClicks(chat,"bigp1"); QTest::qWait(50);
        QCOMPARE(tabs->currentWidget()->objectName(),QStringLiteral("chatPage"));
        QCOMPARE(server.requests.count(PacketType::C2S_UseSkill),skills);
        QTest::keyClick(chat,Qt::Key_Return); QTRY_COMPARE(server.requests.count(PacketType::C2S_Chat),1);
        QTest::keyClick(chat,Qt::Key_Escape); QTRY_VERIFY(world->hasFocus());
        server.socket->write(frame(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,0,100,0,40,10,5}));
        QTRY_VERIFY(!skill->isEnabled() && !attack->isEnabled() && !pickup->isEnabled());
        QVERIFY(!server.invalid); session.logout();
    }
    void inventorySelectionTracksSlotAndItemIdentity()
    {
        GameWindow window;
        auto& session = window.session();
        auto* page = window.findChild<QWidget*>(QStringLiteral("inventoryPage")); QVERIFY(page);
        auto* bag = page->findChild<QTableWidget*>(); QVERIFY(bag);
        session.inventory[2] = InventoryItem{1,3,QStringLiteral("Potion"),4,0};
        session.inventory[7] = InventoryItem{1,5,QStringLiteral("Potion"),4,0};
        session.changed(GameSession::Inventory);
        QCOMPARE(bag->rowCount(),2);
        bag->setCurrentCell(0,0);
        session.inventory[2].quantity = 2;
        session.changed(GameSession::Inventory);
        QCOMPARE(bag->currentRow(),0); // Equal item IDs in another slot must not steal selection.
        QCOMPARE(bag->item(0,0)->data(Qt::UserRole).toUInt(),uint(2));
        bag->setCurrentCell(1,0);
        session.inventory[0] = InventoryItem{2,1,QStringLiteral("Sword"),0,0};
        session.changed(GameSession::Inventory);
        QCOMPARE(bag->currentRow(),2); // Display row may change while the selected bag slot stays7.
        QCOMPARE(bag->item(2,0)->data(Qt::UserRole).toUInt(),uint(7));
        session.inventory[7] = {};
        session.changed(GameSession::Inventory);
        QCOMPARE(bag->currentRow(),-1);
        QVERIFY(bag->selectedItems().isEmpty()); // Do not jump to another Potion stack.
        bag->setCurrentCell(1,0); // Slot2, currently Potion.
        session.inventory[2] = InventoryItem{3,1,QStringLiteral("Armor"),1,0};
        session.changed(GameSession::Inventory);
        QCOMPARE(bag->currentRow(),-1); // A replacement in the same slot is a new selection.
        QVERIFY(bag->selectedItems().isEmpty());
        session.changed(GameSession::Inventory);
        QCOMPARE(bag->currentRow(),-1); // A refresh with no selection must stay unselected.
    }
    void experienceUsesFullUint32Values_data()
    {
        QTest::addColumn<bool>("chinese");
        QTest::newRow("english") << false;
        QTest::newRow("traditional-chinese") << true;
    }
    void experienceUsesFullUint32Values()
    {
        QFETCH(bool,chinese);
        UiTranslator translator;
        if (chinese) QVERIFY(qApp->installTranslator(&translator));
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.inGame && session.local.hp == 100);
        auto* experience = window.findChild<QProgressBar*>(QStringLiteral("experience")); QVERIFY(experience);
        QVERIFY(experience->isVisible());
        const QString prefix = chinese ? QStringLiteral("經驗 ") : QStringLiteral("EXP ");
        const auto maximum = std::numeric_limits<uint32_t>::max();

        server.socket->write(frame(PacketType::S2C_ExpUpdate,S2C_ExpUpdate{3000000000u,maximum,44}));
        QTRY_COMPARE(experience->text(),prefix+QStringLiteral("3000000000 / 4294967295"));
        QCOMPARE(session.exp,uint32_t(3000000000u)); QCOMPARE(session.requiredExp,maximum);
        QCOMPARE(experience->minimum(),0); QCOMPARE(experience->maximum(),10000);
        // An independently specified approximately 69.85% fill, rather than a
        // second copy of the product's integer arithmetic. The old INT_MAX cap
        // would instead show a misleading full bar and truncated text.
        QVERIFY(experience->value() >= 6984 && experience->value() <= 6985);

        server.socket->write(frame(PacketType::S2C_ExpUpdate,S2C_ExpUpdate{maximum,maximum,44}));
        QTRY_COMPARE(experience->text(),prefix+QStringLiteral("4294967295 / 4294967295"));
        QCOMPARE(experience->value(),experience->maximum());
        QCOMPARE(session.exp,maximum); QCOMPARE(session.requiredExp,maximum);

        server.socket->write(frame(PacketType::S2C_ExpUpdate,S2C_ExpUpdate{3000000000u,100,44}));
        QTRY_COMPARE(experience->text(),prefix+QStringLiteral("3000000000 / 100"));
        QCOMPARE(experience->value(),experience->maximum()); // Fill clamps, raw XP does not.
        QCOMPARE(session.exp,uint32_t(3000000000u));

        server.socket->write(frame(PacketType::S2C_ExpUpdate,S2C_ExpUpdate{3000000000u,0,44}));
        QTRY_COMPARE(experience->text(),prefix+QStringLiteral("3000000000 / 0"));
        QCOMPARE(experience->minimum(),0); QCOMPARE(experience->maximum(),10000);
        QCOMPARE(experience->value(),0); // Determinate empty display, never range(0,0)/busy.
        QCOMPARE(session.exp,uint32_t(3000000000u)); QCOMPARE(session.requiredExp,uint32_t(0));
        QVERIFY(!server.invalid); session.logout();
    }
    void traditionalChineseUiAndServerMessages()
    {
        UiTranslator translator; QVERIFY(!translator.isEmpty()); QVERIFY(qApp->installTranslator(&translator));
        // QTranslator removes itself on destruction, including on a failing assertion.
        StubServer server; QVERIFY(server.listening); server.scenario();
        GameWindow window; window.show();
        QCOMPARE(window.findChild<QPushButton*>(QStringLiteral("loginButton"))->text(),QStringLiteral("登入"));
        auto* status = window.findChild<QLabel*>(QStringLiteral("loginStatus")); QVERIFY(status);
        QCOMPARE(status->text(),QStringLiteral("未連線"));
        QCOMPARE(uiText("Meteor"),QStringLiteral("隕石術"));
        QCOMPARE(serverUiText(QStringLiteral("Inventory full")),QStringLiteral("背包已滿"));
        QCOMPARE(uiText("Leader"),QStringLiteral("隊長"));
        QCOMPARE(uiText("Guild leader"),QStringLiteral("會長"));
        QCOMPARE(serverUiText(QStringLiteral("Invalid credentials")),QStringLiteral("帳號或密碼錯誤"));
        QCOMPARE(serverUiText(QStringLiteral("Username already taken")),QStringLiteral("此帳號名稱已被使用"));
        QCOMPARE(serverUiText(QStringLiteral("Guild is full")),QStringLiteral("公會人數已滿"));
        QCOMPARE(serverUiText(QStringLiteral("GM custom announcement")),QStringLiteral("GM custom announcement"));
        window.setLoginRequest(credentials(server.port())); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.inGame && session.monsters.contains(7));
        auto* tabs = window.findChild<QTabWidget*>(QStringLiteral("gameTabs")); QVERIFY(tabs);
        QCOMPARE(tabs->tabText(0),QStringLiteral("聊天"));
        QVERIFY(window.findChild<QPushButton*>(QStringLiteral("skillButton1"))->text().contains(QStringLiteral("斬擊")));
        QVERIFY(window.findChild<QLabel*>(QStringLiteral("heroIdentity"))->text().contains(QStringLiteral("戰士")));
        QCOMPARE(session.local.name,QStringLiteral("TestHero"));
        auto* world = static_cast<WorldView*>(window.findChild<QWidget*>(QStringLiteral("worldView"))); QVERIFY(world);
        QTest::mouseClick(world,Qt::LeftButton,Qt::NoModifier,world->projectWorld(session.monsters[7].position).toPoint());
        QTRY_VERIFY(window.findChild<QLabel*>(QStringLiteral("targetName"))->text().contains(QStringLiteral("史萊姆")));
        S2C_Error err{}; err.errorCode = 409; std::memcpy(err.message,"Inventory full",15);
        server.socket->write(frame(PacketType::S2C_Error,err));
        QTRY_VERIFY(session.history.back().contains(QStringLiteral("背包已滿")));
        auto* loginError = window.findChild<QLabel*>(QStringLiteral("loginError")); QVERIFY(loginError);
        QTRY_COMPARE(loginError->text(),QStringLiteral("背包已滿"));
        S2C_Error unknown{}; unknown.errorCode = 409;
        std::memcpy(unknown.message,"GM custom announcement",23);
        server.socket->write(frame(PacketType::S2C_Error,unknown));
        QTRY_COMPARE(loginError->text(),QStringLiteral("GM custom announcement"));
        S2C_ChatMessage message{}; message.senderId = 42; message.channel = uint8_t(ChatChannel::Normal);
        std::memcpy(message.senderName,"Inventory full",15); std::memcpy(message.message,"Inventory full",15);
        server.socket->write(frame(PacketType::S2C_ChatMessage,message));
        QTRY_VERIFY(session.history.back().contains(QStringLiteral("Inventory full: Inventory full")));
        // Exercise drawing under the real offscreen font setup, retaining the preview for review.
        QImage image(window.size(),QImage::Format_ARGB32_Premultiplied); image.fill(Qt::transparent); window.render(&image);
        const auto preview = qEnvironmentVariable("MMO_QT_ZH_PREVIEW");
        if (!preview.isEmpty()) QVERIFY(image.save(preview));
        session.logout();
    }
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
