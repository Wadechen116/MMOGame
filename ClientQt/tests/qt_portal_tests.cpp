#include "ReleaseHelloFixture.h"
#include "GameWindow.h"
#include "AppFonts.h"
#include <QApplication>
#include <QPushButton>
#include "RoutePrefaceCodec.h"
#include <PortalRules.h>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QPointer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QtTest>
#include <memory>
#include <array>
#include <algorithm>
#include <vector>
#include <cstring>
using namespace mmo::qtclient;
namespace {
constexpr int WaitMs=3500;
constexpr char Password[]="PortalFixtureSecret";
template<class T> QByteArray Frame(PacketType type,const T& value) {
    const PacketHeader h{type,uint32_t(sizeof value)};
    QByteArray out(reinterpret_cast<const char*>(&h),sizeof h);
    out.append(reinterpret_cast<const char*>(&value),sizeof value); return out;
}
QByteArray Read(const QString& path) { QFile f(path); if (!f.open(QIODevice::ReadOnly)||f.size()>1024*1024) return {}; return f.readAll(); }
S2C_MapTransfer Offer(uint32_t remaining=10000) {
    S2C_MapTransfer p{}; p.version=1; p.world=1; p.map=2; p.region=3; p.remainingMs=remaining;
    for (unsigned i=0;i<16;++i) p.transferId[i]=uint8_t(i+1);
    for (unsigned i=0;i<32;++i) p.ticket[i]=uint8_t(0x80+i);
    return p;
}
class Gateway final : public QTcpServer {
public:
    enum Mode { Success,WrongAttempt,WrongTransfer,ZeroSession,EarlyWorld,Expire,
        RetryClaim,RetryFinalize,CacheMiss,PostClaimDisconnect,Duplicates,WrongMap,UnexpectedLogin,
        RetryThenClaimed,RetryThenComplete };
    struct Connection {
        QPointer<QSslSocket> socket; QByteArray input; bool routed=false,target=false;
        std::array<uint8_t,16> attempt{};
    };
    Gateway(QSslConfiguration settings,Mode behavior) : mode(behavior),settings_(std::move(settings)) { clock.start(); }
    ~Gateway() override { for (const auto& c:connections) if (c->socket) { QObject::disconnect(c->socket,nullptr,this,nullptr); c->socket->abort(); } }
    Mode mode;
    int accepted=0,targetAccepted=0,claims=0,finalizes=0,sourceLogins=0,targetLogins=0,registrations=0,creates=0;
    bool invalid=false,setupError=false,stableAttempt=true,targetPasswordSeen=false;
    QList<int> sourceOrder,targetOrder;
    QList<qint64> claimTimes,targetTimes;
    QElapsedTimer clock;
    std::array<uint8_t,16> firstAttempt{};
    std::vector<std::shared_ptr<Connection>> connections;
    void Send(const std::shared_ptr<Connection>& c,const QByteArray& frame) { if(c->socket) c->socket->write(frame); }
    void World(const std::shared_ptr<Connection>& c) {
        const uint32_t sid=c->target?902:101;
        S2C_PlayerUpdate stats{}; stats.playerId=sid; stats.level=1; stats.hp=stats.maxHp=100; stats.maxMp=20; stats.mp=20;
        const auto world=Frame(PacketType::S2C_MapData,S2C_MapData{c->target?2u:1u,100,100,0})+
            Frame(PacketType::S2C_PlayerUpdate,stats);
        Send(c,Frame(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{sid}));
        if(c->target) QTimer::singleShot(20,this,[this,c,world] { Send(c,world); });
        else Send(c,world);
    }
    S2C_TransferResult Result(const std::shared_ptr<Connection>& c,TransferStatus status) {
        S2C_TransferResult r{}; r.status=uint16_t(status); std::copy(c->attempt.begin(),c->attempt.end(),r.attemptId);
        if(status==TransferStatus::Claimed||status==TransferStatus::Complete) {
            const auto p=Offer(); std::copy_n(p.transferId,16,r.transferId); r.sessionId=902;
        } else if(status==TransferStatus::RetryLater) r.retryAfterMs=1;
        return r;
    }
protected:
    void incomingConnection(qintptr descriptor) override {
        ++accepted; auto c=std::make_shared<Connection>(); c->socket=new QSslSocket(this); connections.push_back(c);
        auto* socket=c->socket.data(); socket->setSslConfiguration(settings_); socket->setReadBufferSize(4096);
        QObject::connect(socket,&QTcpSocket::errorOccurred,this,[this](QAbstractSocket::SocketError e) {
            if(e==QAbstractSocket::SslInvalidUserDataError||e==QAbstractSocket::SslInternalError) setupError=true;
        });
        QObject::connect(socket,&QTcpSocket::readyRead,this,[this,c] { Receive(c); });
        if(!socket->setSocketDescriptor(descriptor)) { setupError=true; return; } socket->startServerEncryption();
    }
private:
    QSslConfiguration settings_;
    void Receive(const std::shared_ptr<Connection>& c) {
        if(!c->socket) return;
        c->input+=c->socket->readAll();
        if(c->input.size()>16384) { invalid=true; c->socket->abort(); return; }
        if(!c->routed) {
            namespace route=mmo::services::route_preface;
            if(c->input.size()<qsizetype(route::RequestBytes)) return;
            route::Selection selection;
            if(!route::DecodeRequestExact(c->input.constData(),route::RequestBytes,selection) || selection.world!=1 || selection.region!=3 ||
                (selection.map!=1&&selection.map!=2)) { invalid=true; c->socket->abort(); return; }
            c->input.remove(0,qsizetype(route::RequestBytes)); c->routed=true; c->target=selection.map==2;
            if(c->target) { ++targetAccepted; targetTimes.append(clock.elapsed()); }
            route::ResultRecord response{};
            const bool miss=c->target&&mode==CacheMiss&&targetAccepted==1;
            route::EncodeResult({miss?route::Status::RetryLater:route::Status::Ok,miss?1u:0u},response);
            Send(c,QByteArray(reinterpret_cast<const char*>(response.data()),qsizetype(response.size())));
            if(miss) { c->socket->disconnectFromHost(); return; }
            if(c->target&&mode==UnexpectedLogin) {
                S2C_LoginResult login{}; login.success=1; login.accountId=902;
                Send(c,Frame(PacketType::S2C_LoginResult,login));
            }
        }
        while(c->input.size()>=qsizetype(sizeof(PacketHeader))) {
            PacketHeader header{}; std::memcpy(&header,c->input.constData(),sizeof header);
            if(header.size>4096) { invalid=true; c->socket->abort(); return; }
            const auto total=qsizetype(sizeof header)+qsizetype(header.size);
            if(c->input.size()<total) return;
            const auto payload=c->input.mid(qsizetype(sizeof header),qsizetype(header.size)); c->input.remove(0,total);
            (c->target?targetOrder:sourceOrder).append(int(header.type));
            if(c->target&&payload.contains(Password)) targetPasswordSeen=true;
            Packet(c,header.type,payload);
        }
    }
    void Packet(const std::shared_ptr<Connection>& c,PacketType type,const QByteArray& bytes) {
        // This mode already sent an unsolicited LoginResult before Hello.
        // The client must close; writing another TLS frame after that close
        // would exercise the backend's shutdown race instead of admission.
        if(c->target&&mode==UnexpectedLogin&&type==PacketType::C2S_ClientHello) return;
        if(test::ReplyReleaseHello(c->socket,type,bytes)) return;
        if(type==PacketType::C2S_Register) { ++registrations; return; }
        if(type==PacketType::C2S_Login) {
            if(c->target) { ++targetLogins; return; }
            ++sourceLogins; S2C_LoginResult login{}; login.success=1; login.accountId=101;
            Send(c,Frame(PacketType::S2C_LoginResult,login));
        } else if(type==PacketType::C2S_CreateCharacter) {
            ++creates;
            if(mode==WrongMap) Send(c,Frame(PacketType::S2C_WrongMapHint,S2C_WrongMapHint{1,2,3}));
            else World(c);
        } else if(type==PacketType::C2S_UsePortal) {
            Send(c,Frame(PacketType::S2C_MapTransfer,Offer(mode==Expire?700u:10000u)));
        } else if(type==PacketType::C2S_ClaimTransfer) {
            if(!c->target||bytes.size()!=qsizetype(sizeof(C2S_ClaimTransfer))) { invalid=true; return; }
            C2S_ClaimTransfer claim{}; std::memcpy(&claim,bytes.constData(),sizeof claim);
            if(!PortalRules::Valid(claim)||std::memcmp(claim.ticket,Offer().ticket,32)!=0) invalid=true;
            if(claims==0) std::copy_n(claim.attemptId,16,firstAttempt.begin());
            else if(!std::equal(firstAttempt.begin(),firstAttempt.end(),claim.attemptId)) stableAttempt=false;
            std::copy_n(claim.attemptId,16,c->attempt.begin()); ++claims; claimTimes.append(clock.elapsed());
            // The intentional unsolicited LoginResult already requires client
            // rejection. Validate any queued Claim, then stop this mock flow;
            // writing Claimed after the expected close exercises Schannel's
            // shutdown/write race instead of the client admission invariant.
            if(mode==UnexpectedLogin) return;
            if(mode==Expire) return;
            if(mode==PostClaimDisconnect) { c->socket->disconnectFromHost(); return; }
            if(mode==RetryClaim&&claims==1) { Send(c,Frame(PacketType::S2C_TransferResult,Result(c,TransferStatus::RetryLater))); return; }
            auto claimed=Result(c,TransferStatus::Claimed);
            if(mode==WrongAttempt) claimed.attemptId[0]^=1;
            if(mode==WrongTransfer) claimed.transferId[0]^=1;
            if(mode==ZeroSession) claimed.sessionId=0;
            auto reply=Frame(PacketType::S2C_TransferResult,claimed);
            if(mode==Duplicates) reply+=reply;
            if(mode==RetryThenClaimed) reply=Frame(PacketType::S2C_TransferResult,Result(c,TransferStatus::RetryLater))+
                Frame(PacketType::S2C_HeartbeatAck,uint8_t(1))+reply;
            Send(c,reply);
        } else if(type==PacketType::C2S_FinalizeTransfer) {
            ++finalizes;
            if(bytes.size()!=qsizetype(sizeof(C2S_FinalizeTransfer))) { invalid=true; return; }
            C2S_FinalizeTransfer finalize{}; std::memcpy(&finalize,bytes.constData(),sizeof finalize);
            if(!std::equal(firstAttempt.begin(),firstAttempt.end(),finalize.attemptId)||std::memcmp(finalize.transferId,Offer().transferId,16)!=0) stableAttempt=false;
            if(mode==RetryFinalize&&finalizes==1) {
                // A delayed duplicate Claimed must not cancel a real Finalize retry.
                Send(c,Frame(PacketType::S2C_TransferResult,Result(c,TransferStatus::RetryLater))+
                    Frame(PacketType::S2C_TransferResult,Result(c,TransferStatus::Claimed))); return;
            }
            if(mode==EarlyWorld) { World(c); return; }
            auto complete=Frame(PacketType::S2C_TransferResult,Result(c,TransferStatus::Complete));
            if(mode==RetryThenClaimed) {
                if(finalizes==1) QTimer::singleShot(700,this,[this,c,complete] { Send(c,complete); World(c); });
                return;
            }
            if(mode==RetryThenComplete) {
                if(finalizes==1) {
                    Send(c,Frame(PacketType::S2C_TransferResult,Result(c,TransferStatus::RetryLater))+complete);
                    QTimer::singleShot(700,this,[this,c] { World(c); });
                }
                return;
            }
            if(mode==Duplicates) complete+=complete;
            Send(c,complete); World(c);
            if(mode==Duplicates) {
                Send(c,complete+Frame(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{902}));
            }
        }
    }
};
}
class PortalTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() {
        configureOffscreenFonts();
        const auto directory=qEnvironmentVariable("MMO_QT_TLS_FIXTURE_DIR");
        if(directory.isEmpty()) QSKIP("MMO_QT_TLS_FIXTURE_DIR is required for real TLS portal tests.");
        QVERIFY(QSslSocket::supportsSsl());
#ifdef Q_OS_WIN
        QCOMPARE(QSslSocket::activeBackend(),QStringLiteral("schannel"));
#endif
        const QDir fixture(directory); ca_=fixture.filePath(QStringLiteral("ca.crt"));
        const auto authorities=QSslCertificate::fromData(Read(ca_),QSsl::Pem);
        auto chain=QSslCertificate::fromData(Read(fixture.filePath(QStringLiteral("node1.crt"))),QSsl::Pem);
        const QSslKey key(Read(fixture.filePath(QStringLiteral("node1.key"))),QSsl::Rsa,QSsl::Pem,QSsl::PrivateKey);
        QVERIFY(!authorities.isEmpty()&&!chain.isEmpty()&&!key.isNull());
        const auto now=QDateTime::currentDateTimeUtc();
        const auto validNow=[&now](const QSslCertificate& certificate) {
            return certificate.effectiveDate().isValid()&&certificate.expiryDate().isValid()&&
                certificate.effectiveDate()<=now&&now<certificate.expiryDate();
        };
        for(const auto& certificate:authorities)
            QVERIFY2(validNow(certificate),"Portal TLS test CA is expired or not yet valid; generate fresh fixtures.");
        for(const auto& certificate:chain)
            QVERIFY2(validNow(certificate),"Portal TLS server test certificate is expired or not yet valid; generate fresh fixtures.");
        chain.append(authorities);
        configuration_=QSslConfiguration::defaultConfiguration(); configuration_.setProtocol(QSsl::TlsV1_2OrLater);
        configuration_.setPeerVerifyMode(QSslSocket::VerifyNone); configuration_.setLocalCertificateChain(chain); configuration_.setPrivateKey(key);
    }
    void combatHudDisabledDuringTlsHandoff() {
        Gateway server(configuration_,Gateway::RetryFinalize);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        GameWindow window; window.show();
        auto& session=window.session();
        auto* skill=window.findChild<QPushButton*>(QStringLiteral("skillButton1"));
        auto* attack=window.findChild<QPushButton*>(QStringLiteral("attackButton"));
        auto* pickup=window.findChild<QPushButton*>(QStringLiteral("pickupButton"));
        auto* world=window.findChild<QWidget*>(QStringLiteral("worldView"));
        QVERIFY(skill&&attack&&pickup&&world);
        QVERIFY(session.login(Request(server.serverPort())));
        QTRY_VERIFY_WITH_TIMEOUT(session.inGame&&session.local.hp>0,WaitMs);
        QVERIFY(skill->isEnabled()); QVERIFY(world->isEnabled());
        QVERIFY(session.floatingDamage.Add(mmo::client::HitTargetKind::Player,session.sessionId,3,false,
                                          session.local.position.x(),session.local.position.y(),session.now()));
        QCOMPARE(session.floatingDamage.Entries().size(),size_t(1));
        QVERIFY(session.usePortal(7));
        QTRY_VERIFY_WITH_TIMEOUT(session.portalTransitionActive(),WaitMs);
        QVERIFY(!skill->isEnabled()&&!attack->isEnabled()&&!pickup->isEnabled());
        QVERIFY(!world->isEnabled());
        QVERIFY(session.floatingDamage.Entries().empty());
        QTest::qWait(100);
        QVERIFY(session.portalTransitionActive()); QVERIFY(!skill->isEnabled());
        QTRY_VERIFY_WITH_TIMEOUT(session.portalTransfers==1&&session.mapId==2&&session.local.hp>0,WaitMs+2000);
        QVERIFY(!session.portalTransitionActive()); QVERIFY(skill->isEnabled()&&world->isEnabled());
        QVERIFY(!attack->isEnabled()&&!pickup->isEnabled()); // No target or item in this fixture.
        QVERIFY(!server.invalid&&!server.setupError&&!server.targetPasswordSeen);
        session.logout();
    }
    void success_data() {
        QTest::addColumn<int>("mode"); QTest::newRow("complete_first_different_session")<<int(Gateway::Success);
        QTest::newRow("duplicate_claimed_complete_created")<<int(Gateway::Duplicates);
        QTest::newRow("same_socket_claim_retry")<<int(Gateway::RetryClaim);
        QTest::newRow("same_socket_finalize_retry")<<int(Gateway::RetryFinalize);
        QTest::newRow("preclaim_gateway_cache_miss")<<int(Gateway::CacheMiss);
        QTest::newRow("claimed_cancels_pending_claim_retry")<<int(Gateway::RetryThenClaimed);
        QTest::newRow("complete_cancels_pending_finalize_retry")<<int(Gateway::RetryThenComplete);
    }
    void success() {
        QFETCH(int,mode); Gateway server(configuration_,Gateway::Mode(mode)); QVERIFY(server.listen(QHostAddress::LocalHost,0));
        GameSession session; int required=0; bool freshActivation=false;
        session.loginRequired=[&]{++required;};
        session.changed=[&](unsigned) {
            if(session.portalTransfers==1 && session.inGame && session.mapId==0)
                freshActivation=session.motionAcks==0&&session.motionSnapshots==0&&session.actionResults==0&&
                    session.socialDeliveries==0&&session.socialReceipts==0&&session.heartbeatAcks<2;
        };
        const auto request=Request(server.serverPort()); QVERIFY(session.login(request));
        QTRY_VERIFY_WITH_TIMEOUT(session.inGame,WaitMs); QCOMPARE(session.sessionId,uint32_t(101));
        QCOMPARE(session.mapId,uint32_t(1));
        session.motionAcks=41; session.motionSnapshots=42; session.actionResults=43;
        session.heartbeatAcks=44; session.socialDeliveries=45; session.socialReceipts=46;
        QVERIFY(session.usePortal(7));
        QTRY_COMPARE_WITH_TIMEOUT(session.portalTransfers,uint64_t(1),WaitMs+2000);
        QTRY_COMPARE_WITH_TIMEOUT(session.mapId,uint32_t(2),WaitMs);
        QVERIFY(session.inGame&&!session.busy&&!session.portalTransitionActive()); QCOMPARE(session.sessionId,uint32_t(902));
        QVERIFY(freshActivation);
        if(mode==Gateway::RetryThenClaimed) QCOMPARE(session.heartbeatAcks,uint64_t(1));
        QCOMPARE(required,0); QCOMPARE(session.portalSourceMap,uint32_t(1)); QCOMPARE(session.portalMap,uint32_t(2));
        QCOMPARE(server.sourceLogins,1); QCOMPARE(server.targetLogins,0); QCOMPARE(server.registrations,0); QCOMPARE(server.creates,1);
        QVERIFY(!server.targetPasswordSeen&&!server.invalid&&!server.setupError&&server.stableAttempt);
        const auto profile=session.transportProfile(); QCOMPARE(profile.map,quint64(2)); QCOMPARE(profile.world,quint64(1));
        QCOMPARE(profile.region,quint64(3)); QCOMPARE(profile.caFile,request.transport.caFile); QCOMPARE(profile.peerName,request.transport.peerName);
        QVERIFY(server.sourceOrder.indexOf(int(PacketType::C2S_PortalCapabilities))<server.sourceOrder.indexOf(int(PacketType::C2S_CreateCharacter)));
        QCOMPARE(server.targetOrder.front(),int(PacketType::C2S_ClientHello));
        QCOMPARE(server.targetOrder.at(1),int(PacketType::C2S_ClaimTransfer));
        if(mode==Gateway::RetryClaim) { QCOMPARE(server.claims,2); QVERIFY(server.claimTimes[1]-server.claimTimes[0]>=450); }
        else QCOMPARE(server.claims,1);
        QCOMPARE(server.finalizes,mode==Gateway::RetryFinalize?2:1);
        QCOMPARE(server.targetAccepted,mode==Gateway::CacheMiss?2:1);
        if(mode==Gateway::CacheMiss) QVERIFY(server.targetTimes[1]-server.targetTimes[0]>=450);
        QTest::qWait(80); QCOMPARE(session.portalTransfers,uint64_t(1)); session.logout();
        if(mode==Gateway::Success) {
            auto again=Request(server.serverPort()); again.transport.caFile=ca_+QStringLiteral(".absent");
            const auto accepted=server.accepted;
            QVERIFY(session.login(again));
            QCOMPARE(session.portalTransfers,uint64_t(0)); QCOMPARE(session.portalSourceMap,uint32_t(0));
            QCOMPARE(session.portalMap,uint32_t(0)); QCOMPARE(session.mapId,uint32_t(0)); QCOMPARE(session.sessionId,uint32_t(0));
            QTest::qWait(40); QCOMPARE(server.accepted,accepted); session.logout();
        }
    }
    void failure_data() {
        QTest::addColumn<int>("mode");
        QTest::newRow("wrong_attempt")<<int(Gateway::WrongAttempt); QTest::newRow("wrong_transfer")<<int(Gateway::WrongTransfer);
        QTest::newRow("zero_target_session")<<int(Gateway::ZeroSession); QTest::newRow("world_before_complete")<<int(Gateway::EarlyWorld);
        QTest::newRow("ticket_expiry")<<int(Gateway::Expire); QTest::newRow("claim_stream_broken")<<int(Gateway::PostClaimDisconnect);
        QTest::newRow("target_login_unsolicited")<<int(Gateway::UnexpectedLogin);
    }
    void failure() {
        QFETCH(int,mode); Gateway server(configuration_,Gateway::Mode(mode)); QVERIFY(server.listen(QHostAddress::LocalHost,0));
        GameSession session; int required=0; session.loginRequired=[&]{++required;}; QVERIFY(session.login(Request(server.serverPort())));
        QTRY_VERIFY_WITH_TIMEOUT(session.inGame,WaitMs); QVERIFY(session.usePortal(7));
        QTRY_COMPARE_WITH_TIMEOUT(required,1,WaitMs); QTest::qWait(550);
        QCOMPARE(session.portalTransfers,uint64_t(0)); QVERIFY(!session.inGame&&!session.busy&&!session.portalTransitionActive());
        QCOMPARE(server.targetAccepted,1); QCOMPARE(server.targetLogins,0); QCOMPARE(server.registrations,0); QCOMPARE(server.creates,1);
        if(mode==Gateway::WrongAttempt||mode==Gateway::WrongTransfer||mode==Gateway::ZeroSession)
            QCOMPARE(server.finalizes,0);
        QVERIFY2(!server.targetPasswordSeen,"Target received a password-bearing packet.");
        QVERIFY2(!server.invalid,"Fixture detected an invalid route or client packet.");
        QVERIFY2(!server.setupError,"Fixture SSL socket reported invalid credentials or an internal backend error.");
        QVERIFY(!session.usePortal(7));
    }
    void wrongMapHintNeedsNormalReauthentication() {
        Gateway server(configuration_,Gateway::WrongMap); QVERIFY(server.listen(QHostAddress::LocalHost,0));
        GameSession session; int required=0; session.loginRequired=[&]{++required;}; QVERIFY(session.login(Request(server.serverPort())));
        QTRY_COMPARE_WITH_TIMEOUT(required,1,WaitMs); QTest::qWait(80);
        QVERIFY(!session.inGame&&!session.busy&&!session.portalTransitionActive()); QCOMPARE(session.transportProfile().map,quint64(2));
        QCOMPARE(server.sourceLogins,1); QCOMPARE(server.targetLogins,0); QCOMPARE(server.targetAccepted,0); QCOMPARE(session.portalTransfers,uint64_t(0));
    }
    void logoutDuringClaimWipesAndDoesNotResume() {
        Gateway server(configuration_,Gateway::Expire); QVERIFY(server.listen(QHostAddress::LocalHost,0));
        GameSession session; int required=0; session.loginRequired=[&]{++required;}; QVERIFY(session.login(Request(server.serverPort())));
        QTRY_VERIFY_WITH_TIMEOUT(session.inGame,WaitMs); QVERIFY(session.usePortal(7));
        QTRY_VERIFY_WITH_TIMEOUT(session.portalTransitionActive(),WaitMs); session.logout(); QTest::qWait(250);
        QVERIFY(!session.portalTransitionActive()&&!session.inGame); QCOMPARE(required,0); QCOMPARE(session.portalTransfers,uint64_t(0));
    }
private:
    LoginRequest Request(quint16 port) const {
        LoginRequest r; r.host=QStringLiteral("127.0.0.1"); r.port=port; r.username=QStringLiteral("portal_fixture");
        r.password=QString::fromLatin1(Password); r.character=QStringLiteral("PortalFixture");
        r.transport={true,ca_,QStringLiteral("node1.mmo.internal"),true,1,1,3}; return r;
    }
    QString ca_; QSslConfiguration configuration_;
};
int main(int argc,char** argv) {
    QApplication app(argc,argv); WireClient backendSelection; PortalTests tests;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tests,argc,argv);
}
#include "qt_portal_tests.moc"
