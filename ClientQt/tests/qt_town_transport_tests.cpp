#include "WireClient.h"
#include <ReleaseHandshake.h>
#include <TownClientFraming.h>
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <array>
#include <cstring>
#include <limits>
#include <memory>

using namespace mmo::qtclient;
using TownProfile=TownFeatureProfile::Profile;
namespace tw=TownServicesWire;
namespace {
QByteArray frame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,std::uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
template<std::size_t N> QByteArray bytes(const std::array<std::uint8_t,N>& data)
{ return QByteArray(reinterpret_cast<const char*>(data.data()),qsizetype(data.size())); }
QByteArray helloResult(std::uint32_t protocol,std::uint32_t build,std::uint8_t status=0)
{
    QByteArray data(9,char(0));data[0]=char(status);
    for(unsigned i=0;i<4;++i){data[int(i+1)]=char(protocol>>(8*i));data[int(i+5)]=char(build>>(8*i));}
    return data;
}
QByteArray npcBody()
{
    tw::NpcSpawn npc; npc.npcId=1001;npc.mapId=3;npc.x=40;npc.y=38;
    npc.services=tw::Shop;npc.shopTableId=1;tw::MakeName("Armsmaster Kael",npc.name);
    tw::NpcSpawnBody data{};if(!tw::Encode(npc,data))return {};return bytes(data);
}
class Peer:public QObject {
public:
    struct Message{PacketType type{};QByteArray body;};
    QTcpServer listener;QList<QPointer<QTcpSocket>> sockets;QList<Message> received;
    Peer(){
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
    void send(const QByteArray& data){if(!sockets.isEmpty()&&sockets.back()){sockets.back()->write(data);sockets.back()->flush();}}
};
}

class TownTransportTests:public QObject {
    Q_OBJECT
private slots:
    void exactTownHelloHasIndependentTupleAndLifecycle()
    {
        using Handshake=mmo::client::ReleaseHandshake;
        for(const auto protocol:std::array<std::uint32_t,4>{{0,1,2,UINT32_MAX}})
            for(const auto build:std::array<std::uint32_t,8>{{0,1,2,3,4,5,6,UINT32_MAX}}){
                Handshake handshake(TownProfile::DevelopmentTownV1);ClientReleaseRules::HelloBytes hello{};
                QVERIFY(handshake.Begin(100,hello));C2S_ClientHello decoded{};
                QVERIFY(ClientReleaseRules::DecodeHello(hello.data(),hello.size(),decoded));
                QCOMPARE(decoded.releaseProtocolVersion,std::uint32_t(1));QCOMPARE(decoded.clientBuild,std::uint32_t(5));
                const auto result=helloResult(protocol,build);const auto reply=handshake.Receive(result.constData(),std::size_t(result.size()),101);
                const bool accepted=protocol==1&&build==5;
                QCOMPARE(reply==Handshake::Reply::Accepted,accepted);QCOMPARE(handshake.CanAuthenticate(),accepted);
                QCOMPARE(handshake.AcceptedBuild(),accepted?std::uint32_t(5):std::uint32_t(0));
                handshake.Reset();QVERIFY(!handshake.CanAuthenticate());QCOMPARE(handshake.AcceptedBuild(),std::uint32_t(0));
            }
        Handshake handshake(TownProfile::DevelopmentTownV1);ClientReleaseRules::HelloBytes hello{};
        QVERIFY(handshake.Begin(0,hello));auto result=helloResult(1,5);
        QCOMPARE(handshake.Receive(result.constData(),std::size_t(result.size()),5000),Handshake::Reply::TimedOut);
        handshake.Reset();QVERIFY(handshake.Begin(0,hello));
        QCOMPARE(handshake.Receive(result.constData(),std::size_t(result.size()),1),Handshake::Reply::Accepted);
        QCOMPARE(handshake.Receive(result.constData(),std::size_t(result.size()),2),Handshake::Reply::Invalid);
        QVERIFY(!handshake.CanAuthenticate());
        Handshake invalid(static_cast<TownProfile>(255));QVERIFY(!invalid.Begin(0,hello));
    }
    void explicitTownSocketSendsValidatedRequestsAfterAcceptedHello()
    {
        Peer peer;QVERIFY(peer.listener.isListening());WireClient wire(TownProfile::DevelopmentTownV1);wire.setHeartbeatEnabled(false);
        mmo::client::ReleaseHandshake handshake(TownProfile::DevelopmentTownV1);bool began=false;
        wire.connected=[&]{ClientReleaseRules::HelloBytes hello{};began=handshake.Begin(100,hello)&&wire.send(PacketType::C2S_ClientHello,bytes(hello));};
        wire.packet=[&](PacketType type,const QByteArray& data){if(type==PacketType::S2C_HelloResult)handshake.Receive(data.constData(),std::size_t(data.size()),101);};
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_COMPARE(peer.received.size(),1);QVERIFY(began);
        C2S_ClientHello hello{};QVERIFY(ClientReleaseRules::DecodeHello(peer.received.front().body.constData(),std::size_t(peer.received.front().body.size()),hello));QCOMPARE(hello.clientBuild,std::uint32_t(5));
        peer.send(frame(PacketType::S2C_HelloResult,helloResult(1,5)));QTRY_VERIFY(handshake.CanAuthenticate());
        tw::InteractBody interact{};QVERIFY(tw::Encode(tw::Interact{0xfedcba9876543210ULL,1001},interact));
        QVERIFY(wire.send(PacketType::C2S_TownNpcInteract,bytes(interact)));QTRY_COMPARE(peer.received.size(),2);QCOMPARE(peer.received.back().body,bytes(interact));
        auto bad=bytes(interact);bad[0]=char(2);QVERIFY(!wire.send(PacketType::C2S_TownNpcInteract,bad));
        tw::CapabilitiesBody cap{};QVERIFY(tw::Encode(tw::Capabilities{tw::kKnownFeatures},cap));QVERIFY(!wire.send(PacketType::C2S_TownCapabilities,bytes(cap)));
        QVERIFY(!wire.send(static_cast<PacketType>(85),QByteArray(1,char(1))));QVERIFY(!wire.send(PacketType::C2S_TownNpcInteract,QByteArray()));
        QTest::qWait(30);QCOMPARE(peer.received.size(),2);
    }
    void fragmentAndCoalesceTownFramesWithoutRelabelingIngress()
    {
        Peer peer;WireClient wire(TownProfile::DevelopmentTownV1);wire.setHeartbeatEnabled(false);
        QList<PacketType> types;QList<WireClient::IngressContext> contexts;
        wire.packetWithContext=[&](PacketType type,const QByteArray&,WireClient::IngressContext context){types.append(type);contexts.append(context);};
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire.isConnected());QTRY_COMPARE(peer.sockets.size(),1);
        QVERIFY(wire.setWorldEpisode(1));const auto data=frame(PacketType::S2C_TownNpcSpawn,npcBody());QVERIFY(!npcBody().isEmpty());
        peer.send(data.left(3));QTRY_COMPARE(wire.bufferedBytes(),std::size_t(3));QCOMPARE(types.size(),0);
        QVERIFY(wire.setWorldEpisode(2));tw::WalletBody wallet{};QVERIFY(tw::Encode(tw::Wallet{1,{0x100000002ULL,0x200000003ULL}},wallet));
        peer.send(data.mid(3)+frame(PacketType::S2C_TownWallet,bytes(wallet)));QTRY_COMPARE(types.size(),2);
        QCOMPARE(types[0],PacketType::S2C_TownNpcSpawn);QCOMPARE(types[1],PacketType::S2C_TownWallet);
        QCOMPARE(contexts[0].worldEpisode,std::uint64_t(1));QCOMPARE(contexts[1].worldEpisode,std::uint64_t(1));
        QCOMPARE(contexts[0].socketGeneration,wire.socketGeneration());QCOMPARE(wire.bufferedBytes(),std::size_t(0));
    }
    void malformedTownBodyNeverReachesApplicationCallback()
    {
        Peer peer;WireClient wire(TownProfile::DevelopmentTownV1);wire.setHeartbeatEnabled(false);int delivered=0,errors=0;
        wire.packet=[&](PacketType,const QByteArray&){++delivered;};wire.error=[&](const QString&){++errors;};
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire.isConnected());QTRY_COMPARE(peer.sockets.size(),1);
        auto invalid=npcBody();invalid[0]=char(2);peer.send(frame(PacketType::S2C_TownNpcSpawn,invalid));
        QTRY_COMPARE(errors,1);QVERIFY(!wire.isConnected());QCOMPARE(delivered,0);QCOMPARE(wire.bufferedBytes(),std::size_t(0));
    }
    void legacyAndDevelopmentSocketsRefuseTownHeaders()
    {
        for(const bool development:std::array<bool,2>{{false,true}}){
            Peer peer;std::unique_ptr<WireClient> wire;
            if(development)wire=std::make_unique<WireClient>(DevelopmentFeatureProfile::Profile::DevelopmentFeaturesV1);
            else wire=std::make_unique<WireClient>();
            wire->setHeartbeatEnabled(false);int errors=0,delivered=0;wire->error=[&](const QString&){++errors;};wire->packet=[&](PacketType,const QByteArray&){++delivered;};
            wire->open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());QTRY_VERIFY(wire->isConnected());QTRY_COMPARE(peer.sockets.size(),1);
            peer.send(frame(PacketType::S2C_TownNpcSpawn,npcBody()));QTRY_COMPARE(errors,1);QCOMPARE(delivered,0);
            QVERIFY(!wire->isConnected());
        }
    }
    void packetStreamRejectsUnknownOversizeAndBuild2PayloadExtensions()
    {
        for(const auto opcode:std::array<std::uint16_t,8>{{1049,1050,1051,1052,1053,1060,1108,1114}}){
            mmo::client::PacketStream stream(5,TownProfile::DevelopmentTownV1);
            const auto data=frame(static_cast<PacketType>(opcode),QByteArray(25,char(0)));QVERIFY(!stream.Append(data.constData(),std::size_t(data.size())));QVERIFY(stream.Failed());
        }
        for(const auto size:std::array<std::uint32_t,5>{{0,24,26,4247,UINT32_MAX}}){
            mmo::client::PacketStream stream(5,TownProfile::DevelopmentTownV1);const PacketHeader header{PacketType::S2C_TownWallet,size};
            QVERIFY(!stream.Append(reinterpret_cast<const char*>(&header),sizeof header));QCOMPARE(stream.BufferedBytes(),std::size_t(0));
        }
        for(const auto build:std::array<std::uint32_t,5>{{1,2,3,4,6}}){
            mmo::client::PacketStream stream(build,TownProfile::DevelopmentTownV1);const auto data=frame(PacketType::S2C_TownNpcSpawn,npcBody());QVERIFY(!stream.Append(data.constData(),std::size_t(data.size())));
        }
    }
    void boundedVariableShopDecodeAndUnalignedBodies()
    {
        tw::ShopList list;list.npcId=1001;list.contextId=9;list.revision=2;
        tw::Offer offer;offer.itemId=2001;tw::MakeName("Iron Sword",offer.name);offer.itemType=ItemType::Weapon;offer.weaponClass=WeaponClass::OneHandSword;offer.requiredLevel=1;offer.classMask=1;offer.quantityLimit=10;offer.goldPrice=20;offer.currencies=1;
        for(std::uint32_t i=0;i<tw::kMaxOffers;++i){offer.itemId=2001+i;list.offers.push_back(offer);}
        std::vector<std::uint8_t> encoded;QVERIFY(tw::Encode(list,encoded));QCOMPARE(encoded.size(),std::size_t(4246));
        QByteArray unaligned(1,char(0));unaligned+=QByteArray(reinterpret_cast<const char*>(encoded.data()),qsizetype(encoded.size()));
        QVERIFY(mmo::client::TownClientFraming::ValidServerBody(tw::kShopListOpcode,unaligned.constData()+1,encoded.size()));
        mmo::client::PacketStream stream(5,TownProfile::DevelopmentTownV1);const auto data=frame(PacketType::S2C_TownShopList,unaligned.mid(1));QVERIFY(stream.Append(data.constData(),std::size_t(data.size())));
        mmo::client::ServerFrame output;QCOMPARE(stream.Next(output),mmo::client::PacketStream::Result::Ready);
        auto broken=data;broken[qsizetype(sizeof(PacketHeader))+21]=char(63);stream.Clear();QVERIFY(stream.Append(broken.constData(),std::size_t(broken.size())));
        QCOMPARE(stream.Next(output),mmo::client::PacketStream::Result::Invalid);QVERIFY(output.payload.empty());
    }
    void streamCopyMoveRetainsTownProfileAndClearRetiresStickyFailure()
    {
        mmo::client::PacketStream original(5,TownProfile::DevelopmentTownV1);const auto data=frame(PacketType::S2C_TownNpcSpawn,npcBody());
        QVERIFY(original.Append(data.constData(),std::size_t(data.size()/2)));auto copy=original;auto moved=std::move(copy);
        QVERIFY(moved.Append(data.constData()+data.size()/2,std::size_t(data.size()-data.size()/2)));mmo::client::ServerFrame output;
        QCOMPARE(moved.Next(output),mmo::client::PacketStream::Result::Ready);QCOMPARE(output.type,PacketType::S2C_TownNpcSpawn);
        const PacketHeader invalid{static_cast<PacketType>(1110),0};QVERIFY(!moved.Append(reinterpret_cast<const char*>(&invalid),sizeof invalid));moved.Clear();
        QVERIFY(moved.Append(data.constData(),std::size_t(data.size())));QCOMPARE(moved.Next(output),mmo::client::PacketStream::Result::Ready);
    }
};
QTEST_MAIN(TownTransportTests)
#include "qt_town_transport_tests.moc"
