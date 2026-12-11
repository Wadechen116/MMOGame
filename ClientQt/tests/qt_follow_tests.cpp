#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "AppFonts.h"
#include <PartyRules.h>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QLabel>
#include <QLineF>
#include <QMap>
#include <QPointer>
#include <QPushButton>
#include <QTableWidget>
#include <QTabWidget>
#include <QTcpServer>
#include <QtTest>
#include <cmath>

using namespace mmo::qtclient;

namespace {
template<class T> QByteArray frame(PacketType type,const T& value)
{
    const PacketHeader header{type,uint32_t(sizeof value)};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+
        QByteArray(reinterpret_cast<const char*>(&value),sizeof value);
}
template<class T> T read(const QByteArray& body)
{
    T value{};
    if (body.size() == qsizetype(sizeof value)) std::memcpy(&value,body.constData(),sizeof value);
    return value;
}
LoginRequest credentials(quint16 port,uint16_t version = 2)
{
    LoginRequest request;
    request.port = port; request.username = QStringLiteral("follow_account");
    request.password = QStringLiteral("fixture123"); request.character = QStringLiteral("FollowHero");
    request.partyVersion = version;
    return request;
}
QString name(uint32_t id)
{
    return id == 42 ? QStringLiteral("Self") : id == 77 ? QStringLiteral("TargetA") :
        id == 78 ? QStringLiteral("TargetB") : QStringLiteral("Outsider");
}

// A protocol peer, not a movement implementation: it records ordinary client
// requests and acknowledges their positions. Assertions below independently
// bound the emitted path, stopping distance and absence of later requests.
class FollowServer : public QObject {
public:
    FollowServer()
    {
        positions[77] = {54,50}; positions[78] = {50,54}; positions[79] = {55,55};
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
                    requests.push_back(header.type);
                    if (header.type == PacketType::C2S_Login) {
                        S2C_LoginResult result{}; result.success = 1; result.accountId = 42;
                        send(PacketType::S2C_LoginResult,result);
                    } else if (header.type == PacketType::C2S_CreateCharacter) {
                        send(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42});
                        send(PacketType::S2C_MapData,S2C_MapData{7,100,100,0});
                        enter(42,{50,50}); stats(42,100);
                        enter(77,positions[77]);
                        if (advertiseSecond) enter(78,positions[78]);
                        enter(79,positions[79]);
                        if (advertisePeerStats) { stats(77,100); stats(78,100); stats(79,100); }
                        send(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{7,0,53,51,1,100,100});
                    } else if (header.type == PacketType::C2S_PartyCapabilities) {
                        version = read<C2S_PartyCapabilities>(body).version;
                        send(PacketType::S2C_PartyReady,S2C_PartyReady{version,7,30000});
                        roster(17,{77,42,78},advertiseVitals);
                    } else if (header.type == PacketType::C2S_MotionCapabilities && advertiseMotion) {
                        motionReady();
                    } else if (header.type == PacketType::C2S_MoveInput) {
                        const auto input = read<C2S_MoveInput>(body);
                        moves.push_back(input); authoritative = {input.x,input.y};
                        send(PacketType::S2C_SelfAck,S2C_SelfAck{input.seq,++tick,input.x,input.y,0});
                    } else if (header.type == PacketType::C2S_ActionV1) {
                        const auto input = read<C2S_ActionV1>(body);
                        send(PacketType::S2C_ActionResult,S2C_ActionResult{input.castSeq,0,++tick,0});
                    } else if (header.type == PacketType::C2S_TimeSync) {
                        lastSync = read<C2S_TimeSync>(body).clientTimeMs;
                        send(PacketType::S2C_TimeSync,S2C_TimeSync{lastSync,++tick,lastSync});
                    } else if (header.type == PacketType::C2S_Heartbeat) {
                        const PacketHeader reply{PacketType::S2C_HeartbeatAck,uint32_t(body.size())};
                        socket->write(QByteArray(reinterpret_cast<const char*>(&reply),sizeof reply)+body);
                    }
                }
            });
        });
    }
    template<class T> void send(PacketType type,const T& value) { socket->write(frame(type,value)); }
    void enter(uint32_t id,QPointF point)
    {
        S2C_PlayerEnter value{}; value.playerId = id; value.level = 1;
        value.x = float(point.x()); value.y = float(point.y());
        const auto label = name(id).toUtf8(); std::memcpy(value.name,label.constData(),size_t(label.size()));
        send(PacketType::S2C_PlayerEnter,value);
    }
    void stats(uint32_t id,int hp) { send(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{id,1,hp,100,40,40,10,5}); }
    void roster(uint32_t party,const QVector<uint32_t>& ids,bool full = true)
    {
        rosterId = party; rosterAliases = ids;
        S2C_PartySnapshot value{}; value.partyId = party; value.memberCount = uint8_t(ids.size());
        value.leaderAlias = ids.isEmpty() ? 0 : ids.front();
        for (qsizetype i = 0; i < ids.size(); ++i) {
            value.members[i].alias = ids[i];
            const auto label = name(ids[i]).toUtf8(); std::memcpy(value.members[i].name,label.constData(),size_t(label.size()));
        }
        send(PacketType::S2C_PartySnapshot,value);
        if (version == 2 && full) fullVitals();
    }
    void fullVitals()
    {
        S2C_PartyMemberVitals value{}; value.partyId = rosterId; value.flags = PartyRules::VitalsFull;
        value.count = uint8_t(rosterAliases.size());
        for (qsizetype i = 0; i < rosterAliases.size(); ++i) value.members[i] = PartyMemberVitals{rosterAliases[i],100,100,0,0,0};
        send(PacketType::S2C_PartyMemberVitals,value);
    }
    void deadVitals(uint32_t id)
    {
        S2C_PartyMemberVitals value{}; value.partyId = rosterId; value.count = 1;
        value.members[0] = PartyMemberVitals{id,0,100,0,0,0};
        send(PacketType::S2C_PartyMemberVitals,value);
    }
    void motionReady() { send(PacketType::S2C_MotionReady,S2C_MotionReady{1,30,++tick,3000}); }
    void world(const QVector<uint32_t>& ids,uint32_t dead = 0)
    {
        const S2C_WorldSnapshot header{++tick,uint16_t(ids.size()),1,0,1};
        QByteArray body(reinterpret_cast<const char*>(&header),sizeof header);
        for (const auto id : ids) {
            const auto point = positions.value(id);
            const MotionEntity entity{id,1,int32_t(std::lround(point.x()*64)),int32_t(std::lround(point.y()*64)),3,uint8_t(id == dead ? 3 : 0)};
            body.append(reinterpret_cast<const char*>(&entity),sizeof entity);
        }
        const PacketHeader packetHeader{PacketType::S2C_WorldSnapshot,uint32_t(body.size())};
        socket->write(QByteArray(reinterpret_cast<const char*>(&packetHeader),sizeof packetHeader)+body);
    }
    bool barrier(GameSession& session)
    {
        const auto marker = ++syncSerial;
        if (!session.wire.send(PacketType::C2S_TimeSync,C2S_TimeSync{marker})) return false;
        QElapsedTimer deadline; deadline.start();
        while (lastSync != marker && deadline.elapsed() < 1500) QTest::qWait(5);
        return lastSync == marker;
    }
    quint16 port() const { return listener.serverPort(); }
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray incoming;
    QVector<PacketType> requests;
    QVector<C2S_MoveInput> moves;
    QMap<uint32_t,QPointF> positions;
    QPointF authoritative{50,50};
    QVector<uint32_t> rosterAliases;
    uint32_t tick = 90,lastSync = 0,syncSerial = 0,rosterId = 0;
    uint16_t version = 0;
    bool listening = false,invalid = false;
    bool advertiseMotion = true,advertisePeerStats = true,advertiseSecond = true,advertiseVitals = true;
};
}

class FollowTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void eligibilityRequiresKnownHealth_data()
    {
        QTest::addColumn<uint16_t>("version");
        QTest::newRow("v1-player-health") << uint16_t(1);
        QTest::newRow("v2-party-health") << uint16_t(2);
    }
    void eligibilityRequiresKnownHealth()
    {
        QFETCH(uint16_t,version);
        FollowServer server; QVERIFY(server.listening);
        server.advertiseMotion = server.advertisePeerStats = server.advertiseVitals = server.advertiseSecond = false;
        GameSession session; QVERIFY(session.login(credentials(server.port(),version)));
        QTRY_VERIFY(session.inGame && session.partyReady && session.players.contains(77));
        QVERIFY(!session.canFollowParty(77)); QVERIFY(!session.followParty(77));
        server.motionReady(); QTRY_VERIFY(session.motionReady);
        QVERIFY(!session.canFollowParty(77)); // Metadata with default HP is not health evidence.
        if (version == 1) server.stats(77,100); else server.fullVitals();
        QTRY_VERIFY(session.canFollowParty(77));
        for (const auto invalid : {uint32_t(0),uint32_t(42),uint32_t(78),uint32_t(79),uint32_t(999)}) {
            QVERIFY(!session.canFollowParty(invalid)); QVERIFY(!session.followParty(invalid));
        }
        QVERIFY(server.barrier(session)); QVERIFY(server.moves.isEmpty());
        QVERIFY(!server.requests.contains(PacketType::C2S_Move)); QVERIFY(!server.invalid);
        QVERIFY(session.followParty(77)); QTRY_VERIFY(!server.moves.isEmpty());
        session.stopFollowing(); QCOMPARE(session.followTarget(),uint32_t(0));
    }
    void ordinaryMovementApproachesStopsAndResumes()
    {
        FollowServer server; GameSession session; QVERIFY(server.listening);
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.canFollowParty(77));
        QVERIFY(session.followParty(77)); QCOMPARE(session.followTarget(),uint32_t(77));
        QTRY_VERIFY_WITH_TIMEOUT(server.moves.size() >= 2,2500);
        QTRY_VERIFY_WITH_TIMEOUT(QLineF(server.authoritative,server.positions[77]).length() <= 1.55,4000);
        QVERIFY(server.barrier(session)); const auto atRest = server.moves.size();
        QTest::qWait(250); QCOMPARE(server.moves.size(),atRest);
        QCOMPARE(session.followTarget(),uint32_t(77));
        const auto gap = QLineF(server.authoritative,server.positions[77]).length();
        QVERIFY(gap >= 1.45 && gap <= 1.55);
        QPointF prior{50,50}; uint32_t sequence = 0;
        for (const auto& move : server.moves) {
            const QPointF next{move.x,move.y};
            QVERIFY(move.seq > sequence); QVERIFY(QLineF(prior,next).length() <= 0.35);
            QVERIFY(next.x() > prior.x() && next.x() < server.positions[77].x());
            QVERIFY(std::abs(next.y()-50) < 0.001); prior = next; sequence = move.seq;
        }
        server.positions[77] = {56,50}; server.world({77,78,79});
        QTRY_VERIFY_WITH_TIMEOUT(server.moves.size() > atRest,2500);
        session.stopFollowing(); QVERIFY(server.barrier(session));
        const auto stopped = server.moves.size(); QTest::qWait(250); QCOMPARE(server.moves.size(),stopped);
        QVERIFY(!server.requests.contains(PacketType::C2S_Move)); QVERIFY(!server.invalid);
    }
    void independentSelections()
    {
        FollowServer first,second; first.positions[77] = {58,50}; second.positions[78] = {50,58};
        GameSession a,b; QVERIFY(first.listening && second.listening);
        QVERIFY(a.login(credentials(first.port()))); QVERIFY(b.login(credentials(second.port())));
        QTRY_VERIFY(a.canFollowParty(77) && b.canFollowParty(78));
        QVERIFY(a.followParty(77)); QVERIFY(b.followParty(78));
        QTRY_VERIFY(!first.moves.isEmpty() && !second.moves.isEmpty());
        QCOMPARE(a.followTarget(),uint32_t(77)); QCOMPARE(b.followTarget(),uint32_t(78));
        QVERIFY(first.authoritative.x() > 50 && std::abs(first.authoritative.y()-50) < 0.001);
        QVERIFY(second.authoritative.y() > 50 && std::abs(second.authoritative.x()-50) < 0.001);
        a.stopFollowing(); QVERIFY(first.barrier(a)); const auto aStopped = first.moves.size(),bMoving = second.moves.size();
        QTRY_VERIFY_WITH_TIMEOUT(second.moves.size() > bMoving,1500);
        QCOMPARE(first.moves.size(),aStopped); QCOMPARE(b.followTarget(),uint32_t(78));
        b.stopFollowing(); QVERIFY(!first.invalid && !second.invalid);
    }
    void snapshotVitalsGapKeepsAnExistingFollow()
    {
        FollowServer server; server.advertisePeerStats = false;
        GameSession session; QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.canFollowParty(77));
        QVERIFY(session.followParty(77)); QTRY_VERIFY(!server.moves.isEmpty());
        server.roster(17,{77,42,78},false); QTRY_VERIFY(!session.partyVitalsReady);
        QTest::qWait(150); QCOMPARE(session.followTarget(),uint32_t(77));
        server.fullVitals(); QTRY_VERIFY(session.partyVitalsReady);
        QCOMPARE(session.followTarget(),uint32_t(77));
        server.deadVitals(77); QTRY_COMPARE(session.followTarget(),uint32_t(0));
    }
    void cancellation_data()
    {
        QTest::addColumn<int>("scenario");
        const char* names[] = {"manual-move","attack","skill","target-leaves-party","party-changes",
            "target-leaves-aoi","keyframe-removes-target","self-dead","target-dead","party-target-dead",
            "target-motion-dead","map-changes","logout","disconnect","refused-handoff-cancels",
            "invalid-manual-move","invalid-attack","invalid-skill","party-self-dead"};
        for (int i = 0; i < 19; ++i) QTest::newRow(names[i]) << i;
    }
    void cancellation()
    {
        QFETCH(int,scenario);
        FollowServer server; GameSession session; QVERIFY(server.listening);
        QVERIFY(session.login(credentials(server.port()))); QTRY_VERIFY(session.canFollowParty(77));
        QVERIFY(session.followParty(77)); QTRY_VERIFY(!server.moves.isEmpty());
        switch (scenario) {
        case 0: session.move(session.movementOrigin()+QPointF(0,0.1),1); break;
        case 1: session.attack(7); break;
        case 2: session.skill(0,7,{53,51}); break;
        case 3: server.roster(17,{78,42}); break;
        case 4: server.roster(18,{77,42,78}); break;
        case 5: server.send(PacketType::S2C_PlayerLeave,S2C_PlayerLeave{77}); break;
        case 6: server.world({78,79}); break;
        case 7: server.stats(42,0); break;
        case 8: server.stats(77,0); break;
        case 9: server.deadVitals(77); break;
        case 10: server.world({77,78,79},77); break;
        case 11: server.send(PacketType::S2C_MapData,S2C_MapData{8,100,100,0}); break;
        case 12: session.logout(); break;
        case 13: server.socket->abort(); break;
        case 14: {
            // A plain profile cannot accept a secure handoff. This checks its
            // fail-closed cleanup, not a successful TLS portal transfer.
            S2C_MapTransfer transfer{}; transfer.version = 1; transfer.transferId[0] = 1;
            transfer.world = 1; transfer.map = 8; transfer.region = 1; transfer.ticket[0] = 1; transfer.remainingMs = 3000;
            server.send(PacketType::S2C_MapTransfer,transfer); break;
        }
        case 15: session.move(session.movementOrigin(),9); break;
        case 16: session.attack(0); break;
        case 17: session.skill(4,7,{53,51}); break;
        case 18: server.deadVitals(42); break;
        default: QFAIL("Unknown cancellation scenario");
        }
        QTRY_COMPARE_WITH_TIMEOUT(session.followTarget(),uint32_t(0),2000);
        QVERIFY(!session.followStatus().isEmpty());
        if (session.wire.isConnected()) QVERIFY(server.barrier(session));
        else QTest::qWait(30);
        const auto stopped = server.moves.size(); QTest::qWait(250); QCOMPARE(server.moves.size(),stopped);
        QVERIFY(!server.requests.contains(PacketType::C2S_Move)); QVERIFY(!server.invalid);
    }
    void memberCanUseFollowControls()
    {
        FollowServer server; GameWindow window; QVERIFY(server.listening);
        window.setLoginRequest(credentials(server.port())); window.show(); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.canFollowParty(78));
        QVERIFY(session.party.leader != session.sessionId);
        auto* members = window.findChild<QTableWidget*>(QStringLiteral("partyMembers"));
        auto* follow = window.findChild<QPushButton*>(QStringLiteral("partyFollow"));
        auto* stop = window.findChild<QPushButton*>(QStringLiteral("partyFollowStop"));
        auto* status = window.findChild<QLabel*>(QStringLiteral("partyFollowStatus"));
        auto* tabs = window.findChild<QTabWidget*>(QStringLiteral("gameTabs"));
        auto* page = window.findChild<QWidget*>(QStringLiteral("partyPage"));
        QVERIFY(members && follow && stop && status && tabs && page);
        tabs->setCurrentWidget(page); QTRY_VERIFY(page->isVisible());
        int targetRow = -1,selfRow = -1;
        for (int i = 0; i < members->rowCount(); ++i) {
            const auto alias = members->item(i,0)->data(Qt::UserRole).toUInt();
            if (alias == 78) targetRow = i;
            if (alias == session.sessionId) selfRow = i;
        }
        QVERIFY(targetRow >= 0 && selfRow >= 0); members->setCurrentCell(targetRow,0);
        QTRY_VERIFY(follow->isEnabled()); follow->click(); QTRY_COMPARE(session.followTarget(),uint32_t(78));
        QVERIFY(stop->isEnabled()); QVERIFY(!status->text().isEmpty());
        const auto screenshot = qEnvironmentVariable("MMO_QT_FOLLOW_SCREENSHOT");
        if (!screenshot.isEmpty()) {
            QVERIFY(QDir().mkpath(QFileInfo(screenshot).absolutePath()));
            QTest::qWait(60); QVERIFY(window.grab().save(screenshot));
        }
        members->setCurrentCell(selfRow,0); QTRY_VERIFY(!follow->isEnabled());
        QCOMPARE(session.followTarget(),uint32_t(78));
        stop->click(); QTRY_COMPARE(session.followTarget(),uint32_t(0)); QTRY_VERIFY(!stop->isEnabled());
        QVERIFY(!server.invalid);
    }
};

QTEST_MAIN(FollowTests)
#include "qt_follow_tests.moc"
