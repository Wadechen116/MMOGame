#include "WireClient.h"
#include <ReleaseHandshake.h>
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <array>
#include <cstring>
#include <memory>

using namespace mmo::qtclient;
namespace aw=TownAdvancedWire;
using AdvancedProfile=TownAdvancedProfile::Profile;
namespace {
QByteArray frame(std::uint16_t opcode,const QByteArray& body)
{
    const PacketHeader header{static_cast<PacketType>(opcode),std::uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<class Bytes> QByteArray bytes(const Bytes& value)
{ return QByteArray(reinterpret_cast<const char*>(value.data()),qsizetype(value.size())); }
QByteArray goddessSpawn()
{
    aw::NpcSpawnV2 npc;npc.npcId=1011;npc.mapId=3;npc.x=100;npc.y=100;npc.services=aw::Goddess;
    if(!aw::MakeName("Goddess",npc.name))return {};
    aw::NpcSpawnV2Body body{};if(!aw::Encode(npc,body))return {};return bytes(body);
}
QByteArray helloResult(std::uint32_t protocol,std::uint32_t build)
{
    ClientReleaseRules::ResultBytes value{};
    if(!ClientReleaseRules::EncodeResult({0,protocol,build},value))return {};
    return bytes(value);
}
class Peer:public QObject {
public:
    struct Message{PacketType type{};QByteArray body;};
    QTcpServer listener;QList<QPointer<QTcpSocket>> sockets;QList<Message> received;
    Peer()
    {
        listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this]{
            QPointer<QTcpSocket> socket=listener.nextPendingConnection();sockets.append(socket);
            auto input=std::make_shared<QByteArray>();
            connect(socket,&QTcpSocket::readyRead,this,[this,socket,input]{
                if(!socket)return;
                *input+=socket->readAll();
                while(input->size()>=qsizetype(sizeof(PacketHeader))){
                    PacketHeader header{};std::memcpy(&header,input->constData(),sizeof header);
                    if(header.size>8192){socket->abort();return;}
                    if(input->size()<qsizetype(sizeof header)+header.size)return;
                    received.append({header.type,input->mid(sizeof header,header.size)});
                    input->remove(0,qsizetype(sizeof header)+header.size);
                }
            });
        });
    }
    void send(const QByteArray& data)
    {if(!sockets.isEmpty()&&sockets.back()){sockets.back()->write(data);sockets.back()->flush();}}
};
}
class TownAdvancedTransportTests:public QObject {
    Q_OBJECT
private slots:
    void exactAdvancedHelloRejectsOtherReleaseTuples()
    {
        using Gate=mmo::client::ReleaseHandshake;
        for(const auto protocol:std::array<std::uint32_t,3>{{1,2,UINT32_MAX}})
            for(const auto build:std::array<std::uint32_t,7>{{1,2,3,4,5,6,7}}){
                Gate gate(AdvancedProfile::DevelopmentTownV2);ClientReleaseRules::HelloBytes body{};QVERIFY(gate.Begin(100,body));
                C2S_ClientHello decoded{};QVERIFY(ClientReleaseRules::DecodeHello(body.data(),body.size(),decoded));
                QCOMPARE(decoded.releaseProtocolVersion,std::uint32_t(1));QCOMPARE(decoded.clientBuild,std::uint32_t(6));
                const auto result=helloResult(protocol,build);QVERIFY(!result.isEmpty());
                const bool accepted=protocol==1&&build==6;
                QCOMPARE(gate.Receive(result.constData(),std::size_t(result.size()),101)==Gate::Reply::Accepted,accepted);
                QCOMPARE(gate.CanAuthenticate(),accepted);gate.Reset();QVERIFY(!gate.CanAuthenticate());
            }
    }
    void advancedSocketSendsV2AndReusedV1Bodies()
    {
        Peer peer;QVERIFY(peer.listener.isListening());WireClient wire(AdvancedProfile::DevelopmentTownV2);wire.setHeartbeatEnabled(false);
        mmo::client::ReleaseHandshake gate(AdvancedProfile::DevelopmentTownV2);bool helloSent=false;
        wire.connected=[&]{ClientReleaseRules::HelloBytes body{};helloSent=gate.Begin(0,body)&&wire.send(PacketType::C2S_ClientHello,bytes(body));};
        wire.packet=[&](PacketType type,const QByteArray& body){if(type==PacketType::S2C_HelloResult)gate.Receive(body.constData(),std::size_t(body.size()),1);};
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_COMPARE(peer.received.size(),1);QVERIFY(helloSent);
        peer.send(frame(1048,helloResult(1,6)));QTRY_VERIFY(gate.CanAuthenticate());
        aw::GoddessRestoreBody restore{};QVERIFY(aw::Encode(aw::GoddessRestore{9,1011,77},restore));
        QVERIFY(wire.send(static_cast<PacketType>(85),bytes(restore)));
        TownServicesWire::InteractBody interact{};QVERIFY(TownServicesWire::Encode(TownServicesWire::Interact{10,1001},interact));
        QVERIFY(wire.send(PacketType::C2S_TownNpcInteract,bytes(interact)));QTRY_COMPARE(peer.received.size(),3);
        QCOMPARE(peer.received[1].body,bytes(restore));QCOMPARE(peer.received[2].body,bytes(interact));
        auto wrong=bytes(restore);wrong[0]=char(1);QVERIFY(!wire.send(static_cast<PacketType>(85),wrong));
        QVERIFY(!wire.send(static_cast<PacketType>(80),QByteArray(5,char(0))));
        QVERIFY(!wire.send(static_cast<PacketType>(89),QByteArray(21,char(0))));
        QVERIFY(!wire.send(static_cast<PacketType>(59),QByteArray(25,char(0))));QTest::qWait(20);QCOMPARE(peer.received.size(),3);
    }
    void fragmentsAndCoalescedV2PreserveOriginalIngress()
    {
        Peer peer;WireClient wire(AdvancedProfile::DevelopmentTownV2);wire.setHeartbeatEnabled(false);
        QList<std::uint16_t> opcodes;QList<WireClient::IngressContext> contexts;
        wire.packetWithContext=[&](PacketType type,const QByteArray&,WireClient::IngressContext context){opcodes.append(static_cast<std::uint16_t>(type));contexts.append(context);};
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire.isConnected());QTRY_COMPARE(peer.sockets.size(),1);
        QVERIFY(wire.setWorldEpisode(1));const auto npc=frame(1111,goddessSpawn());QVERIFY(!goddessSpawn().isEmpty());
        peer.send(npc.left(3));QTRY_COMPARE(wire.bufferedBytes(),std::size_t(3));QVERIFY(opcodes.isEmpty());
        QVERIFY(wire.setWorldEpisode(2));aw::PetRoster roster;roster.revision=1;std::vector<std::uint8_t> rosterBody;QVERIFY(aw::Encode(roster,rosterBody));
        TownServicesWire::WalletBody wallet{};QVERIFY(TownServicesWire::Encode(TownServicesWire::Wallet{1,{500,20}},wallet));
        peer.send(npc.mid(3)+frame(1109,bytes(rosterBody))+frame(1106,bytes(wallet)));QTRY_COMPARE(opcodes.size(),3);
        QCOMPARE(opcodes[0],std::uint16_t(1111));QCOMPARE(opcodes[1],std::uint16_t(1109));QCOMPARE(opcodes[2],std::uint16_t(1106));
        for(const auto& context:contexts){QCOMPARE(context.worldEpisode,std::uint64_t(1));QCOMPARE(context.socketGeneration,wire.socketGeneration());}
        QCOMPARE(wire.bufferedBytes(),std::size_t(0));
    }
    void malformedV2BodyNeverReachesHost()
    {
        Peer peer;WireClient wire(AdvancedProfile::DevelopmentTownV2);wire.setHeartbeatEnabled(false);int errors=0,delivered=0;
        wire.error=[&](const QString&){++errors;};wire.packet=[&](PacketType,const QByteArray&){++delivered;};
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire.isConnected());QTRY_COMPARE(peer.sockets.size(),1);
        auto body=goddessSpawn();QVERIFY(!body.isEmpty());body[0]=char(1);peer.send(frame(1111,body));
        QTRY_COMPARE(errors,1);QCOMPARE(delivered,0);QVERIFY(!wire.isConnected());QCOMPARE(wire.bufferedBytes(),std::size_t(0));
    }
    void legacyAndTown5SocketsRejectV2Headers()
    {
        for(const bool town:std::array<bool,2>{{false,true}}){
            Peer peer;std::unique_ptr<WireClient> wire;
            if(town)wire=std::make_unique<WireClient>(TownFeatureProfile::Profile::DevelopmentTownV1);else wire=std::make_unique<WireClient>();
            wire->setHeartbeatEnabled(false);int errors=0,delivered=0;wire->error=[&](const QString&){++errors;};wire->packet=[&](PacketType,const QByteArray&){++delivered;};
            wire->open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire->isConnected());QTRY_COMPARE(peer.sockets.size(),1);
            peer.send(frame(1111,goddessSpawn()));QTRY_COMPARE(errors,1);QCOMPARE(delivered,0);QVERIFY(!wire->isConnected());
        }
    }
    void reservedAndUnrelatedExtensionHeadersFailBeforeBody()
    {
        for(const auto opcode:std::array<std::uint16_t,5>{{1049,1052,1053,1060,1114}}){
            Peer peer;WireClient wire(AdvancedProfile::DevelopmentTownV2);wire.setHeartbeatEnabled(false);int errors=0,delivered=0;
            wire.error=[&](const QString&){++errors;};wire.packet=[&](PacketType,const QByteArray&){++delivered;};
            wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire.isConnected());QTRY_COMPARE(peer.sockets.size(),1);
            const PacketHeader header{static_cast<PacketType>(opcode),25};peer.send(QByteArray(reinterpret_cast<const char*>(&header),sizeof header));
            QTRY_COMPARE(errors,1);QCOMPARE(delivered,0);QVERIFY(!wire.isConnected());QCOMPARE(wire.bufferedBytes(),std::size_t(0));
        }
    }
};
QTEST_MAIN(TownAdvancedTransportTests)
#include "qt_town_advanced_transport_tests.moc"
