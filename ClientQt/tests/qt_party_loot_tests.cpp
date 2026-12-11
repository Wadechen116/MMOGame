#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "AppFonts.h"
#include <PartyRules.h>
#include <QComboBox>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QPixmap>
#include <QTabWidget>
#include <QTcpServer>
#include <QtTest>

using namespace mmo::qtclient;
namespace {
template<class T> QByteArray frame(PacketType type, const T& value)
{
    const PacketHeader header{type, uint32_t(sizeof value)};
    return QByteArray(reinterpret_cast<const char*>(&header), sizeof header) +
        QByteArray(reinterpret_cast<const char*>(&value), sizeof value);
}
LoginRequest loginFor(quint16 port, uint16_t version = 3)
{
    LoginRequest request; request.port = port; request.partyVersion = version;
    request.username = QStringLiteral("loot_account"); request.password = QStringLiteral("secret123");
    request.character = QStringLiteral("LootHero"); return request;
}
S2C_PartySnapshot snapshot(uint32_t party = 17, bool selfLeads = true)
{
    S2C_PartySnapshot value{}; value.partyId = party;
    if (party) {
        value.memberCount = 2; value.leaderAlias = selfLeads ? 42u : 43u;
        value.members[0].alias = value.leaderAlias; value.members[1].alias = selfLeads ? 43u : 42u;
        std::memcpy(value.members[0].name, "Leader", 6); std::memcpy(value.members[1].name, "Member", 6);
    }
    return value;
}
class Fixture : public QObject {
public:
    Fixture()
    {
        listening = listener.listen(QHostAddress::LocalHost, 0);
        connect(&listener, &QTcpServer::newConnection, this, [this] {
            socket = listener.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, this, [this] {
                incoming += socket->readAll();
                while (incoming.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{};
                    const auto status = PacketValidation::InspectClientPacket(incoming.constData(), size_t(incoming.size()), header);
                    if (status == PacketValidation::FrameStatus::Incomplete) return;
                    if (status == PacketValidation::FrameStatus::Invalid) { invalid = true; socket->abort(); return; }
                    const auto body = incoming.mid(sizeof header, header.size);
                    incoming.remove(0, qsizetype(sizeof header) + header.size);
                    if (test::ReplyReleaseHello(socket,header.type,body)) continue;
                    if (header.type == PacketType::C2S_Login) {
                        S2C_LoginResult result{}; result.success = 1; result.accountId = 42;
                        send(PacketType::S2C_LoginResult, result);
                    } else if (header.type == PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated, S2C_CharacterCreated{42});
                        send(PacketType::S2C_PlayerUpdate, S2C_PlayerUpdate{42,1,100,100,40,40,10,5});
                    } else if (header.type == PacketType::C2S_PartyCapabilities && advertise) {
                        const auto version = PacketValidation::Read<C2S_PartyCapabilities>(body.constData()).version;
                        send(PacketType::S2C_PartyReady, S2C_PartyReady{version,7,30000});
                        if (advertiseSnapshot) {
                            send(PacketType::S2C_PartySnapshot, S2C_PartySnapshot{});
                            if (PartyRules::SupportsLoot(version)) send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{0,0});
                        }
                    } else if (header.type == PacketType::C2S_PartyLootMode) {
                        requests.push_back(PacketValidation::Read<C2S_PartyLootMode>(body.constData()));
                    }
                }
            });
        });
    }
    template<class T> void send(PacketType type, const T& value) { socket->write(frame(type,value)); }
    quint16 port() const { return listener.serverPort(); }
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray incoming;
    QVector<C2S_PartyLootMode> requests;
    bool listening = false, advertise = true, advertiseSnapshot = true, invalid = false;
};
}
class LootTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        configureOffscreenFonts();
        QCOMPARE(LoginRequest{}.partyVersion, uint16_t(2)); // normal defaults stay unchanged until gameplay is wired
    }
    void authoritativeStateAndRequestCorrelation()
    {
        Fixture server; QVERIFY(server.listening);
        GameSession session; QVERIFY(session.login(loginFor(server.port()))); QTRY_VERIFY(session.partyLootKnown);
        QVERIFY(!session.setPartyLootMode(2));
        server.send(PacketType::S2C_PartySnapshot, snapshot()); QTRY_COMPARE(session.party.id, uint32_t(17));
        QVERIFY(!session.partyLootKnown); QVERIFY(!session.setPartyLootMode(2));
        server.send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{17,0}); QTRY_VERIFY(session.canSetPartyLootMode());
        QVERIFY(session.setPartyLootMode(2)); QVERIFY(session.partyLootPending); QCOMPARE(session.partyLootMode, uint8_t(0));
        QVERIFY(!session.setPartyLootMode(1)); QTRY_COMPARE(server.requests.size(), qsizetype(1));
        const auto first = server.requests[0]; QVERIFY(first.requestId); QCOMPARE(first.expectedPartyId, uint32_t(17)); QCOMPARE(first.mode, uint8_t(2));
        server.send(PacketType::S2C_PartyResult, S2C_PartyResult{first.requestId,8,0,17,0});
        QTRY_VERIFY(!session.partyLootPending); QVERIFY(!session.partyLootKnown); QVERIFY(!session.canSetPartyLootMode());
        QCOMPARE(session.partyLootMode, uint8_t(0)); // a successful result never invents the mode
        server.send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{17,2}); QTRY_COMPARE(session.partyLootMode, uint8_t(2));
        QVERIFY(session.canSetPartyLootMode()); QVERIFY(session.setPartyLootMode(1)); QTRY_COMPARE(server.requests.size(), qsizetype(2));
        const auto second = server.requests[1]; QVERIFY(second.requestId > first.requestId);
        server.send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{17,1}); QTRY_COMPARE(session.partyLootMode, uint8_t(1));
        QVERIFY(session.partyLootPending);
        server.send(PacketType::S2C_PartyResult, S2C_PartyResult{first.requestId,8,0,17,0}); QTest::qWait(10);
        QVERIFY(session.partyLootPending); // late cached result cannot complete another request
        server.send(PacketType::S2C_PartyResult, S2C_PartyResult{second.requestId,8,0,17,0}); QTRY_VERIFY(!session.partyLootPending);
        QVERIFY(session.partyLootKnown); QVERIFY(!server.invalid);
        session.logout(); QVERIFY(!session.partyLootKnown); QVERIFY(!session.partyLootPending); QCOMPARE(session.partyLootMode, uint8_t(0));
    }
    void leaderUiAndRefusedChange()
    {
        Fixture server; QVERIFY(server.listening);
        GameWindow window; window.show(); auto& session = window.session();
        auto* modes = window.findChild<QComboBox*>(QStringLiteral("partyLootMode"));
        auto* apply = window.findChild<QPushButton*>(QStringLiteral("partyLootApply"));
        auto* label = window.findChild<QLabel*>(QStringLiteral("partyLootInfo"));
        QVERIFY(modes && apply && label);
        QVERIFY(session.login(loginFor(server.port()))); QTRY_VERIFY(session.partyLootKnown);
        server.send(PacketType::S2C_PartySnapshot, snapshot());
        server.send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{17,0}); QTRY_VERIFY(modes->isEnabled());
        QVERIFY(!apply->isEnabled()); modes->setCurrentIndex(modes->findData(2)); QVERIFY(apply->isEnabled());
        const auto screenshot = qEnvironmentVariable("MMO_LOOT_QT_SCREENSHOT");
        if (!screenshot.isEmpty()) {
            auto* tabs = window.findChild<QTabWidget*>();
            auto* page = window.findChild<QWidget*>(QStringLiteral("partyPage")); QVERIFY(tabs && page);
            tabs->setCurrentWidget(page); window.resize(1280,820); QTest::qWait(50);
            QVERIFY(window.grab().save(screenshot));
            window.resize(980,680); QTest::qWait(50);
            QVERIFY(window.grab().save(screenshot + QStringLiteral(".minimum.png")));
        }
        QTest::mouseClick(apply, Qt::LeftButton); QTRY_COMPARE(server.requests.size(), qsizetype(1));
        QVERIFY(!modes->isEnabled()); QVERIFY(!apply->isEnabled()); QCOMPARE(session.partyLootMode, uint8_t(0));
        server.send(PacketType::S2C_PartyResult, S2C_PartyResult{server.requests[0].requestId,8,3,17,0});
        QTRY_VERIFY(!session.partyLootPending); QVERIFY(session.partyLootKnown); QCOMPARE(session.partyLootMode, uint8_t(0));
        QVERIFY(label->text().contains(QStringLiteral("Basic")));
        server.send(PacketType::S2C_PartySnapshot, snapshot(17,false));
        server.send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{17,1});
        QTRY_COMPARE(session.party.leader, uint32_t(43)); QVERIFY(!session.canSetPartyLootMode()); QVERIFY(!modes->isEnabled());
        QVERIFY(!session.setPartyLootMode(2));
        server.send(PacketType::S2C_PartySnapshot, snapshot(0));
        server.send(PacketType::S2C_PartyLootMode, S2C_PartyLootMode{0,0}); QTRY_COMPARE(session.party.id, uint32_t(0));
        QTRY_VERIFY(session.partyLootKnown); QCOMPARE(session.partyLootMode,uint8_t(0)); QVERIFY(!apply->isEnabled());
    }
    void v3VitalsStillWork()
    {
        Fixture server; GameSession session; QVERIFY(session.login(loginFor(server.port()))); QTRY_VERIFY(session.partyReady);
        server.send(PacketType::S2C_PartySnapshot, snapshot());
        S2C_PartyMemberVitals vitals{}; vitals.partyId=17; vitals.flags=PartyRules::VitalsFull; vitals.count=2;
        vitals.members[0]={42,50,100,0,0,0}; vitals.members[1]={43,75,100,0,0,0};
        server.send(PacketType::S2C_PartyMemberVitals,vitals); QTRY_VERIFY(session.partyVitalsReady);
        QCOMPARE(session.party.members[0].hp,int32_t(50)); QCOMPARE(session.party.members[1].hp,int32_t(75));
    }
    void legacyUiKeepsLootControlsHidden()
    {
        Fixture server; GameWindow window; window.show(); auto& session=window.session();
        QVERIFY(session.login(loginFor(server.port(),2))); QTRY_VERIFY(session.partyReady);
        auto* tabs=window.findChild<QTabWidget*>(); auto* page=window.findChild<QWidget*>(QStringLiteral("partyPage"));
        QVERIFY(tabs && page); tabs->setCurrentWidget(page); QTest::qWait(10);
        auto* modes=window.findChild<QComboBox*>(QStringLiteral("partyLootMode"));
        auto* apply=window.findChild<QPushButton*>(QStringLiteral("partyLootApply"));
        auto* label=window.findChild<QLabel*>(QStringLiteral("partyLootInfo"));
        QVERIFY(modes && apply && label); QVERIFY(!page->isHidden());
        QVERIFY(modes->isHidden()); QVERIFY(apply->isHidden()); QVERIFY(label->isHidden());
        QVERIFY(!session.canSetPartyLootMode());
    }
    void malformedState_data()
    {
        QTest::addColumn<uint32_t>("party"); QTest::addColumn<uint8_t>("mode"); QTest::addColumn<int>("length");
        QTest::newRow("wrong party") << uint32_t(18) << uint8_t(0) << 5;
        QTest::newRow("invalid mode") << uint32_t(17) << uint8_t(3) << 5;
        QTest::newRow("max mode") << uint32_t(17) << uint8_t(255) << 5;
        QTest::newRow("short") << uint32_t(17) << uint8_t(0) << 4;
        QTest::newRow("long") << uint32_t(17) << uint8_t(0) << 6;
    }
    void malformedState()
    {
        QFETCH(uint32_t,party); QFETCH(uint8_t,mode); QFETCH(int,length);
        Fixture server; GameSession session; QVERIFY(session.login(loginFor(server.port()))); QTRY_VERIFY(session.partyReady);
        server.send(PacketType::S2C_PartySnapshot,snapshot()); QTRY_COMPARE(session.party.id,uint32_t(17));
        const S2C_PartyLootMode value{party,mode}; QByteArray body(reinterpret_cast<const char*>(&value),sizeof value); body.resize(length);
        const PacketHeader header{PacketType::S2C_PartyLootMode,uint32_t(length)};
        server.socket->write(QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body);
        QTRY_VERIFY(!session.inGame); QVERIFY(!session.partyLootKnown);
    }
    void unnegotiatedState_data()
    {
        QTest::addColumn<int>("phase");
        QTest::newRow("before ready") << 0; QTest::newRow("before snapshot") << 1;
        QTest::newRow("legacy v1") << 2; QTest::newRow("v2") << 3;
    }
    void unnegotiatedState()
    {
        QFETCH(int,phase); Fixture server; server.advertise=phase!=0; server.advertiseSnapshot=phase!=1;
        GameSession session; const uint16_t version=phase==2 ? 1 : phase==3 ? 2 : 3;
        QVERIFY(session.login(loginFor(server.port(),version))); QTRY_VERIFY(session.inGame);
        if (phase!=0) QTRY_VERIFY(session.partyReady);
        server.send(PacketType::S2C_PartyLootMode,S2C_PartyLootMode{0,0}); QTRY_VERIFY(!session.inGame);
    }
};
QTEST_MAIN(LootTests)
#include "qt_party_loot_tests.moc"
