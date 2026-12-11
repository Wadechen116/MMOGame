#include "ReleaseHelloFixture.h"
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
LoginRequest credentials(quint16 port,uint16_t version = 2)
{
    LoginRequest request; request.port = port; request.username = QStringLiteral("party_account");
    request.password = QStringLiteral("secret123"); request.character = QStringLiteral("PartyHero");
    request.partyVersion = version; return request;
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
S2C_PartyMemberVitals vitals(uint32_t party = 17,uint8_t count = 1,uint8_t flags = PartyRules::VitalsFull)
{
    S2C_PartyMemberVitals value{}; value.partyId = party; value.flags = flags; value.count = count;
    for (uint8_t i = 0; i < count; ++i) value.members[i] = PartyMemberVitals{uint32_t(42+i),100-i,200,0,0,0};
    return value;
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
                    incoming.remove(0,qsizetype(sizeof header)+header.size);
                    if (test::ReplyReleaseHello(socket,header.type,body)) continue;
                    requests.push_back({header.type,body});
                    if (header.type == PacketType::C2S_Login) {
                        S2C_LoginResult result{}; result.success = 1; result.accountId = 42;
                        send(PacketType::S2C_LoginResult,result);
                    } else if (header.type == PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
                        send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,40,40,10,5});
                    } else if (header.type == PacketType::C2S_PartyCapabilities && advertise) {
                        const auto capability = read<C2S_PartyCapabilities>(body);
                        send(PacketType::S2C_PartyReady,S2C_PartyReady{capability.version,7,30000});
                        send(PacketType::S2C_PartySnapshot,S2C_PartySnapshot{});
                        if (capability.version == 2) send(PacketType::S2C_PartyMemberVitals,vitals(0,0));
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
        server.send(PacketType::S2C_PartyReady,S2C_PartyReady{2,7,30000}); QTRY_VERIFY(session.partyReady);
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
    void earlyTimeoutRetainsUnexpiredInvitation()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.partyReady);
        server.send(PacketType::S2C_PartyInvite,invitation(13,100)); QTRY_COMPARE(session.partyInvitation.id,uint32_t(13));
        // Put the deadline beyond the already scheduled wakeup to simulate an
        // early timer delivery deterministically, without relying on OS jitter.
        session.partyInvitation.deadline += 1000;
        QTest::qWait(150);
        QCOMPARE(session.partyInvitation.id,uint32_t(13));
        QVERIFY(session.partyInviteRemainingMs() > 0);
        QVERIFY(session.respondParty(true));
        QTRY_COMPARE(server.count(PacketType::C2S_PartyRespond),1);
        QTRY_VERIFY(!session.partyInvitation.id);
        QVERIFY(!session.partyResponding);
    }
    void malformedSnapshotClosesConnection()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.partyReady);
        auto bad = snapshot(); bad.members[0].alias = bad.leaderAlias = 77; // Valid syntax, wrong recipient identity.
        QVERIFY(PartyRules::Valid(bad)); server.send(PacketType::S2C_PartySnapshot,bad);
        QTRY_VERIFY(!session.inGame); QVERIFY(!session.partyReady); QVERIFY(session.party.members.isEmpty());
    }
    void vitalsFullDeltaAndSnapshotReset()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.partyVitalsReady);
        QCOMPARE(session.partyVersion,uint16_t(2));
        QCOMPARE(read<C2S_PartyCapabilities>(server.last(PacketType::C2S_PartyCapabilities)).version,uint16_t(2));
        server.send(PacketType::S2C_PartySnapshot,snapshot(17,7));
        QTRY_COMPARE(session.party.members.size(),qsizetype(7)); QVERIFY(!session.partyVitalsReady);
        for (const auto& member : session.party.members) QVERIFY(!member.vitalsKnown);
        auto full = vitals(17,7); full.members[0].hp = 0; // Death is a valid HP value, including self.
        server.send(PacketType::S2C_PartyMemberVitals,full); QTRY_VERIFY(session.partyVitalsReady);
        QCOMPARE(session.party.members[0].hp,int32_t(0)); QCOMPARE(session.party.members[0].hpMax,int32_t(200));
        for (const auto& member : session.party.members) { QVERIFY(member.vitalsKnown); QVERIFY(!member.shieldAvailable); }
        auto delta = vitals(17,1,0); delta.members[0] = PartyMemberVitals{43,300,400,25,50,PartyRules::ShieldAvailable};
        server.send(PacketType::S2C_PartyMemberVitals,delta); QTRY_COMPARE(session.party.members[1].hp,int32_t(300));
        QCOMPARE(session.party.members[1].hpMax,int32_t(400)); QCOMPARE(session.party.members[0].hp,int32_t(0));
        QVERIFY(session.party.members[1].shieldAvailable); QCOMPARE(session.party.members[1].shield,int32_t(25));
        // Even the same membership Snapshot invalidates every old number.
        server.send(PacketType::S2C_PartySnapshot,snapshot(17,7)); QTRY_VERIFY(!session.partyVitalsReady);
        for (const auto& member : session.party.members) { QVERIFY(!member.vitalsKnown); QCOMPARE(member.hp,int32_t(0)); }
        auto reordered = snapshot(17,7); std::swap(reordered.members[0],reordered.members[1]); reordered.leaderAlias = 43;
        server.send(PacketType::S2C_PartySnapshot,reordered); QTRY_COMPARE(session.party.leader,uint32_t(43));
        std::swap(full.members[0],full.members[1]);
        server.send(PacketType::S2C_PartyMemberVitals,full); QTRY_VERIFY(session.partyVitalsReady);
        QCOMPARE(session.party.members[0].alias,uint32_t(43)); QCOMPARE(session.party.members[0].hp,int32_t(99));
        server.send(PacketType::S2C_PartySnapshot,S2C_PartySnapshot{}); QTRY_VERIFY(!session.party.id);
        QVERIFY(!session.partyVitalsReady); QVERIFY(session.party.members.isEmpty());
        server.send(PacketType::S2C_PartyMemberVitals,vitals(0,0)); QTRY_VERIFY(session.partyVitalsReady);
        session.logout(); QVERIFY(!session.partyVitalsReady); QCOMPARE(session.partyVersion,uint16_t(0));
    }
    void vitalsInvalidState_data()
    {
        QTest::addColumn<int>("scenario");
        QTest::newRow("before-ready") << 0;
        QTest::newRow("before-snapshot") << 1;
        QTest::newRow("delta-before-full") << 2;
        QTest::newRow("foreign-party") << 3;
        QTest::newRow("foreign-alias") << 4;
        QTest::newRow("incomplete-full") << 5;
        QTest::newRow("reordered-full") << 6;
        QTest::newRow("duplicate-alias") << 7;
        QTest::newRow("invalid-hp") << 8;
        QTest::newRow("unavailable-shield-data") << 9;
        QTest::newRow("late-after-leave") << 10;
        QTest::newRow("unknown-flags") << 11;
        QTest::newRow("nonzero-tail") << 12;
        QTest::newRow("bad-length") << 13;
    }
    void vitalsInvalidState()
    {
        QFETCH(int,scenario);
        PartyServer server; server.advertise = scenario > 1;
        GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        if (scenario == 1) { server.send(PacketType::S2C_PartyReady,S2C_PartyReady{2,7,30000}); QTRY_VERIFY(session.partyReady); }
        if (scenario > 1) {
            QTRY_VERIFY(session.partyVitalsReady);
            server.send(PacketType::S2C_PartySnapshot,snapshot(17,2)); QTRY_COMPARE(session.party.members.size(),qsizetype(2));
            if (scenario != 2) { server.send(PacketType::S2C_PartyMemberVitals,vitals(17,2)); QTRY_VERIFY(session.partyVitalsReady); }
        }
        auto bad = vitals(17,2,0);
        if (scenario <= 1) bad.flags = PartyRules::VitalsFull;
        if (scenario == 3) bad.partyId = 18;
        if (scenario == 4) bad.members[0].alias = 90;
        if (scenario == 5) bad = vitals(17,1);
        if (scenario == 6) { bad.flags = PartyRules::VitalsFull; std::swap(bad.members[0],bad.members[1]); }
        if (scenario == 7) bad.members[1].alias = bad.members[0].alias;
        if (scenario == 8) bad.members[0].hp = -1;
        if (scenario == 9) bad.members[0].shield = 1;
        if (scenario == 10) { server.send(PacketType::S2C_PartySnapshot,S2C_PartySnapshot{}); QTRY_VERIFY(!session.party.id); }
        if (scenario == 11) bad.flags = 2;
        if (scenario == 12) bad.members[6].hp = 1;
        if (scenario == 13) {
            const auto bytes = frame(PacketType::S2C_PartyMemberVitals,bad);
            auto header = read<PacketHeader>(bytes.left(sizeof(PacketHeader))); --header.size;
            server.socket->write(QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+bytes.mid(sizeof header,header.size));
        } else server.send(PacketType::S2C_PartyMemberVitals,bad);
        QTRY_VERIFY(!session.inGame); QVERIFY(!session.partyReady); QVERIFY(!session.partyVitalsReady);
        QVERIFY(session.party.members.isEmpty()); QCOMPARE(session.partyVersion,uint16_t(0));
    }
    void negotiatedVersionMismatch_data()
    {
        QTest::addColumn<uint16_t>("requested"); QTest::addColumn<uint16_t>("reply");
        QTest::newRow("v2-downgrade") << uint16_t(2) << uint16_t(1);
        QTest::newRow("v1-upgrade") << uint16_t(1) << uint16_t(2);
        QTest::newRow("unknown") << uint16_t(2) << uint16_t(3);
    }
    void negotiatedVersionMismatch()
    {
        QFETCH(uint16_t,requested); QFETCH(uint16_t,reply);
        PartyServer server; server.advertise = false; GameSession session;
        QVERIFY(session.login(credentials(server.port(),requested))); QTRY_VERIFY(session.inGame);
        server.send(PacketType::S2C_PartyReady,S2C_PartyReady{reply,7,30000}); QTRY_VERIFY(!session.inGame);
        QVERIFY(!session.partyReady); QCOMPARE(server.count(PacketType::C2S_PartyCapabilities),1);
    }
    void legacyVersionRejectsVitals()
    {
        PartyServer server; GameSession session; QVERIFY(session.login(credentials(server.port(),1))); QTRY_VERIFY(session.partyReady);
        QCOMPARE(session.partyVersion,uint16_t(1)); QVERIFY(!session.partyVitalsReady);
        QCOMPARE(read<C2S_PartyCapabilities>(server.last(PacketType::C2S_PartyCapabilities)).version,uint16_t(1));
        server.send(PacketType::S2C_PartySnapshot,snapshot()); QTRY_COMPARE(session.party.id,uint32_t(17));
        QVERIFY(!session.party.members[0].vitalsKnown);
        server.send(PacketType::S2C_PartyMemberVitals,vitals()); QTRY_VERIFY(!session.inGame);
        QVERIFY(session.party.members.isEmpty());
    }
    void capabilityRejectionDoesNotFallback()
    {
        PartyServer server; server.advertise = false;
        GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.inGame);
        QTRY_COMPARE(server.count(PacketType::C2S_PartyCapabilities),1);
        S2C_Error rejected{}; rejected.errorCode = 400;
        std::memcpy(rejected.message,"Unsupported party version",25);
        server.send(PacketType::S2C_Error,rejected); QTest::qWait(50);
        QVERIFY(session.inGame); QVERIFY(!session.partyReady); QVERIFY(!session.partyVitalsReady);
        QCOMPARE(server.count(PacketType::C2S_PartyCapabilities),1);
        QCOMPARE(server.count(PacketType::C2S_Login),1); QCOMPARE(server.count(PacketType::C2S_CreateCharacter),1);
        auto invalid = credentials(server.port(),4); GameSession unsupported;
        QVERIFY(!unsupported.login(invalid));
    }
    void legacyPanelDoesNotInventVitals()
    {
        PartyServer server; GameWindow window; window.setLoginRequest(credentials(server.port(),1)); window.startLogin();
        QTRY_VERIFY(window.session().partyReady);
        server.send(PacketType::S2C_PartySnapshot,snapshot());
        auto* members = window.findChild<QTableWidget*>(QStringLiteral("partyMembers")); QVERIFY(members);
        QTRY_COMPARE(members->rowCount(),1);
        QCOMPARE(window.session().local.hp,100); QCOMPARE(window.session().local.mp,40);
        QCOMPARE(members->item(0,2)->text(),QStringLiteral("Not provided"));
        QCOMPARE(members->item(0,3)->text(),QStringLiteral("Not provided"));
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
        QCOMPARE(members->columnCount(),4); QCOMPARE(members->item(0,2)->text(),QStringLiteral("Waiting…"));
        auto full = vitals(17,7);
        server.send(PacketType::S2C_PartyMemberVitals,full);
        QTRY_COMPARE(members->item(0,2)->text(),QStringLiteral("100 / 200"));
        QCOMPARE(members->item(0,3)->text(),QStringLiteral("Not provided"));
        QCOMPARE(window.session().local.mp,40); // MP is never displayed as Shield.
        auto delta = vitals(17,1,0); delta.members[0].hp = 0;
        server.send(PacketType::S2C_PartyMemberVitals,delta); QTRY_COMPARE(members->item(0,2)->text(),QStringLiteral("0 / 200"));
        delta.members[0].fields = PartyRules::ShieldAvailable; delta.members[0].shield = 5; delta.members[0].shieldMax = 10;
        server.send(PacketType::S2C_PartyMemberVitals,delta); QTRY_COMPARE(members->item(0,3)->text(),QStringLiteral("5 / 10"));
        delta.members[0].fields = 0; delta.members[0].shield = delta.members[0].shieldMax = 0;
        server.send(PacketType::S2C_PartyMemberVitals,delta); QTRY_COMPARE(members->item(0,3)->text(),QStringLiteral("Not provided"));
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
