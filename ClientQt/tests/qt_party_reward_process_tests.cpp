#include "GameSession.h"
#include "PartyRewardFeedbackWire.h"
#include "GameplayV2Wire.h"
#include <QtTest>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QElapsedTimer>
#include <QTimer>
#include <cmath>
#include <functional>
using namespace mmo::qtclient;
namespace {
bool waitFor(const std::function<bool()>& test,int ms) {
    QElapsedTimer timer;timer.start();while(!test() && timer.elapsed()<ms)QTest::qWait(25);return test();
}
struct Observation { QVector<PartyRewardFeedbackWire::Receipt> hints;int updates=0,deaths=0,toasts=0;bool bad=false; };
void observe(GameSession& session,Observation& observed,uint32_t& target) {
    const auto original=session.wire.packet;
    session.wire.packet=[original,&observed,&target](PacketType type,const QByteArray& body) {
        original(type,body);
        if(uint16_t(type)==1054) {
            PartyRewardFeedbackWire::Context context{2,17,1,true,true,true};PartyRewardFeedbackWire::Receipt r;
            if(!PartyRewardFeedbackWire::Decode(context,body.constData(),size_t(body.size()),r))observed.bad=true;
            else observed.hints.push_back(r);
        } else if(uint16_t(type)==1050 && target)++observed.updates;
        else if(uint16_t(type)==1051 && target) {
            GameplayV2Wire::MonsterDeath d;
            if(!GameplayV2Wire::DecodeDeath(2,body.constData(),size_t(body.size()),d))observed.bad=true;
            else if(d.monsterId==target)++observed.deaths;
        }
    };
    session.rewardAdded=[&observed](const QString& text){if(!text.isEmpty())++observed.toasts;};
}
void approach(GameSession& s,QPointF point,qreal seconds) {
    const auto origin=s.movementOrigin(),delta=point-origin;const double length=std::hypot(delta.x(),delta.y());
    if(length<=1.35)return;
    const auto next=origin+delta*(std::min(double(PLAYER_MOVE_SPEED)*seconds,length-1.25)/length);
    const uint8_t direction=std::abs(delta.x())>std::abs(delta.y())?(delta.x()<0?2:3):(delta.y()<0?0:1);
    s.move(next,direction);
}
QJsonObject result(const LoginRequest& request,const GameSession& s,const Observation& observed,uint64_t before,uint16_t beforeLevel) {
    const auto& r=observed.hints.front();
    return {{"username",request.username},{"character",request.character},{"beforeExp",QString::number(before)},{"beforeLevel",int(beforeLevel)},
        {"afterExp",QString::number(s.exp)},{"level",int(s.local.level)},{"hintExp",QString::number(r.experience)},
        {"hintGold",QString::number(r.gold)},{"hintFlags",int(r.flags)},{"requestHi",QString::number(r.requestHi)},{"requestLo",QString::number(r.requestLo)},
        {"seq",QString::number(r.sequence)},{"expUpdates",observed.updates},{"deathPackets",observed.deaths},{"toasts",observed.toasts}};
}
}
// Only an external owned fixture launches the normal server. This client has no
// database API, fake server, fabricated packet or receipt injection path.
class PartyRewardProcessTests:public QObject {
    Q_OBJECT
private slots:
    void realPartyKill() {
        bool valid=false;const auto port=qEnvironmentVariable("MMO_QT_REWARD_PORT").toUInt(&valid);
        const auto suffix=qEnvironmentVariable("MMO_QT_REWARD_SUFFIX"),password=qEnvironmentVariable("MMO_QT_REWARD_PASSWORD");
        const auto outputPath=qEnvironmentVariable("MMO_QT_REWARD_RESULT_JSON");
        QVERIFY2(valid && port>0 && port<=65535 && port!=19001,"Explicit owned server port required");
        QVERIFY(!suffix.isEmpty() && suffix.size()<=10 && !password.isEmpty() && password.toUtf8().size()<32);
        QVERIFY(!outputPath.isEmpty() && !QFile::exists(outputPath));
        LoginRequest requests[2];for(int i=0;i<2;++i) {
            auto& r=requests[i];r.host=QStringLiteral("127.0.0.1");r.port=quint16(port);
            r.username=QStringLiteral("qr%1_").arg(i)+suffix;r.password=password;r.character=QStringLiteral("Rw%1_").arg(i)+suffix;
            r.email=QStringLiteral("fixture@example.invalid");r.createAccount=true;r.partyVersion=2;r.partyRewardFeedback=true;
        }
        GameSession a,b;Observation oa,ob;uint32_t target=0;observe(a,oa,target);observe(b,ob,target);
        QTimer heartbeat;heartbeat.setInterval(1000);
        connect(&heartbeat,&QTimer::timeout,&heartbeat,[&]{a.heartbeat();b.heartbeat();});heartbeat.start();
        QVERIFY(a.login(requests[0]));QVERIFY(b.login(requests[1]));
        QVERIFY2(waitFor([&]{return a.inGame && b.inGame && a.partyReady && b.partyReady && a.partyRewardFeedbackReady() && b.partyRewardFeedbackReady() && a.heartbeatAcks>0 && b.heartbeatAcks>0;},15000),"Real schema17 Ready required");
        QVERIFY(a.createParty());QVERIFY(waitFor([&]{return a.party.id!=0;},5000));
        QVERIFY(a.inviteParty(b.sessionId));QVERIFY(waitFor([&]{return b.partyInvitation.id!=0;},5000));
        QVERIFY(b.respondParty(true));QVERIFY(waitFor([&]{return a.party.id==b.party.id && a.party.members.size()==2 && b.party.members.size()==2;},5000));
        QVERIFY(waitFor([&]{double best=1e30;for(const auto& m:a.monsters)if(m.type==0 && m.hp>0 && b.monsters.contains(m.id)) {const auto d=m.position-a.movementOrigin();const double range=d.x()*d.x()+d.y()*d.y();if(range<best || (range==best && (!target || m.id<target))) {target=m.id;best=range;}}return target!=0;},10000));
        const auto monsterLevel=a.monsters.value(target).level;
        oa.updates=ob.updates=0;oa.hints.clear();ob.hints.clear();oa.toasts=ob.toasts=0;
        const uint64_t beforeA=a.exp,beforeB=b.exp;const auto levelA=a.local.level,levelB=b.local.level;
        QElapsedTimer fight;fight.start();qint64 previous=0,lastAttack=-1000;
        while(fight.elapsed()<45000 && (oa.hints.isEmpty() || ob.hints.isEmpty())) {
            QVERIFY(a.inGame && b.inGame && !a.isDead() && !b.isDead());const auto now=fight.elapsed();
            const qreal seconds=std::min(qreal(now-previous)/1000.0,qreal(0.1));previous=now;
            if(a.monsters.contains(target)) {
                const auto p=a.monsters[target].position;approach(a,p,seconds);approach(b,p,seconds);
                const auto da=p-a.movementOrigin(),db=p-b.movementOrigin();
                if(std::hypot(da.x(),da.y())<1.5 && std::hypot(db.x(),db.y())<1.5 && now-lastAttack>=650) {a.attack(target);lastAttack=now;}
            }
            QTest::qWait(40);
        }
        QVERIFY2(!oa.hints.isEmpty() && !ob.hints.isEmpty(),"Normal kill must credit both real clients");
        QVERIFY(waitFor([&]{return oa.deaths==1 && ob.deaths==1;},5000));
        QTest::qWait(500); // bounded drain, not an arbitrary-latency replay proof
        QVERIFY(!oa.bad && !ob.bad);QCOMPARE(oa.hints.size(),qsizetype(1));QCOMPARE(ob.hints.size(),qsizetype(1));
        QCOMPARE(oa.toasts,1);QCOMPARE(ob.toasts,1);QCOMPARE(oa.updates,1);QCOMPARE(ob.updates,1);QCOMPARE(oa.deaths,1);QCOMPARE(ob.deaths,1);
        QCOMPARE(oa.hints.front().requestHi,ob.hints.front().requestHi);QCOMPARE(oa.hints.front().requestLo,ob.hints.front().requestLo);
        QCOMPARE(a.local.level,levelA);QCOMPARE(b.local.level,levelB);
        QVERIFY(oa.hints.front().experience<=UINT64_MAX-beforeA && ob.hints.front().experience<=UINT64_MAX-beforeB);
        QCOMPARE(a.exp,beforeA+oa.hints.front().experience);QCOMPARE(b.exp,beforeB+ob.hints.front().experience);
        QJsonObject report{{"status",QStringLiteral("QT_REAL_PARTY_KILL_SCOPED_PASS")},{"monsterId",QString::number(target)},
            {"monsterType",0},{"monsterLevel",int(monsterLevel)},{"accounts",QJsonArray{result(requests[0],a,oa,beforeA,levelA),result(requests[1],b,ob,beforeB,levelB)}}};
        a.logout();b.logout();QVERIFY(!a.inGame && !b.inGame);
        QFile output(outputPath);QVERIFY(output.open(QIODevice::WriteOnly|QIODevice::NewOnly));const auto bytes=QJsonDocument(report).toJson();
        QCOMPARE(output.write(bytes),qint64(bytes.size()));output.close();
    }
};
QTEST_MAIN(PartyRewardProcessTests)
#include "qt_party_reward_process_tests.moc"
