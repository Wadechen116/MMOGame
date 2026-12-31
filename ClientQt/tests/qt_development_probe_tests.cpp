#include "GameSession.h"
#include "RoutePrefaceCodec.h"
#include <ClientReleaseRules.h>
#include <HitEventRules.h>
#include <PortalRules.h>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QTcpServer>
#include <QtTest>
#include <array>
#include <cstring>
#include <memory>
#include <vector>

using namespace mmo::qtclient;
namespace {
using Profile = DevelopmentFeatureProfile::Profile;
constexpr auto Development = Profile::DevelopmentFeaturesV1;
constexpr uint32_t Self = 42;
constexpr uint16_t Cap = 55, Pong = 59, Ping = 1060;
QByteArray Frame(PacketType type,const QByteArray& body)
{
    const PacketHeader h{type,uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&h),sizeof h)+body;
}
template<class T> QByteArray Raw(const T& value)
{ return QByteArray(reinterpret_cast<const char*>(&value),sizeof value); }
template<class T> QByteArray Native(PacketType type,const T& value)
{ return Frame(type,Raw(value)); }
QByteArray Probe(uint64_t nonce,uint32_t seq)
{
    // Independent fixed LE writer: expected echo bytes do not use product codecs.
    QByteArray bytes(12,'\0');
    for (unsigned i=0;i<8;++i) bytes[int(i)]=char(nonce>>(8*i));
    for (unsigned i=0;i<4;++i) bytes[int(8+i)]=char(seq>>(8*i));
    return bytes;
}
QByteArray HelloResult(uint32_t build)
{
    QByteArray body(9,'\0'); body[1]=1;
    for (unsigned i=0;i<4;++i) body[int(5+i)]=char(build>>(8*i));
    return Frame(PacketType::S2C_HelloResult,body);
}
QByteArray World(uint32_t id=Self,uint32_t map=1)
{
    S2C_PlayerEnter player{}; player.playerId=id; player.level=1; player.x=player.y=50;
    std::memcpy(player.name,"ProbeHero",9);
    return Native(PacketType::S2C_CharacterCreated,S2C_CharacterCreated{id})+
        Native(PacketType::S2C_MapData,S2C_MapData{map,100,100,0})+
        Native(PacketType::S2C_PlayerEnter,player)+
        Native(PacketType::S2C_PlayerUpdate,S2C_PlayerUpdate{id,1,100,100,40,40,10,5})+
        Native(PacketType::S2C_MonsterSpawn,S2C_MonsterSpawn{7,0,53,50,1,100,100});
}
class Peer : public QObject {
public:
    QTcpServer listener;
    QPointer<QTcpSocket> socket;
    QByteArray input;
    QList<PacketType> frames;
    QList<QByteArray> bodies;
    bool autoHello=true,autoLogin=true,autoWorld=true,invalid=false;
    uint32_t helloBuild=3;
    Peer()
    {
        listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            auto* s=listener.nextPendingConnection(); socket=s; input.clear();
            connect(s,&QTcpSocket::disconnected,s,&QObject::deleteLater);
            connect(s,&QTcpSocket::readyRead,this,[this,s] {
                if (socket!=s) return;
                input+=s->readAll();
                while (input.size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader h{}; std::memcpy(&h,input.constData(),sizeof h);
                    if (h.size>4096) { invalid=true; s->abort(); return; }
                    const auto total=qsizetype(sizeof h)+qsizetype(h.size);
                    if (input.size()<total) return;
                    const auto body=input.mid(sizeof h,h.size); input.remove(0,total);
                    frames.append(h.type); bodies.append(body);
                    if (h.type==PacketType::C2S_ClientHello && autoHello) ReplyHello();
                    else if (h.type==PacketType::C2S_Login && autoLogin) Login();
                    else if (h.type==PacketType::C2S_CreateCharacter && autoWorld) Enter();
                }
            });
        });
    }
    ~Peer() override
    { if (socket) { QObject::disconnect(socket,nullptr,this,nullptr); socket->abort(); } }
    int Count(uint16_t opcode) const
    { int n=0; for (auto type:frames) if (uint16_t(type)==opcode) ++n; return n; }
    int Index(uint16_t opcode,int occurrence=0) const
    {
        for (int i=0;i<frames.size();++i) if (uint16_t(frames[i])==opcode && occurrence--==0) return i;
        return -1;
    }
    void Write(const QByteArray& bytes) { if (socket) { socket->write(bytes); socket->flush(); } }
    void Send(PacketType type,const QByteArray& bytes) { Write(Frame(type,bytes)); }
    void ReplyHello() { Write(HelloResult(helloBuild)); }
    void Login() { S2C_LoginResult r{}; r.success=1; r.accountId=Self; Write(Native(PacketType::S2C_LoginResult,r)); }
    void Enter() { Write(World()); }
    LoginRequest Request() const
    {
        LoginRequest r; r.port=listener.serverPort(); r.username=QStringLiteral("probe_user");
        r.password=QStringLiteral("secret123"); r.character=QStringLiteral("ProbeHero"); return r;
    }
};
QByteArray ReadFile(const QString& path)
{ QFile file(path); return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{}; }
S2C_MapTransfer Offer()
{
    S2C_MapTransfer out{}; out.version=1; out.world=1; out.map=2; out.region=3; out.remainingMs=10000;
    for (unsigned i=0;i<16;++i) out.transferId[i]=uint8_t(i+1);
    for (unsigned i=0;i<32;++i) out.ticket[i]=uint8_t(0x80+i);
    return out;
}
// This small TLS Gateway fixture exercises the real transfer guard rather than
// exposing private GameSession state to manufacture an active transfer.
class TransferPeer : public QTcpServer {
public:
    struct Connection {
        QPointer<QSslSocket> socket;
        QByteArray input;
        bool routed=false,target=false;
        QList<uint16_t> order;
        C2S_ClaimTransfer claim{};
    };
    QSslConfiguration configuration;
    std::vector<std::shared_ptr<Connection>> connections;
    int claims=0,pongs=0;
    bool invalid=false;
    explicit TransferPeer(QSslConfiguration settings) : configuration(std::move(settings)) {}
    ~TransferPeer() override
    { for (const auto& c:connections) if (c->socket) { QObject::disconnect(c->socket,nullptr,this,nullptr); c->socket->abort(); } }
    std::shared_ptr<Connection> Target() const
    { for (const auto& c:connections) if (c->target) return c; return {}; }
    void Send(const std::shared_ptr<Connection>& c,const QByteArray& data)
    { if (c && c->socket) { c->socket->write(data); c->socket->flush(); } }
    void Claimed()
    {
        const auto c=Target(); if (!c) return;
        S2C_TransferResult r{}; r.status=uint16_t(TransferStatus::Claimed); r.sessionId=99;
        std::memcpy(r.attemptId,c->claim.attemptId,16); std::memcpy(r.transferId,Offer().transferId,16);
        Send(c,Native(PacketType::S2C_TransferResult,r));
    }
protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto c=std::make_shared<Connection>(); c->socket=new QSslSocket(this); connections.push_back(c);
        c->socket->setSslConfiguration(configuration);
        connect(c->socket,&QTcpSocket::readyRead,this,[this,c] { Receive(c); });
        if (!c->socket->setSocketDescriptor(descriptor)) { invalid=true; return; }
        c->socket->startServerEncryption();
    }
private:
    void Receive(const std::shared_ptr<Connection>& c)
    {
        if (!c->socket) return;
        c->input+=c->socket->readAll();
        if (!c->routed) {
            namespace route=mmo::services::route_preface;
            if (c->input.size()<qsizetype(route::RequestBytes)) return;
            route::Selection selection;
            if (!route::DecodeRequestExact(c->input.constData(),route::RequestBytes,selection) ||
                selection.world!=1 || selection.region!=3 || (selection.map!=1 && selection.map!=2)) { invalid=true; return; }
            c->input.remove(0,qsizetype(route::RequestBytes)); c->routed=true; c->target=selection.map==2;
            route::ResultRecord response{}; route::EncodeResult({route::Status::Ok,0},response);
            Send(c,QByteArray(reinterpret_cast<const char*>(response.data()),qsizetype(response.size())));
        }
        while (c->input.size()>=qsizetype(sizeof(PacketHeader))) {
            PacketHeader h{}; std::memcpy(&h,c->input.constData(),sizeof h);
            if (h.size>4096) { invalid=true; return; }
            const auto total=qsizetype(sizeof h)+qsizetype(h.size);
            if (c->input.size()<total) return;
            const auto body=c->input.mid(sizeof h,h.size); c->input.remove(0,total); c->order.append(uint16_t(h.type));
            if (h.type==PacketType::C2S_ClientHello) Send(c,HelloResult(3));
            else if (h.type==PacketType::C2S_Login && !c->target) {
                S2C_LoginResult r{}; r.success=1; r.accountId=Self; Send(c,Native(PacketType::S2C_LoginResult,r));
            } else if (h.type==PacketType::C2S_CreateCharacter) Send(c,World());
            else if (h.type==PacketType::C2S_UsePortal) Send(c,Native(PacketType::S2C_MapTransfer,Offer())+
                Frame(static_cast<PacketType>(Ping),Probe(11,1)));
            else if (h.type==PacketType::C2S_ClaimTransfer) {
                if (body.size()!=qsizetype(sizeof c->claim)) { invalid=true; return; }
                std::memcpy(&c->claim,body.constData(),sizeof c->claim); ++claims;
            } else if (h.type==PacketType::C2S_FinalizeTransfer) {
                if (!c->target || body.size()!=qsizetype(sizeof(C2S_FinalizeTransfer))) { invalid=true; return; }
                S2C_TransferResult r{}; r.status=uint16_t(TransferStatus::Complete); r.sessionId=99;
                std::memcpy(r.attemptId,c->claim.attemptId,16); std::memcpy(r.transferId,Offer().transferId,16);
                Send(c,Native(PacketType::S2C_TransferResult,r)+World(99,2));
            } else if (uint16_t(h.type)==Pong) ++pongs;
        }
    }
};
}
class DevelopmentProbeTests : public QObject {
    Q_OBJECT
private slots:
    void explicitProfileDeclaresBeforeLoginAndEchoes()
    {
        Peer peer; GameSession session(Development); QVERIFY(peer.listener.isListening());
        QVERIFY(session.login(peer.Request())); QTRY_VERIFY(session.inGame && session.mapId==1 && session.local.hp==100);
        QCOMPARE(peer.frames.front(),PacketType::C2S_ClientHello);
        C2S_ClientHello hello{}; QVERIFY(ClientReleaseRules::DecodeHello(peer.bodies.front().constData(),size_t(peer.bodies.front().size()),hello));
        QCOMPARE(hello.releaseProtocolVersion,uint32_t(1)); QCOMPARE(hello.clientBuild,uint32_t(3));
        QCOMPARE(peer.Count(Cap),1); QCOMPARE(peer.Index(Cap),1); QCOMPARE(peer.Index(uint16_t(PacketType::C2S_Login)),2);
        QCOMPARE(peer.bodies[peer.Index(Cap)],QByteArray::fromHex("0102000000"));
        const auto bytes=Probe(UINT64_C(0x8877665544332211),UINT32_MAX);
        peer.Send(static_cast<PacketType>(Ping),bytes); QTRY_COMPARE(peer.Count(Pong),1);
        QCOMPARE(peer.bodies[peer.Index(Pong)],bytes); QCOMPARE(session.local.hp,100); QCOMPARE(session.exp,uint64_t(0));
        session.logout();
    }
    void noEchoBeforeHelloOrBeforeWorld()
    {
        Peer peer; peer.autoHello=peer.autoLogin=peer.autoWorld=false; GameSession session(Development);
        QVERIFY(session.login(peer.Request())); QTRY_COMPARE(peer.Count(uint16_t(PacketType::C2S_ClientHello)),1);
        peer.Send(static_cast<PacketType>(Ping),Probe(1,1)); QTest::qWait(60);
        QCOMPARE(peer.Count(Pong),0); QCOMPARE(peer.Count(Cap),0); QVERIFY(session.wire.isConnected());
        peer.ReplyHello(); QTRY_COMPARE(peer.Count(uint16_t(PacketType::C2S_Login)),1); QCOMPARE(peer.Count(Cap),1);
        peer.Send(static_cast<PacketType>(Ping),Probe(2,2)); QTest::qWait(60); QCOMPARE(peer.Count(Pong),0);
        peer.Login(); QTRY_COMPARE(peer.Count(uint16_t(PacketType::C2S_CreateCharacter)),1);
        peer.Send(static_cast<PacketType>(Ping),Probe(3,3)); QTest::qWait(60); QCOMPARE(peer.Count(Pong),0);
        peer.Enter(); QTRY_VERIFY(session.inGame && session.mapId==1);
        peer.Send(static_cast<PacketType>(Ping),Probe(4,4)); QTRY_COMPARE(peer.Count(Pong),1); session.logout();
    }
    void partialProbeCannotAcquireNewWorldIdentity()
    {
        Peer peer; GameSession session(Development); QVERIFY(session.login(peer.Request()));
        QTRY_VERIFY(session.inGame && session.mapId==1); QTRY_COMPARE(session.wire.bufferedBytes(),size_t(0));
        const WireClient::IngressContext old{session.wire.socketGeneration(),session.wire.worldEpisode()};
        const auto packet=Frame(static_cast<PacketType>(Ping),Probe(5,5));
        peer.Write(packet.left(8)); QTRY_COMPARE(session.wire.bufferedBytes(),size_t(8));
        // Replay the trusted application's MapData callback while a probe is
        // partial in transport; old bytes must retain their original identity.
        QVERIFY(bool(session.wire.packetWithContext));
        session.wire.packetWithContext(PacketType::S2C_MapData,Raw(S2C_MapData{2,100,100,0}),old);
        QCOMPARE(session.mapId,uint32_t(2)); QVERIFY(session.wire.worldEpisode()>old.worldEpisode);
        peer.Write(packet.mid(8)); QTRY_COMPARE(session.wire.bufferedBytes(),size_t(0));
        QTest::qWait(60); QCOMPARE(peer.Count(Pong),0);
        session.wire.packetWithContext(static_cast<PacketType>(Ping),Probe(6,6),old);
        QTest::qWait(30); QCOMPARE(peer.Count(Pong),0);
        peer.Send(static_cast<PacketType>(Ping),Probe(7,7)); QTRY_COMPARE(peer.Count(Pong),1); session.logout();
    }
    void coalescedMapTransitionRetiresFollowingProbe()
    {
        Peer peer; GameSession session(Development); QVERIFY(session.login(peer.Request()));
        QTRY_VERIFY(session.inGame && session.mapId==1);
        const auto before=session.wire.worldEpisode();
        peer.Write(Native(PacketType::S2C_MapData,S2C_MapData{2,100,100,0})+
            Frame(static_cast<PacketType>(Ping),Probe(8,8)));
        QTRY_COMPARE(session.mapId,uint32_t(2)); QVERIFY(session.wire.worldEpisode()>before);
        QTRY_COMPARE(session.wire.bufferedBytes(),size_t(0)); QTest::qWait(60); QCOMPARE(peer.Count(Pong),0);
        peer.Send(static_cast<PacketType>(Ping),Probe(9,9)); QTRY_COMPARE(peer.Count(Pong),1); session.logout();
    }
    void badNonceIsDroppedWithoutClosingGame()
    {
        Peer peer; GameSession session(Development); QVERIFY(session.login(peer.Request()));
        QTRY_VERIFY(session.inGame && session.mapId==1);
        peer.Send(static_cast<PacketType>(Ping),Probe(0,123)); QTest::qWait(60);
        QCOMPARE(peer.Count(Pong),0); QVERIFY(session.inGame && session.wire.isConnected());
        peer.Send(static_cast<PacketType>(Ping),Probe(10,0)); QTRY_COMPARE(peer.Count(Pong),1); session.logout();
    }
    void reconnectDeclaresAgainAndDropsRetiredSocket()
    {
        Peer peer; GameSession session(Development); QVERIFY(session.login(peer.Request()));
        QTRY_VERIFY(session.inGame && session.mapId==1);
        const WireClient::IngressContext old{session.wire.socketGeneration(),session.wire.worldEpisode()};
        const auto callback=session.wire.packetWithContext;
        session.logout(); QTRY_VERIFY(!session.inGame && !session.wire.isConnected());
        QVERIFY(session.login(peer.Request())); QTRY_VERIFY(session.inGame && session.mapId==1);
        QVERIFY(session.wire.socketGeneration()>old.socketGeneration); QCOMPARE(peer.Count(Cap),2);
        QCOMPARE(peer.Count(uint16_t(PacketType::C2S_ClientHello)),2);
        callback(static_cast<PacketType>(Ping),Probe(11,11),old); QTest::qWait(30); QCOMPARE(peer.Count(Pong),0);
        peer.Send(static_cast<PacketType>(Ping),Probe(12,12)); QTRY_COMPARE(peer.Count(Pong),1); session.logout();
    }
    void defaultBuild2DoesNotDeclareOrAdmitProbe()
    {
        Peer peer; peer.helloBuild=2; GameSession session; QVERIFY(session.login(peer.Request()));
        QTRY_VERIFY(session.inGame && session.mapId==1); QCOMPARE(peer.Count(Cap),0);
        C2S_ClientHello hello{}; QVERIFY(ClientReleaseRules::DecodeHello(peer.bodies.front().constData(),size_t(peer.bodies.front().size()),hello));
        QCOMPARE(hello.clientBuild,ClientReleaseRules::kClientBuildId);
        peer.Send(static_cast<PacketType>(Ping),Probe(13,13)); QTRY_VERIFY(!session.wire.isConnected());
        QCOMPARE(peer.Count(Pong),0); session.logout();
    }
    void acceptedBuild3UsesReviewedBuild2GameplayPayloads()
    {
        Peer peer; GameSession session(Development); QVERIFY(session.login(peer.Request()));
        QTRY_VERIFY(session.inGame && session.mapId==1 && session.monsters.contains(7));
        QCOMPARE(session.monsters[7].type,uint8_t(0)); QCOMPARE(session.monsters[7].hp,100);
        const auto hp=session.local.hp;
        peer.Write(Native(PacketType::S2C_HitEvent,S2C_HitEvent{7,2,Self,1,17,0}));
        QTRY_COMPARE(session.floatingDamage.Entries().size(),size_t(1)); QCOMPARE(session.local.hp,hp);
        QByteArray exp; QDataStream expStream(&exp,QIODevice::WriteOnly); expStream.setByteOrder(QDataStream::LittleEndian);
        expStream<<quint64(4294967297ULL)<<quint64(8589934592ULL)<<quint32(900);
        peer.Send(PacketType::S2C_ExpUpdate64,exp); QTRY_COMPARE(session.exp,UINT64_C(4294967297));
        QCOMPARE(session.requiredExp,UINT64_C(8589934592)); QCOMPARE(session.local.level,uint16_t(900));
        QByteArray rank; QDataStream rankStream(&rank,QIODevice::WriteOnly); rankStream.setByteOrder(QDataStream::LittleEndian);
        rankStream<<quint32(Self); QByteArray name(32,'\0'); std::memcpy(name.data(),"ProbeHero",9);
        rankStream.writeRawData(name.constData(),32); rankStream<<quint16(900)<<quint64(9007199254740993ULL);
        name.fill('\0'); rankStream.writeRawData(name.constData(),32);
        peer.Write(Native(PacketType::S2C_LeaderboardData,S2C_LeaderboardData{1})+Frame(PacketType::S2C_LeaderboardEntry64,rank));
        QTRY_COMPARE(session.rankings.size(),1); QCOMPARE(session.rankings.front().exp,UINT64_C(9007199254740993));
        QByteArray death; QDataStream deathStream(&death,QIODevice::WriteOnly); deathStream.setByteOrder(QDataStream::LittleEndian);
        deathStream<<quint32(7)<<quint32(Self)<<quint64(9007199254740993ULL)<<quint32(5);
        peer.Send(PacketType::S2C_MonsterDie64,death); QTRY_VERIFY(!session.monsters.contains(7));
        QVERIFY(session.history.join('\n').contains(QStringLiteral("+9007199254740993 EXP, +5 gold")));
        QVERIFY(session.inGame && session.wire.isConnected()); session.logout();
    }
    void tlsTransferDropsProbeAndRedeclaresBeforeClaim()
    {
        const auto directory=qEnvironmentVariable("MMO_QT_TLS_FIXTURE_DIR");
        if (directory.isEmpty()) QSKIP("MMO_QT_TLS_FIXTURE_DIR is required for the transfer fixture only.");
        QVERIFY(QSslSocket::supportsSsl()); const QDir fixture(directory);
        const auto ca=fixture.filePath(QStringLiteral("ca.crt"));
        auto chain=QSslCertificate::fromData(ReadFile(fixture.filePath(QStringLiteral("node1.crt"))),QSsl::Pem);
        const auto authorities=QSslCertificate::fromData(ReadFile(ca),QSsl::Pem);
        const QSslKey key(ReadFile(fixture.filePath(QStringLiteral("node1.key"))),QSsl::Rsa,QSsl::Pem,QSsl::PrivateKey);
        QVERIFY(!chain.isEmpty() && !authorities.isEmpty() && !key.isNull()); chain.append(authorities);
        auto configuration=QSslConfiguration::defaultConfiguration(); configuration.setProtocol(QSsl::TlsV1_2OrLater);
        configuration.setPeerVerifyMode(QSslSocket::VerifyNone); configuration.setLocalCertificateChain(chain); configuration.setPrivateKey(key);
        TransferPeer peer(configuration); QVERIFY(peer.listen(QHostAddress::LocalHost,0)); GameSession session(Development);
        LoginRequest request; request.port=peer.serverPort(); request.username=QStringLiteral("probe_tls");
        request.password=QStringLiteral("secret123"); request.character=QStringLiteral("ProbeHero");
        request.transport={true,ca,QStringLiteral("node1.mmo.internal"),true,1,1,3};
        QVERIFY(session.login(request)); QTRY_VERIFY(session.inGame && session.local.hp==100);
        QVERIFY(session.usePortal(7)); QTRY_COMPARE(peer.claims,1); QVERIFY(session.portalTransitionActive());
        const auto target=peer.Target(); QVERIFY(bool(target));
        QVERIFY(target->order.size()>=3); QCOMPARE(target->order[0],uint16_t(PacketType::C2S_ClientHello));
        QCOMPARE(target->order[1],Cap); QCOMPARE(target->order[2],uint16_t(PacketType::C2S_ClaimTransfer));
        peer.Send(target,Frame(static_cast<PacketType>(Ping),Probe(14,14))); QTest::qWait(100);
        QCOMPARE(peer.pongs,0); QVERIFY(session.portalTransitionActive() && session.wire.isConnected());
        peer.Claimed(); QTRY_VERIFY(session.inGame && session.mapId==2 && session.sessionId==99);
        QVERIFY(!session.portalTransitionActive()); QCOMPARE(session.portalTransfers,uint64_t(1));
        peer.Send(target,Frame(static_cast<PacketType>(Ping),Probe(15,15))); QTRY_COMPARE(peer.pongs,1);
        QVERIFY(!peer.invalid); session.logout();
    }
};
QTEST_GUILESS_MAIN(DevelopmentProbeTests)
#include "qt_development_probe_tests.moc"
