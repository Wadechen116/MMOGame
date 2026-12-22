#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "UiLocalization.h"
#include "AppFonts.h"
#include <QStatusBar>
#include <QApplication>
#include <QThread>
#include <QTcpServer>
#include <QPointer>
#include <QtTest>
using namespace mmo::qtclient;
namespace {
QByteArray frame(PacketType type,const QByteArray& body) {
 PacketHeader h{type,uint32_t(body.size())};return QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+body;
}
template<class T> QByteArray frame(PacketType t,const T& v){return frame(t,QByteArray(reinterpret_cast<const char*>(&v),sizeof v));}
class Fake : public QObject {
public:
 QTcpServer server;QPointer<QTcpSocket> socket;QByteArray input;int requests=0;bool autoEntry=true;
 Fake(){server.listen(QHostAddress::LocalHost,0);connect(&server,&QTcpServer::newConnection,this,[this]{
  socket=server.nextPendingConnection();input.clear();
  const QPointer<QTcpSocket> accepted=socket;
  connect(socket,&QTcpSocket::readyRead,this,[this,accepted]{if(!accepted || accepted!=socket)return;input+=accepted->readAll();
   while(input.size()>=int(sizeof(PacketHeader))){PacketHeader h{};std::memcpy(&h,input.data(),sizeof h);
    if(h.size>4096){socket->abort();return;}if(input.size()<int(sizeof h+h.size))return;
    auto body=input.mid(sizeof h,h.size);input.remove(0,int(sizeof h+h.size));
    if(test::ReplyReleaseHello(socket,h.type,body))continue;
    if(h.type==PacketType::C2S_Login){S2C_LoginResult r{};r.success=1;r.accountId=42;socket->write(frame(PacketType::S2C_LoginResult,r));}
    else if(h.type==PacketType::C2S_CreateCharacter && autoEntry){socket->write(frame(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{42}));}
    else if(h.type==PacketType::C2S_PartyRewardCapabilities){if(body==QByteArray::fromHex("0100"))++requests;}
   }
  });
 });}
 LoginRequest login(bool opt=true){LoginRequest r;r.port=server.serverPort();r.username="account";r.password="secret123";r.character="Hero";r.partyRewardFeedback=opt;return r;}
 void ready(QByteArray body=QByteArray::fromHex("01001100")){socket->write(frame(PacketType::S2C_PartyRewardReady,body));socket->flush();}
 void hint(uint64_t seq=1,uint64_t id=7,uint64_t xp=uint64_t(INT64_MAX),uint32_t gold=UINT32_MAX){
  PartyRewardFeedbackWire::Bytes bytes;PartyRewardFeedbackWire::Context c{2,17,1,true,true,true};
  PartyRewardFeedbackWire::Receipt r{3,1,id,seq,xp,gold};
  const bool encoded=PartyRewardFeedbackWire::Encode(c,r,bytes);
  if(!encoded)qFatal("invalid reward fixture receipt");
  socket->write(frame(PacketType::S2C_PartyRewardHint,QByteArray(reinterpret_cast<const char*>(bytes.data()),bytes.size())));socket->flush();
 }
};
}
class FeedbackTests : public QObject {
 Q_OBJECT
private slots:
 void initTestCase(){configureOffscreenFonts();}
 void defaultOff(){Fake f;GameSession s;int hints=0;s.rewardAdded=[&](const QString&){++hints;};QVERIFY(s.login(f.login(false)));QTRY_VERIFY(s.inGame);QTest::qWait(30);QCOMPARE(f.requests,0);f.ready();f.hint();QTest::qWait(50);QVERIFY(!s.partyRewardFeedbackReady());QCOMPARE(hints,0);s.logout();}
 void precisePrivateToastDoesNotChangeStats(){Fake f;GameWindow w;auto& s=w.session();w.setLoginRequest(f.login());w.startLogin();QTRY_VERIFY(s.inGame);QTRY_COMPARE(f.requests,1);f.ready();QTRY_VERIFY(s.partyRewardFeedbackReady());
  s.exp=123;s.requiredExp=456;s.local.level=7;s.local.hp=0;const auto history=s.history;
  f.hint();QTRY_VERIFY(w.statusBar()->currentMessage().contains("9223372036854775807"));QVERIFY(w.statusBar()->currentMessage().contains("4294967295"));
  QCOMPARE(s.exp,uint64_t(123));QCOMPARE(s.requiredExp,uint64_t(456));QCOMPARE(s.local.level,uint16_t(7));QCOMPARE(s.local.hp,0);QCOMPARE(s.history,history);
  int hints=0;s.rewardAdded=[&](const QString&){++hints;};f.hint();QTest::qWait(30);QCOMPARE(hints,0);
  f.hint(2,8,0,0);QTest::qWait(30);QCOMPARE(hints,0);f.hint(3,9,4,0);QTRY_COMPARE(hints,1);f.hint(2,8,0,0);QTest::qWait(30);QCOMPARE(hints,1);s.logout();}
 void missingAndConflictingReady(){Fake f;GameSession s;int hints=0;s.rewardAdded=[&](const QString&){++hints;};QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,1);f.hint();QTest::qWait(30);QCOMPARE(hints,0);
  f.ready();QTRY_VERIFY(s.partyRewardFeedbackReady());f.ready();QTest::qWait(30);QVERIFY(s.partyRewardFeedbackReady());f.ready(QByteArray::fromHex("00000000"));QTRY_VERIFY(!s.partyRewardFeedbackReady());f.ready();f.hint();QTest::qWait(30);QVERIFY(!s.partyRewardFeedbackReady());QCOMPARE(hints,0);s.logout();}
 void invalidReadyAndReconnect(){Fake f;GameSession s;int hints=0;s.rewardAdded=[&](const QString&){++hints;};QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,1);f.ready(QByteArray::fromHex("01001000"));QTest::qWait(30);QVERIFY(!s.partyRewardFeedbackReady());f.hint();QTest::qWait(30);QCOMPARE(hints,0);s.logout();
  QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,2);QVERIFY(!s.partyRewardFeedbackReady());f.hint();QTest::qWait(30);QCOMPARE(hints,0);f.ready();QTRY_VERIFY(s.partyRewardFeedbackReady());f.hint();QTRY_COMPARE(hints,1);s.logout();QVERIFY(!s.partyRewardFeedbackReady());}
 void preEntryReady(){Fake f;f.autoEntry=false;GameSession s;QVERIFY(s.login(f.login()));QTRY_VERIFY(f.socket && s.busy);QTest::qWait(30);f.ready();f.hint();QTest::qWait(30);QVERIFY(!s.inGame);QVERIFY(!s.partyRewardFeedbackReady());QCOMPARE(f.requests,0);s.logout();}
 void blockedEventLoopRejectsLateReady(){Fake f;GameSession s;QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,1);QVERIFY(s.inGame && s.wire.isConnected());
  QThread::msleep(3100); // No event dispatch: the QTimer timeout cannot be the oracle.
  s.wire.packet(PacketType::S2C_PartyRewardReady,QByteArray::fromHex("01001100"));
  QVERIFY(!s.partyRewardFeedbackReady());QCOMPARE(s.exp,uint64_t(0));s.logout();}
 void acceptedReadySurvivesOldDeadline(){Fake f;GameSession s;QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,1);f.ready();QTRY_VERIFY(s.partyRewardFeedbackReady());
  QThread::msleep(3100);
  s.wire.packet(PacketType::S2C_PartyRewardReady,QByteArray::fromHex("01001100"));
  QVERIFY(s.partyRewardFeedbackReady());QTest::qWait(30);QVERIFY(s.partyRewardFeedbackReady());s.logout();}
 void timeout(){Fake f;GameSession s;QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,1);QTest::qWait(3200);f.ready();QTest::qWait(30);QVERIFY(!s.partyRewardFeedbackReady());s.logout();}
 void malformedReadyLength(){Fake f;GameSession s;QVERIFY(s.login(f.login()));QTRY_COMPARE(f.requests,1);f.ready(QByteArray::fromHex("010011"));QTRY_VERIFY(!s.wire.isConnected());QVERIFY(!s.partyRewardFeedbackReady());}
};
int main(int argc,char**argv){QApplication app(argc,argv);FeedbackTests t;return QTest::qExec(&t,argc,argv);}
#include "qt_party_reward_feedback_tests.moc"
