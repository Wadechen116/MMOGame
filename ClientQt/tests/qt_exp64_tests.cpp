#include "GameWindow.h"
#include "ReleaseHelloFixture.h"
#include "AppFonts.h"
#include "UiLocalization.h"
#include <GameplayV2Wire.h>
#include <QDataStream>
#include <QProgressBar>
#include <QTableWidget>
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <cstring>

using namespace mmo::qtclient;
namespace {
QByteArray Frame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<class T> QByteArray Native(PacketType type,const T& value)
{ return Frame(type,QByteArray(reinterpret_cast<const char*>(&value),sizeof value)); }
// Independent Qt little-endian writer: these packet-driven tests do not use
// the product's encoder to manufacture data for its decoder.
QByteArray Exp(quint64 current,quint64 required,quint32 level = 900)
{
    QByteArray body; QDataStream stream(&body,QIODevice::WriteOnly); stream.setByteOrder(QDataStream::LittleEndian);
    stream << current << required << level; return body;
}
QByteArray Death(quint32 id,quint64 reward)
{
    QByteArray body; QDataStream stream(&body,QIODevice::WriteOnly); stream.setByteOrder(QDataStream::LittleEndian);
    stream << id << quint32(42) << reward << quint32(123); return body;
}
QByteArray Rank(quint64 exp,const QByteArray& name = QByteArray("WideHero"))
{
    QByteArray body; QDataStream stream(&body,QIODevice::WriteOnly); stream.setByteOrder(QDataStream::LittleEndian);
    QByteArray field(32,'\0'); std::memcpy(field.data(),name.constData(),size_t(qMin(name.size(),qsizetype(31))));
    stream << quint32(42); stream.writeRawData(field.constData(),32);
    stream << quint16(900) << exp; field.fill('\0'); stream.writeRawData(field.constData(),32); return body;
}
class Server : public QObject {
public:
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray input;
    QList<PacketType> requests;
    bool autoHello = true,autoEnter = true,invalid = false;
    Server()
    {
        listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            auto* s = listener.nextPendingConnection(); socket = s; input.clear();
            connect(s,&QTcpSocket::disconnected,s,&QObject::deleteLater);
            connect(s,&QTcpSocket::readyRead,this,[this,s] {
                if (socket != s) return;
                input += s->readAll();
                while (input.size() >= qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{};
                    const auto status = PacketValidation::InspectClientPacket(input.constData(),size_t(input.size()),h);
                    if (status == PacketValidation::FrameStatus::Incomplete) return;
                    if (status == PacketValidation::FrameStatus::Invalid) { invalid = true; s->abort(); return; }
                    const auto body = input.mid(sizeof h,h.size); input.remove(0,qsizetype(sizeof h)+h.size);
                    requests.append(h.type);
                    if (h.type == PacketType::C2S_ClientHello) {
                        if (autoHello) test::ReplyReleaseHello(s,h.type,body);
                    } else if (h.type == PacketType::C2S_Login && autoEnter) {
                        S2C_LoginResult result{}; result.success = 1; result.accountId = 42;
                        s->write(Native(PacketType::S2C_LoginResult,result));
                    } else if (h.type == PacketType::C2S_CreateCharacter) {
                        S2C_PlayerEnter player{}; player.playerId = 42; player.level = 1; player.x = player.y = 50;
                        std::memcpy(player.name,"WideHero",8);
                        // A coalesced world entry, before the wide test packets.
                        s->write(Native(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42})+
                            Native(PacketType::S2C_MapData,S2C_MapData{1,100,100,0})+
                            Native(PacketType::S2C_PlayerEnter,player)+
                            Native(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,1,100,100,40,40,10,5})+
                            Native(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{7,0,53,50,1,100,100}));
                    }
                }
            });
        });
    }
    LoginRequest Login() const
    {
        LoginRequest r; r.port = listener.serverPort(); r.username = QStringLiteral("wide_account");
        r.password = QStringLiteral("test-pass"); r.character = QStringLiteral("WideHero"); return r;
    }
    void Send(PacketType type,const QByteArray& body) { socket->write(Frame(type,body)); }
    QByteArray Hello() const
    {
        ClientReleaseRules::ResultBytes bytes{};
        ClientReleaseRules::EncodeResult({0,1,2},bytes);
        return Frame(PacketType::S2C_HelloResult,QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size())));
    }
};
}
class Exp64Tests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { configureOffscreenFonts(); }
    void wideHud_data()
    {
        QTest::addColumn<bool>("chinese"); QTest::newRow("english") << false; QTest::newRow("zh-TW") << true;
    }
    void wideHud()
    {
        QFETCH(bool,chinese); UiTranslator translator;
        if (chinese) QVERIFY(qApp->installTranslator(&translator));
        Server server; QVERIFY(server.listener.isListening()); GameWindow window;
        window.setLoginRequest(server.Login()); window.show(); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.inGame && session.monsters.contains(7));
        auto* gauge = window.findChild<QProgressBar*>(QStringLiteral("experience")); QVERIFY(gauge);
        struct Value { uint64_t current,required; int fill; };
        const uint64_t cap = GameplayV2Wire::MaxExp;
        for (const auto v : {Value{UINT64_C(4294967296),UINT64_C(8589934592),5000},
                Value{UINT64_C(9007199254740993),UINT64_C(18014398509481986),5000},
                Value{cap,cap,10000},Value{cap-1,cap,9999},Value{cap,1,10000},Value{cap,0,0},Value{0,cap,0}}) {
            const auto packet = Frame(PacketType::S2C_ExpUpdate64,Exp(v.current,v.required,1000));
            server.socket->write(packet.left(9)); QTest::qWait(5); server.socket->write(packet.mid(9));
            QTRY_COMPARE(session.exp,v.current); QTRY_COMPARE(session.requiredExp,v.required);
            const QString prefix = chinese ? QStringLiteral("經驗 ") : QStringLiteral("EXP ");
            QTRY_COMPARE(gauge->text(),prefix+QString::number(qulonglong(v.current))+QStringLiteral(" / ")+QString::number(qulonglong(v.required)));
            QCOMPARE(gauge->value(),v.fill); QCOMPARE(gauge->minimum(),0); QCOMPARE(gauge->maximum(),10000);
            QCOMPARE(session.local.level,uint16_t(1000));
        }
        QVERIFY(!server.invalid); session.logout();
    }
    void rankingsAndReward()
    {
        Server server; GameWindow window; window.setLoginRequest(server.Login()); window.show(); window.startLogin();
        auto& session = window.session(); QTRY_VERIFY(session.inGame && session.monsters.contains(7));
        server.Send(PacketType::S2C_ExpUpdate64,Exp(123,456)); QTRY_COMPARE(session.exp,uint64_t(123));
        const auto name = QStringLiteral("測試玩家").toUtf8();
        server.socket->write(Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{2})+
            Frame(PacketType::S2C_LeaderboardEntry64,Rank(UINT64_C(9007199254740993),name))+
            Frame(PacketType::S2C_LeaderboardEntry64,Rank(GameplayV2Wire::MaxExp)));
        QTRY_COMPARE(session.rankings.size(),2);
        QCOMPARE(session.rankings[0].name,QStringLiteral("測試玩家"));
        QCOMPARE(session.rankings[0].exp,UINT64_C(9007199254740993)); QCOMPARE(session.rankings[1].exp,GameplayV2Wire::MaxExp);
        auto* table = window.findChild<QTableWidget*>(QStringLiteral("rankings")); QVERIFY(table);
        QCOMPARE(table->columnCount(),4); QCOMPARE(table->item(0,3)->text(),QStringLiteral("9007199254740993"));
        QCOMPARE(table->item(1,3)->text(),QStringLiteral("9223372036854775807"));
        const auto hp = session.local.hp;
        server.Send(PacketType::S2C_MonsterDie64,Death(7,UINT64_C(9007199254740993)));
        QTRY_VERIFY(!session.monsters.contains(7));
        QVERIFY(session.history.join('\n').contains(QStringLiteral("+9007199254740993 EXP, +123 gold")));
        QCOMPARE(session.exp,uint64_t(123)); QCOMPARE(session.local.hp,hp); // presentation never applies authority twice
        session.logout();
    }
    void existingMetadataKeepsLevel1000()
    {
        Server server; GameSession session; int errors = 0;
        session.error = [&](const QString&) { ++errors; };
        QVERIFY(session.login(server.Login())); QTRY_VERIFY(session.inGame);
        // Step E retains these payloads: their u16 levels can represent1000.
        // Check each handler before the wide update can overwrite its result.
        S2C_PlayerEnter player{}; player.playerId = 42; player.level = 1000; player.x = player.y = 50;
        std::memcpy(player.name,"WideHero",8);
        server.socket->write(Native(PacketType::S2C_PlayerEnter,player));
        QTRY_COMPARE(session.local.level,uint16_t(1000));
        player.playerId = 43; std::memset(player.name,0,sizeof player.name); std::memcpy(player.name,"Observer",8);
        server.socket->write(Native(PacketType::S2C_PlayerEnter,player));
        QTRY_VERIFY(session.players.contains(43)); QCOMPARE(session.players[43].level,uint16_t(1000));
        server.socket->write(Native(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{42,999,99000,100000,30000,40000,123456,654321}));
        QTRY_COMPARE(session.local.level,uint16_t(999)); QCOMPARE(session.local.hp,99000);
        QCOMPARE(session.local.maxHp,100000); QCOMPARE(session.local.attack,123456);
        server.socket->write(Native(PacketType::S2C_LevelUp,S2C_LevelUp{42,1000,100500,40500,123500,654500}));
        QTRY_COMPARE(session.local.level,uint16_t(1000)); QCOMPARE(session.local.maxHp,100500);
        QCOMPARE(session.local.maxMp,40500); QCOMPARE(session.local.attack,123500); QCOMPARE(session.local.defense,654500);
        server.Send(PacketType::S2C_ExpUpdate64,Exp(UINT64_C(9007199254740993),GameplayV2Wire::MaxExp,1000));
        QTRY_COMPARE(session.exp,UINT64_C(9007199254740993)); QCOMPARE(session.local.level,uint16_t(1000));
        QVERIFY(session.wire.isConnected()); QCOMPARE(errors,0); session.logout();
    }
    void emptyRankingBatchResetsCount()
    {
        Server server; GameSession session; QVERIFY(session.login(server.Login())); QTRY_VERIFY(session.inGame);
        server.socket->write(Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{1})+
            Frame(PacketType::S2C_LeaderboardEntry64,Rank(GameplayV2Wire::MaxExp)));
        QTRY_COMPARE(session.rankings.size(),1); QCOMPARE(session.rankings[0].exp,GameplayV2Wire::MaxExp);
        // A valid zero-count batch clears the old rows and completes immediately.
        // The following EXP packet is a stream barrier for both messages.
        server.socket->write(Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{0})+
            Frame(PacketType::S2C_ExpUpdate64,Exp(321,654)));
        QTRY_COMPARE(session.exp,uint64_t(321)); QVERIFY(session.rankings.isEmpty());
        session.requestRankings(); QTRY_COMPARE(server.requests.count(PacketType::C2S_Leaderboard),1);
        server.socket->write(Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{2})+
            Frame(PacketType::S2C_LeaderboardEntry64,Rank(UINT64_C(4294967296),"First")));
        QTRY_COMPARE(session.rankings.size(),1); QCOMPARE(session.rankings[0].name,QStringLiteral("First"));
        server.Send(PacketType::S2C_LeaderboardEntry64,Rank(UINT64_C(9007199254740993),"Second"));
        QTRY_COMPARE(session.rankings.size(),2); QCOMPARE(session.rankings[1].name,QStringLiteral("Second"));
        QCOMPARE(session.rankings[0].exp,UINT64_C(4294967296));
        QCOMPARE(session.rankings[1].exp,UINT64_C(9007199254740993));
        QVERIFY(session.wire.isConnected()); session.logout();
    }
    void reconnectDropsIncompleteRankingBatch()
    {
        Server server; GameSession session; int errors = 0;
        session.error = [&](const QString&) { ++errors; };
        QVERIFY(session.login(server.Login())); QTRY_VERIFY(session.inGame);
        server.socket->write(Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{2})+
            Frame(PacketType::S2C_LeaderboardEntry64,Rank(GameplayV2Wire::MaxExp,"OldRow")));
        QTRY_COMPARE(session.rankings.size(),1);
        server.socket->abort(); QTRY_VERIFY(!session.wire.isConnected());
        QVERIFY(session.login(server.Login())); QTRY_VERIFY(session.inGame);
        QTRY_COMPARE(server.requests.count(PacketType::C2S_ClientHello),2);
        QVERIFY(session.rankings.isEmpty());
        const int errorsBefore = errors;
        // The old connection still owed one row. Its count must not authorize
        // an entry on this connection without a fresh header.
        server.Send(PacketType::S2C_LeaderboardEntry64,Rank(77,"NewWithoutHeader"));
        QTRY_VERIFY(!session.wire.isConnected()); QVERIFY(errors > errorsBefore);
        QVERIFY(session.rankings.isEmpty());
    }
    void malformed_data()
    {
        QTest::addColumn<int>("kind");
        const char* names[] = {"short","trailing","xp-domain","level-zero","zero-monster","reward-domain",
            "unsolicited-ranking","unterminated-name","invalid-utf8","legacy-then-wide","wide-then-legacy","reserved-spawn",
            "dirty-name-padding","dirty-guild-padding"};
        for (int n = 0; n < 14; ++n) QTest::newRow(names[n]) << n;
    }
    void malformed()
    {
        QFETCH(int,kind); Server server; GameSession session; int errors = 0;
        session.error = [&](const QString&) { ++errors; };
        QVERIFY(session.login(server.Login())); QTRY_VERIFY(session.inGame && session.monsters.contains(7));
        server.Send(PacketType::S2C_ExpUpdate64,Exp(123,456)); QTRY_COMPARE(session.exp,uint64_t(123));
        QByteArray bytes;
        if (kind == 0) bytes = Frame(PacketType::S2C_ExpUpdate64,Exp(999,1000).left(19));
        if (kind == 1) bytes = Frame(PacketType::S2C_ExpUpdate64,Exp(999,1000)+QByteArray(1,'x'));
        if (kind == 2) bytes = Frame(PacketType::S2C_ExpUpdate64,Exp(GameplayV2Wire::MaxExp+1,1000));
        if (kind == 3) bytes = Frame(PacketType::S2C_ExpUpdate64,Exp(999,1000,0));
        if (kind == 4) bytes = Frame(PacketType::S2C_MonsterDie64,Death(0,100));
        if (kind == 5) bytes = Frame(PacketType::S2C_MonsterDie64,Death(7,GameplayV2Wire::MaxExp+1));
        if (kind == 6) bytes = Frame(PacketType::S2C_LeaderboardEntry64,Rank(100));
        if (kind == 7 || kind == 8) {
            auto body = Rank(100);
            if (kind == 7) body.replace(4,32,QByteArray(32,'X')); else body[4] = char(255);
            bytes = Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{1})+Frame(PacketType::S2C_LeaderboardEntry64,body);
        }
        if (kind == 9 || kind == 10) {
            LeaderboardEntry legacy{}; legacy.playerId = 42; legacy.level = 1; std::memcpy(legacy.name,"Legacy",6);
            const auto old = Native(PacketType::S2C_LeaderboardData,legacy), wide = Frame(PacketType::S2C_LeaderboardEntry64,Rank(100));
            bytes = Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{2})+(kind == 9 ? old+wide : wide+old);
        }
        if (kind == 11) bytes = Frame(PacketType::S2C_MonsterSpawnV2,QByteArray(24,'\0'));
        if (kind == 12 || kind == 13) {
            auto body = Rank(100); body[kind == 12 ? 35 : 77] = 'X';
            bytes = Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{1})+Frame(PacketType::S2C_LeaderboardEntry64,body);
        }
        server.socket->write(bytes);
        QTRY_VERIFY(!session.wire.isConnected()); QTRY_VERIFY(errors > 0); QCOMPARE(session.exp,uint64_t(123));
    }
    void beforeAdmission_data()
    {
        QTest::addColumn<int>("phase"); QTest::newRow("before-hello") << 0;
        QTest::newRow("accepted-not-entered") << 1; QTest::newRow("coalesced-hello-early-xp") << 2;
    }
    void beforeAdmission()
    {
        QFETCH(int,phase); Server server; server.autoHello = phase == 1; server.autoEnter = false;
        GameSession session; QVERIFY(session.login(server.Login())); QTRY_VERIFY(server.socket && !server.requests.isEmpty());
        if (phase == 1) QTRY_COMPARE(server.requests.count(PacketType::C2S_Login),1);
        const auto xp = Frame(PacketType::S2C_ExpUpdate64,Exp(999,1000));
        server.socket->write((phase == 2 ? server.Hello() : QByteArray())+xp);
        QTRY_VERIFY(!session.wire.isConnected()); QVERIFY(!session.inGame); QCOMPARE(session.exp,uint64_t(0));
    }
    void reconnectAndDuplicateHello()
    {
        Server server; GameSession session; QVERIFY(session.login(server.Login())); QTRY_VERIFY(session.inGame);
        server.Send(PacketType::S2C_ExpUpdate64,Exp(UINT64_C(9007199254740993),GameplayV2Wire::MaxExp));
        QTRY_COMPARE(session.exp,UINT64_C(9007199254740993));
        server.socket->write(server.Hello()+Frame(PacketType::S2C_ExpUpdate64,Exp(999,1000)));
        QTRY_VERIFY(!session.wire.isConnected()); QCOMPARE(session.exp,UINT64_C(9007199254740993));
        server.autoHello = false;
        QVERIFY(session.login(server.Login())); QCOMPARE(session.exp,uint64_t(0));
        QTRY_COMPARE(server.requests.count(PacketType::C2S_ClientHello),2);
        server.Send(PacketType::S2C_ExpUpdate64,Exp(999,1000));
        QTRY_VERIFY(!session.wire.isConnected()); QCOMPARE(session.exp,uint64_t(0));
        QCOMPARE(server.requests.count(PacketType::C2S_Login),1);
    }
};
QTEST_MAIN(Exp64Tests)
#include "qt_exp64_tests.moc"
