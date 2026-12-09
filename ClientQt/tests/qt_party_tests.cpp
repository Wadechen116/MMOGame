#include "GameWindow.h"
#include "AppFonts.h"
#include <PartyRules.h>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QTableWidget>
#include <QTabWidget>
#include <QTcpServer>
#include <QtTest>

using namespace mmo::qtclient;
namespace {
template<class T> QByteArray frame(PacketType type,const T& value)
{
    const PacketHeader header{type,uint32_t(sizeof value)};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+
        QByteArray(reinterpret_cast<const char*>(&value),sizeof value);
}
template<class T> T read(const QByteArray& bytes)
{ T value{}; if (bytes.size() == qsizetype(sizeof value)) std::memcpy(&value,bytes.constData(),sizeof value); return value; }
LoginRequest credentials(quint16 port)
{
    LoginRequest request; request.port = port; request.username = QStringLiteral("party_account");
    request.password = QStringLiteral("secret123"); request.character = QStringLiteral("PartyHero"); return request;
}
S2C_PartySnapshot snapshot(uint32_t id = 17,uint8_t count = 1)
{
    S2C_PartySnapshot value{}; value.partyId = id; value.memberCount = count;
    if (id) {
        value.leaderAlias = 42;
        for (uint8_t i = 0; i < count; ++i) {
            value.members[i].alias = uint32_t(42+i);
            const auto name = QByteArray("Hero")+QByteArray::number(i);
            std::memcpy(value.members[i].name,name.constData(),size_t(name.size()));
        }
    }
    return value;
}
S2C_PartyInvite invitation(uint32_t id,uint32_t ttl = 30000)
{
    S2C_PartyInvite value{}; value.inviteId = id; value.inviterAlias = 90; value.partyId = 18;
    value.expiresInMs = ttl; std::memcpy(value.inviterName,"Inviter",7); return value;
}
class PartyServer : public QObject {
public:
    PartyServer()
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
                    incoming.remove(0,qsizetype(sizeof header)+header.size); requests.push_back({header.type,body});
                    if (header.type == PacketType::C2S_Login) {
                        S2C_LoginResult result{}; result.success = 1; result.accountId = 42;
                        send(PacketType::S2C_LoginResult,result);
                    } else if (header.type == PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
                        send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,40,40,10,5});
                    } else if (header.type == PacketType::C2S_PartyCapabilities && advertise) {
                        send(PacketType::S2C_PartyReady,S2C_PartyReady{1,7,30000});
                        send(PacketType::S2C_PartySnapshot,S2C_PartySnapshot{});
                    }
                }
            });
        });
    }
    template<class T> void send(PacketType type,const T& value) { socket->write(frame(type,value)); }
    QByteArray last(PacketType type) const
    { for (auto i = requests.crbegin(); i != requests.crend(); ++i) if (i->first == type) return i->second; return {}; }
    int count(PacketType type) const
    { int count = 0; for (const auto& r : requests) if (r.first == type) ++count; return count; }
    quint16 port() const { return listener.serverPort(); }
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QVector<QPair<PacketType,QByteArray>> requests;
    QByteArray incoming;
    bool listening = false,advertise = true,invalid = false;
};
}
class PartyTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void capabilityAndSoloCreate()
    {
        PartyServer server; QVERIFY(server.listening); server.advertise = false;
        GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        QTRY_COMPARE(server.count(PacketType::C2S_PartyCapabilities),1);
        QVERIFY(!session.partyReady); QVERIFY(!session.createParty()); QVERIFY(!session.inviteParty(43));
        server.send(PacketType::S2C_PartyReady,S2C_PartyReady{1,7,30000}); QTRY_VERIFY(session.partyReady);
        QVERIFY(session.createParty()); QTRY_COMPARE(server.count(PacketType::C2S_PartyCreate),1);
        const auto request = read<C2S_PartyCreate>(server.last(PacketType::C2S_PartyCreate));
        QCOMPARE(request.requestId,uint32_t(1)); QCOMPARE(request.expectedPartyId,uint32_t(0));
        server.send(PacketType::S2C_PartyResult,S2C_PartyResult{request.requestId,6,0,17,0});
        QTest::qWait(20); QCOMPARE(session.party.id,uint32_t(0)); // Result never invents membership.
        server.send(PacketType::S2C_PartySnapshot,snapshot()); QTRY_COMPARE(session.party.id,uint32_t(17));
        QCOMPARE(session.party.members.size(),qsizetype(1)); QVERIFY(!session.createParty());
        QVERIFY(session.chat(ChatChannel::Party,QStringLiteral("solo"))); QTRY_COMPARE(server.count(PacketType::C2S_Chat),1);
        QCOMPARE(read<C2S_Chat>(server.last(PacketType::C2S_Chat)).channel,uint8_t(2));
        session.logout(); QVERIFY(!session.partyReady); QCOMPARE(session.party.id,uint32_t(0)); QVERIFY(session.party.members.isEmpty());
        QVERIFY(!server.invalid);
    }
    void sevenMemberSnapshotAndLateResult()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.partyReady);
        QVERIFY(session.syncParty()); QTRY_COMPARE(server.count(PacketType::C2S_PartySync),1);
        const auto request = read<C2S_PartySync>(server.last(PacketType::C2S_PartySync));
        server.send(PacketType::S2C_PartySnapshot,snapshot(29,7)); QTRY_COMPARE(session.party.members.size(),qsizetype(7));
        server.send(PacketType::S2C_PartyResult,S2C_PartyResult{request.requestId,5,0,17,0});
        QTest::qWait(20); QCOMPARE(session.party.id,uint32_t(29));
        QVERIFY(!session.inviteParty(99)); QVERIFY(!session.kickParty(99));
        QVERIFY(session.delegateParty(43)); QTRY_COMPARE(server.count(PacketType::C2S_PartyDelegate),1);
        const auto delegate = read<C2S_PartyDelegate>(server.last(PacketType::C2S_PartyDelegate));
        QCOMPARE(delegate.expectedPartyId,uint32_t(29)); QCOMPARE(delegate.targetAlias,uint32_t(43));
        QVERIFY(delegate.requestId > request.requestId);
        server.send(PacketType::S2C_PartySnapshot,S2C_PartySnapshot{}); QTRY_VERIFY(!session.party.id);
        QVERIFY(!session.chat(ChatChannel::Party,QStringLiteral("must not leak")));
    }
    void inviteCorrelationAndExpiry()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.partyReady);
        server.send(PacketType::S2C_PartyInvite,invitation(10)); QTRY_COMPARE(session.partyInvitation.id,uint32_t(10));
        server.send(PacketType::S2C_PartyInviteClosed,S2C_PartyInviteClosed{10,2});
        server.send(PacketType::S2C_PartyInvite,invitation(11)); QTRY_COMPARE(session.partyInvitation.id,uint32_t(11));
        server.send(PacketType::S2C_PartyInviteClosed,S2C_PartyInviteClosed{10,3}); QTest::qWait(20);
        QCOMPARE(session.partyInvitation.id,uint32_t(11));
        QVERIFY(session.respondParty(true)); QVERIFY(!session.respondParty(true));
        QTRY_COMPARE(server.count(PacketType::C2S_PartyRespond),1);
        const auto response = read<C2S_PartyRespond>(server.last(PacketType::C2S_PartyRespond));
        QCOMPARE(response.inviteId,uint32_t(11)); QCOMPARE(response.accept,uint8_t(1));
        server.send(PacketType::S2C_PartyInviteClosed,S2C_PartyInviteClosed{11,0}); QTRY_VERIFY(!session.partyInvitation.id);
        server.send(PacketType::S2C_PartyInvite,invitation(12,1000)); QTRY_COMPARE(session.partyInvitation.id,uint32_t(12));
        QTRY_VERIFY(!session.partyInvitation.id); QVERIFY(!session.respondParty(true)); QVERIFY(!session.partyResponding);
    }
    void malformedSnapshotClosesConnection()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.partyReady);
        auto bad = snapshot(); bad.members[0].alias = bad.leaderAlias = 77; // Valid syntax, wrong recipient identity.
        QVERIFY(PartyRules::Valid(bad)); server.send(PacketType::S2C_PartySnapshot,bad);
        QTRY_VERIFY(!session.inGame); QVERIFY(!session.partyReady); QVERIFY(session.party.members.isEmpty());
    }
    void partyPanelAndChatPrefix()
    {
        PartyServer server; GameWindow window; window.setLoginRequest(credentials(server.port())); window.startLogin(); window.show();
        QTRY_VERIFY(window.session().partyReady);
        auto* create = window.findChild<QPushButton*>(QStringLiteral("partyCreate"));
        auto* tabs = window.findChild<QTabWidget*>(QStringLiteral("gameTabs"));
        auto* page = window.findChild<QWidget*>(QStringLiteral("partyPage"));
        auto* input = window.findChild<QLineEdit*>(QStringLiteral("chatInput"));
        auto* members = window.findChild<QTableWidget*>(QStringLiteral("partyMembers"));
        QVERIFY(create && tabs && page && input && members); QVERIFY(create->isEnabled());
        create->click(); QTRY_COMPARE(server.count(PacketType::C2S_PartyCreate),1);
        server.send(PacketType::S2C_PartySnapshot,snapshot(17,7)); QTRY_COMPARE(members->rowCount(),7);
        QVERIFY(!create->isEnabled());
        tabs->setCurrentIndex(0); input->setFocus(); QTest::keyClicks(input,"p"); QCOMPARE(input->text(),QStringLiteral("p"));
        QCOMPARE(tabs->currentIndex(),0); input->setText(QStringLiteral(";party only")); QTest::keyClick(input,Qt::Key_Return);
        QTRY_COMPARE(server.count(PacketType::C2S_Chat),1);
        const auto chat = read<C2S_Chat>(server.last(PacketType::C2S_Chat));
        QCOMPARE(chat.channel,uint8_t(2)); QCOMPARE(QByteArray(chat.message),QByteArray("party only"));
        tabs->setFocus(); QTest::keyClick(tabs,Qt::Key_P); QCOMPARE(tabs->currentWidget(),page);
    }
};
QTEST_MAIN(PartyTests)
#include "qt_party_tests.moc"
