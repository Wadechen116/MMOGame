#include "WireClient.h"
#include <ClientFeatureCapabilities.h>
#include <ServerProbeWire.h>
#include <QPointer>
#include <QTcpServer>
#include <QtTest>
#include <cstring>
#include <limits>
#include <memory>

using namespace mmo::qtclient;
using Profile = DevelopmentFeatureProfile::Profile;

namespace {
QByteArray frame(PacketType type,const QByteArray& body)
{
    const PacketHeader header{type,uint32_t(body.size())};
    return QByteArray(reinterpret_cast<const char*>(&header),sizeof header)+body;
}
QByteArray probe(uint64_t nonce=0x0807060504030201ULL,uint32_t seq=0x0c0b0a09U)
{
    ServerProbeWire::Bytes bytes{};
    if (!ServerProbeWire::EncodePing({nonce,seq},bytes)) return {};
    return QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()));
}
class Peer : public QObject {
public:
    struct Received { PacketType type{}; QByteArray body; };
    QTcpServer listener;
    QList<QPointer<QTcpSocket>> sockets;
    QList<Received> received;
    Peer()
    {
        listener.listen(QHostAddress::LocalHost,0);
        connect(&listener,&QTcpServer::newConnection,this,[this] {
            QPointer<QTcpSocket> socket=listener.nextPendingConnection();
            sockets.append(socket);
            auto input=std::make_shared<QByteArray>();
            connect(socket,&QTcpSocket::readyRead,this,[this,socket,input] {
                if (!socket) return;
                *input+=socket->readAll();
                while (input->size()>=qsizetype(sizeof(PacketHeader))) {
                    PacketHeader header{}; std::memcpy(&header,input->constData(),sizeof header);
                    if (header.size>4096) { socket->abort(); return; }
                    if (input->size()<qsizetype(sizeof header)+header.size) return;
                    received.append({header.type,input->mid(sizeof header,header.size)});
                    input->remove(0,qsizetype(sizeof header)+header.size);
                }
            });
        });
    }
    void send(const QByteArray& bytes,qsizetype connection=-1)
    {
        if (connection<0) connection=sockets.size()-1;
        if (connection>=0 && connection<sockets.size() && sockets.at(connection)) {
            sockets.at(connection)->write(bytes);
            sockets.at(connection)->flush();
        }
    }
    void send(PacketType type,const QByteArray& body)
    { send(frame(type,body)); }
};
}

class DevelopmentWireTests : public QObject {
    Q_OBJECT
private slots:
    void explicitProfileSendAndReceive()
    {
        Peer peer; QVERIFY(peer.listener.isListening());
        WireClient wire(Profile::DevelopmentFeaturesV1); wire.setHeartbeatEnabled(false);
        int connected=0,legacy=0; QList<WireClient::IngressContext> contexts; QList<QByteArray> bodies;
        wire.connected=[&] { ++connected; };
        wire.packet=[&](PacketType,const QByteArray&) { ++legacy; };
        wire.packetWithContext=[&](PacketType type,const QByteArray& body,WireClient::IngressContext context) {
            QCOMPARE(uint16_t(type),uint16_t(1060)); contexts.append(context); bodies.append(body);
        };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_COMPARE(connected,1); QTRY_COMPARE(peer.sockets.size(),1);
        QVERIFY(wire.socketGeneration()!=0); QCOMPARE(wire.worldEpisode(),uint64_t(0));
        QVERIFY(wire.setWorldEpisode(7));
        ClientFeatureCapabilities::Body cap{};
        QVERIFY(ClientFeatureCapabilities::Encode({ClientFeatureCapabilities::ServerProbeRtt},cap));
        const QByteArray declaration(reinterpret_cast<const char*>(cap.data()),qsizetype(cap.size()));
        const auto challenge=probe();
        QVERIFY(wire.send(static_cast<PacketType>(55),declaration));
        QVERIFY(wire.send(static_cast<PacketType>(59),challenge));
        QTRY_COMPARE(peer.received.size(),2);
        QCOMPARE(uint16_t(peer.received.at(0).type),uint16_t(55)); QCOMPARE(peer.received.at(0).body,declaration);
        QCOMPARE(uint16_t(peer.received.at(1).type),uint16_t(59)); QCOMPARE(peer.received.at(1).body,challenge);
        QVERIFY(!wire.send(static_cast<PacketType>(55),QByteArray(5,'\xff')));
        QVERIFY(!wire.send(static_cast<PacketType>(59),QByteArray(12,'\0')));
        QVERIFY(!wire.send(static_cast<PacketType>(59),challenge.left(11)));
        peer.send(static_cast<PacketType>(1060),challenge);
        QTRY_COMPARE(contexts.size(),1); QCOMPARE(bodies.front(),challenge); QCOMPARE(legacy,0);
        QCOMPARE(contexts.front().socketGeneration,wire.socketGeneration());
        QCOMPARE(contexts.front().worldEpisode,uint64_t(7));
        QCOMPARE(wire.bufferedBytes(),size_t(0));
        wire.close();
    }
    void defaultProfileRemainsLegacy()
    {
        Peer peer; WireClient wire; wire.setHeartbeatEnabled(false);
        int packets=0,errors=0;
        wire.packet=[&](PacketType type,const QByteArray& body) {
            QCOMPARE(type,PacketType::S2C_HeartbeatAck); QCOMPARE(body,QByteArray(1,'\1')); ++packets;
        };
        wire.error=[&](const QString&) { ++errors; };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_VERIFY(wire.isConnected()); QTRY_COMPARE(peer.sockets.size(),1);
        QVERIFY(!wire.send(static_cast<PacketType>(55),QByteArray(5,'\0')));
        QVERIFY(!wire.send(static_cast<PacketType>(59),probe()));
        QVERIFY(wire.send(PacketType::C2S_Heartbeat,QByteArray(1,'\1')));
        QTRY_COMPARE(peer.received.size(),1);
        peer.send(PacketType::S2C_HeartbeatAck,QByteArray(1,'\1')); QTRY_COMPARE(packets,1);
        peer.send(static_cast<PacketType>(1060),probe());
        QTRY_VERIFY(!wire.isConnected()); QTRY_COMPARE(errors,1); QCOMPARE(packets,1);
        wire.close();
    }
    void unknownProfileNeverConnects()
    {
        Peer peer; WireClient wire(static_cast<Profile>(255)); int errors=0,connected=0;
        wire.error=[&](const QString&) { ++errors; }; wire.connected=[&] { ++connected; };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_COMPARE(errors,1); QCOMPARE(connected,0); QVERIFY(!wire.isConnected());
        QCOMPARE(peer.sockets.size(),0); QVERIFY(!wire.setWorldEpisode(1)); wire.close();
    }
    void fragmentKeepsOriginalWorld()
    {
        Peer peer; WireClient wire(Profile::DevelopmentFeaturesV1); wire.setHeartbeatEnabled(false);
        QList<WireClient::IngressContext> contexts;
        wire.packetWithContext=[&](PacketType,const QByteArray&,WireClient::IngressContext context) { contexts.append(context); };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_VERIFY(wire.isConnected()); QTRY_COMPARE(peer.sockets.size(),1);
        QVERIFY(wire.setWorldEpisode(10)); const auto generation=wire.socketGeneration();
        const auto bytes=frame(static_cast<PacketType>(1060),probe());
        const auto split=qsizetype(sizeof(PacketHeader)+1);
        peer.send(bytes.left(split)); QTRY_COMPARE(wire.bufferedBytes(),size_t(split));
        QCOMPARE(contexts.size(),0); QVERIFY(wire.setWorldEpisode(11));
        peer.send(bytes.mid(split)); QTRY_COMPARE(contexts.size(),1);
        QCOMPARE(contexts.at(0).socketGeneration,generation); QCOMPARE(contexts.at(0).worldEpisode,uint64_t(10));
        QCOMPARE(wire.bufferedBytes(),size_t(0));
        peer.send(bytes); QTRY_COMPARE(contexts.size(),2);
        QCOMPARE(contexts.at(1).worldEpisode,uint64_t(11)); wire.close();
    }
    void coalescedWorldChangeDoesNotRelabel()
    {
        Peer peer; WireClient wire(Profile::DevelopmentFeaturesV1); wire.setHeartbeatEnabled(false);
        QList<PacketType> types; QList<WireClient::IngressContext> contexts;
        wire.packetWithContext=[&](PacketType type,const QByteArray&,WireClient::IngressContext context) {
            types.append(type); contexts.append(context);
            if (type==PacketType::S2C_HeartbeatAck) QVERIFY(wire.setWorldEpisode(2));
        };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_VERIFY(wire.isConnected()); QTRY_COMPARE(peer.sockets.size(),1); QVERIFY(wire.setWorldEpisode(1));
        peer.send(frame(PacketType::S2C_HeartbeatAck,QByteArray(1,'\1'))+frame(static_cast<PacketType>(1060),probe()));
        QTRY_COMPARE(types.size(),2); QCOMPARE(types.at(0),PacketType::S2C_HeartbeatAck);
        QCOMPARE(contexts.at(0).worldEpisode,uint64_t(1)); QCOMPARE(contexts.at(1).worldEpisode,uint64_t(1));
        peer.send(static_cast<PacketType>(1060),probe()); QTRY_COMPARE(types.size(),3);
        QCOMPARE(contexts.at(2).worldEpisode,uint64_t(2)); wire.close();
    }
    void callbackReconnectDropsOldBatch()
    {
        Peer peer; WireClient wire(Profile::DevelopmentFeaturesV1); wire.setHeartbeatEnabled(false);
        int connections=0; QList<WireClient::IngressContext> contexts;
        wire.connected=[&] { ++connections; QVERIFY(wire.setWorldEpisode(1)); };
        wire.packetWithContext=[&](PacketType,const QByteArray&,WireClient::IngressContext context) {
            contexts.append(context);
            if (contexts.size()==1) wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_COMPARE(connections,1); QTRY_COMPARE(peer.sockets.size(),1);
        const auto firstGeneration=wire.socketGeneration();
        peer.send(frame(PacketType::S2C_HeartbeatAck,QByteArray(1,'\1'))+frame(static_cast<PacketType>(1060),probe()));
        QTRY_COMPARE(connections,2); QTRY_COMPARE(peer.sockets.size(),2); QCOMPARE(contexts.size(),1);
        QVERIFY(wire.socketGeneration()>firstGeneration); QCOMPARE(wire.worldEpisode(),uint64_t(1));
        peer.send(static_cast<PacketType>(1060),probe()); QTRY_COMPARE(contexts.size(),2);
        QCOMPARE(contexts.at(0).socketGeneration,firstGeneration);
        QCOMPARE(contexts.at(1).socketGeneration,wire.socketGeneration()); wire.close();
    }
    void worldEpochNeverRewinds()
    {
        Peer peer; WireClient wire(Profile::DevelopmentFeaturesV1); wire.setHeartbeatEnabled(false);
        QVERIFY(!wire.setWorldEpisode(1));
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_VERIFY(wire.isConnected()); QTRY_COMPARE(peer.sockets.size(),1);
        QVERIFY(!wire.setWorldEpisode(0)); QVERIFY(wire.setWorldEpisode(2));
        QVERIFY(!wire.setWorldEpisode(2)); QVERIFY(!wire.setWorldEpisode(1));
        QCOMPARE(wire.worldEpisode(),uint64_t(2));
        QVERIFY(wire.setWorldEpisode((std::numeric_limits<uint64_t>::max)()));
        QVERIFY(!wire.setWorldEpisode(1));
        const auto before=wire.socketGeneration(); wire.close();
        QVERIFY(wire.socketGeneration()>before); QCOMPARE(wire.worldEpisode(),uint64_t(0));
        QVERIFY(!wire.setWorldEpisode(3));
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_VERIFY(wire.isConnected()); QVERIFY(wire.setWorldEpisode(1)); wire.close();
    }
    void oversizedProbeRejectedAtHeader_data()
    {
        QTest::addColumn<quint32>("size");
        QTest::newRow("zero")<<quint32(0); QTest::newRow("short")<<quint32(11);
        QTest::newRow("long")<<quint32(13); QTest::newRow("max")<<(std::numeric_limits<quint32>::max)();
    }
    void oversizedProbeRejectedAtHeader()
    {
        QFETCH(quint32,size); Peer peer; WireClient wire(Profile::DevelopmentFeaturesV1);
        wire.setHeartbeatEnabled(false); int errors=0,packets=0;
        wire.error=[&](const QString&) { ++errors; };
        wire.packetWithContext=[&](PacketType,const QByteArray&,WireClient::IngressContext) { ++packets; };
        wire.open(QStringLiteral("127.0.0.1"),peer.listener.serverPort());
        QTRY_VERIFY(wire.isConnected()); QTRY_COMPARE(peer.sockets.size(),1);
        const PacketHeader header{static_cast<PacketType>(1060),size};
        peer.send(QByteArray(reinterpret_cast<const char*>(&header),sizeof header));
        QTRY_COMPARE(errors,1); QVERIFY(!wire.isConnected()); QCOMPARE(packets,0);
        QCOMPARE(wire.bufferedBytes(),size_t(0)); wire.close();
    }
};
QTEST_GUILESS_MAIN(DevelopmentWireTests)
#include "qt_development_wire_tests.moc"
