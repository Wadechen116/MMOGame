#include "WireClient.h"
#include "RoutePrefaceCodec.h"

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
#include <QTemporaryFile>
#include <QtTest>

#include <cstring>
#include <utility>

using namespace mmo::qtclient;
namespace {
constexpr int OperationWaitMs = 3000;
constexpr char LoginPassword[] = "TLS_FIXTURE_PASSWORD";

C2S_Login Login()
{
    C2S_Login value{};
    constexpr char name[] = "QtTlsFixture";
    std::memcpy(value.username,name,sizeof name);
    std::memcpy(value.password,LoginPassword,sizeof LoginPassword);
    return value;
}
QByteArray ClientLoginFrame()
{
    const auto login = Login();
    const PacketHeader header{PacketType::C2S_Login,uint32_t(sizeof login)};
    QByteArray bytes(reinterpret_cast<const char*>(&header),qsizetype(sizeof header));
    bytes.append(reinterpret_cast<const char*>(&login),qsizetype(sizeof login));
    return bytes;
}
QByteArray ServerFrame(uint32_t identifier)
{
    const PacketHeader header{PacketType::S2C_PlayerLeave,uint32_t(sizeof identifier)};
    QByteArray bytes(reinterpret_cast<const char*>(&header),qsizetype(sizeof header));
    bytes.append(reinterpret_cast<const char*>(&identifier),qsizetype(sizeof identifier));
    return bytes;
}
QByteArray ReadBounded(const QString& name)
{
    QFile file(name);
    if (!file.open(QIODevice::ReadOnly) || file.size() <= 0 || file.size() > 1024*1024) return {};
    return file.readAll();
}
enum class Mode { Tls,PlainReply,PlainStall,PlainProtocol };

// One event-loop owner for the local listener and its sockets. No GUI, native
// executable, global trust-store installation or external service is involved.
class Listener final : public QTcpServer {
public:
    Listener(Mode mode,QSslConfiguration configuration,QByteArray reply = ServerFrame(1))
        : mode_(mode),configuration_(std::move(configuration)),reply_(std::move(reply)) {}
    ~Listener() override
    {
        for (const auto& socket : sockets_) if (socket) {
            QObject::disconnect(socket.data(),nullptr,this,nullptr);
            socket->abort();
        }
    }

    int accepted = 0;
    qsizetype applicationBytes = 0,rawBytes = 0;
    bool encrypted = false,applicationReceived = false,plaintextLoginSeen = false,credentialSetupError = false;

protected:
    void incomingConnection(qintptr descriptor) override
    {
        ++accepted;
        if (mode_ == Mode::Tls) {
            auto* socket = new QSslSocket(this);
            sockets_.append(socket);
            socket->setReadBufferSize(4096);
            socket->setSslConfiguration(configuration_);
            QObject::connect(socket,&QSslSocket::encrypted,this,[this] { encrypted = true; });
            QObject::connect(socket,&QTcpSocket::errorOccurred,this,[this](QAbstractSocket::SocketError error) {
                if (error == QAbstractSocket::SslInvalidUserDataError || error == QAbstractSocket::SslInternalError)
                    credentialSetupError = true;
            });
            QObject::connect(socket,&QTcpSocket::readyRead,this,[this,socket] {
                const auto bytes = socket->readAll();
                if (!socket->isEncrypted() && !bytes.isEmpty()) plaintextLoginSeen = true;
                applicationBytes += bytes.size();
                ReceiveApplication(socket,bytes);
            });
            if (!socket->setSocketDescriptor(descriptor)) { credentialSetupError = true; return; }
            socket->startServerEncryption();
        } else {
            auto* socket = new QTcpSocket(this);
            sockets_.append(socket);
            socket->setReadBufferSize(16384);
            QObject::connect(socket,&QTcpSocket::readyRead,this,[this,socket] {
                const auto bytes = socket->readAll();
                rawBytes += bytes.size();
                if (mode_ == Mode::PlainProtocol) {
                    applicationBytes += bytes.size();
                    ReceiveApplication(socket,bytes);
                } else {
                    raw_.append(bytes);
                    if (raw_.contains(LoginPassword)) plaintextLoginSeen = true;
                    if (raw_.size() > 16384) socket->abort();
                }
            });
            if (!socket->setSocketDescriptor(descriptor)) { credentialSetupError = true; return; }
            if (mode_ == Mode::PlainReply) socket->write("NOT_A_TLS_SERVER\n");
        }
    }

private:
    void ReceiveApplication(QTcpSocket* socket,const QByteArray& bytes)
    {
        application_.append(bytes);
        if (application_.size() > 4096) { socket->abort(); return; }
        if (!applicationReceived && application_ == ClientLoginFrame()) {
            applicationReceived = true;
            socket->write(reply_);
        }
    }
    Mode mode_;
    QSslConfiguration configuration_;
    QByteArray reply_,raw_,application_;
    QList<QPointer<QTcpSocket>> sockets_;
};
// Counts route setup separately from player packets. All state belongs to this
// event loop; tests explicitly control when a route result may be written.
class PrefaceListener final : public QTcpServer {
public:
    explicit PrefaceListener(QSslConfiguration configuration) : configuration_(std::move(configuration)) {}
    ~PrefaceListener() override {
        for (const auto& socket : sockets_) if (socket) {
            QObject::disconnect(socket.data(),nullptr,this,nullptr); socket->abort();
        }
    }
    int accepted = 0, selections = 0;
    bool encrypted = false, validSelection = false, setupError = false, loginSeen = false;
    bool playerBeforeApproval = false, approved = false;
    qsizetype applicationBytes = 0;
    mmo::services::route_preface::Selection selection;
    QByteArray application,routeBytes;
    void Reply(const QByteArray& bytes,bool approval = false) {
        approved = approved || approval;
        if (!sockets_.isEmpty() && sockets_.front()) sockets_.front()->write(bytes);
    }
protected:
    void incomingConnection(qintptr descriptor) override {
        ++accepted;
        auto* socket = new QSslSocket(this); sockets_.append(socket);
        socket->setReadBufferSize(4096); socket->setSslConfiguration(configuration_);
        QObject::connect(socket,&QSslSocket::encrypted,this,[this] { encrypted = true; });
        QObject::connect(socket,&QTcpSocket::errorOccurred,this,[this](QAbstractSocket::SocketError error) {
            if (error == QAbstractSocket::SslInvalidUserDataError || error == QAbstractSocket::SslInternalError) setupError = true;
        });
        QObject::connect(socket,&QTcpSocket::readyRead,this,[this,socket] {
            auto bytes = socket->readAll();
            namespace route = mmo::services::route_preface;
            if (routeBytes.size() < qsizetype(route::RequestBytes)) {
                const auto needed = qsizetype(route::RequestBytes)-routeBytes.size();
                const auto count = qMin(needed,bytes.size());
                routeBytes.append(bytes.constData(),count); bytes.remove(0,count);
                if (routeBytes.size() == qsizetype(route::RequestBytes)) {
                    validSelection = route::DecodeRequestExact(routeBytes.constData(),size_t(routeBytes.size()),selection);
                    ++selections;
                }
            }
            if (!bytes.isEmpty()) {
                if (!approved) playerBeforeApproval = true;
                applicationBytes += bytes.size(); application.append(bytes);
                loginSeen = application == ClientLoginFrame();
                if (application.size() > 4096) socket->abort();
            }
        });
        if (!socket->setSocketDescriptor(descriptor)) { setupError = true; return; }
        socket->startServerEncryption();
    }
private:
    QSslConfiguration configuration_;
    QList<QPointer<QSslSocket>> sockets_;
};
QByteArray RouteResult(mmo::services::route_preface::Status status,uint32_t delay = 0)
{
    mmo::services::route_preface::ResultRecord bytes{};
    if (!mmo::services::route_preface::EncodeResult({status,delay},bytes)) return {};
    return QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()));
}

}

class TlsTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        const auto directory = qEnvironmentVariable("MMO_QT_TLS_FIXTURE_DIR");
        if (directory.isEmpty()) QSKIP("MMO_QT_TLS_FIXTURE_DIR is unset; real Qt TLS fixtures are required.");
        fixture_ = QDir(directory);
        // main selected the backend through WireClient before this test object
        // (and its QSslConfiguration member) was constructed.
        QVERIFY2(QSslSocket::supportsSsl(),"Qt TLS backend is unavailable.");
#ifdef Q_OS_WIN
        QCOMPARE(QSslSocket::activeBackend(),QStringLiteral("schannel"));
#endif
        trustedCa_ = fixture_.filePath(QStringLiteral("ca.crt"));
        untrustedCa_ = fixture_.filePath(QStringLiteral("untrusted-ca.crt"));
        const auto authorities = QSslCertificate::fromData(ReadBounded(trustedCa_),QSsl::Pem);
        const auto unrelated = QSslCertificate::fromData(ReadBounded(untrustedCa_),QSsl::Pem);
        auto chain = QSslCertificate::fromData(ReadBounded(fixture_.filePath(QStringLiteral("node1.crt"))),QSsl::Pem);
        const QSslKey key(ReadBounded(fixture_.filePath(QStringLiteral("node1.key"))),QSsl::Rsa,QSsl::Pem,QSsl::PrivateKey);
        QVERIFY2(!authorities.isEmpty() && !unrelated.isEmpty(),"Both trusted and unrelated test CA files are required.");
        QVERIFY2(authorities.front().digest() != unrelated.front().digest(),"The two CA fixtures must be different.");
        QVERIFY2(!chain.isEmpty() && !key.isNull() && key.algorithm() == QSsl::Rsa,"RSA server fixtures are missing or invalid.");
        QVERIFY2(chain.front().publicKey().algorithm() == QSsl::Rsa,"Server certificate must use the RSA fixture key type.");
        const auto now = QDateTime::currentDateTimeUtc();
        const auto validNow = [&now](const QSslCertificate& certificate) {
            return certificate.effectiveDate().isValid() && certificate.expiryDate().isValid() &&
                certificate.effectiveDate() <= now && now < certificate.expiryDate();
        };
        for (const auto& certificate : authorities)
            QVERIFY2(validNow(certificate),"Trusted TLS test CA is expired or not yet valid; generate fresh fixtures.");
        for (const auto& certificate : unrelated)
            QVERIFY2(validNow(certificate),"Unrelated TLS test CA is expired or not yet valid; generate fresh fixtures.");
        for (const auto& certificate : chain)
            QVERIFY2(validNow(certificate),"TLS server test certificate is expired or not yet valid; generate fresh fixtures.");
        chain.append(authorities);
        serverConfiguration_ = QSslConfiguration::defaultConfiguration();
        serverConfiguration_.setProtocol(QSsl::TlsV1_2OrLater);
        serverConfiguration_.setPeerVerifyMode(QSslSocket::VerifyNone);
        serverConfiguration_.setCaCertificates(authorities);
        serverConfiguration_.setLocalCertificateChain(chain);
        serverConfiguration_.setPrivateKey(key);
        QVERIFY2(emptyCa_.open(),"Could not prepare an owned empty CA fixture.");
        emptyCa_.close();
    }

    void trustedPeerSendsAndReceivesPackets()
    {
        WireClient wire;
        Listener server(Mode::Tls,serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0,packets = 0;
        bool readyInsideCallback = false,sent = false;
        wire.connected = [&] { ++ready; readyInsideCallback = wire.isConnected(); sent = wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType type,const QByteArray& body) {
            if (type == PacketType::S2C_PlayerLeave && body.size() == qsizetype(sizeof(uint32_t))) {
                uint32_t id = 0; std::memcpy(&id,body.constData(),sizeof id);
                if (id == 1) ++packets;
            }
        };
        QVERIFY(!wire.send(PacketType::C2S_Login,Login()));
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),Profile());
        QVERIFY(!wire.isConnected()); QVERIFY(!wire.send(PacketType::C2S_Login,Login()));
        QTRY_COMPARE_WITH_TIMEOUT(packets,1,OperationWaitMs);
        QCOMPARE(ready,1); QCOMPARE(errors,0); QVERIFY(readyInsideCallback && sent);
        QVERIFY(wire.isConnected() && server.encrypted && server.applicationReceived);
        QCOMPARE(server.applicationBytes,qsizetype(ClientLoginFrame().size()));
        QCOMPARE(server.accepted,1); QVERIFY(!server.plaintextLoginSeen && !server.credentialSetupError);
        wire.close();
    }

    void rejectedPeer_data()
    {
        QTest::addColumn<bool>("wrongName");
        QTest::newRow("wrong_peer_name") << true;
        QTest::newRow("untrusted_issuer") << false;
    }
    void rejectedPeer()
    {
        QFETCH(bool,wrongName);
        WireClient wire;
        Listener server(Mode::Tls,serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0,packets = 0;
        wire.connected = [&] { ++ready; wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType,const QByteArray&) { ++packets; };
        auto profile = Profile();
        if (wrongName) profile.peerName = QStringLiteral("wrong.mmo.internal"); else profile.caFile = untrustedCa_;
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),profile);
        QVERIFY(!wire.send(PacketType::C2S_Login,Login()));
        QTRY_VERIFY_WITH_TIMEOUT(errors > 0,OperationWaitMs);
        QTest::qWait(60);
        QCOMPARE(errors,1); QCOMPARE(ready,0); QCOMPARE(packets,0); QCOMPARE(server.accepted,1);
        QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
        QVERIFY(!server.applicationReceived && server.applicationBytes == 0 && !server.plaintextLoginSeen);
        QVERIFY(!server.credentialSetupError);
    }

    void plaintextResponseDoesNotReceiveCredentials()
    {
        WireClient wire;
        Listener server(Mode::PlainReply,serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0;
        wire.connected = [&] { ++ready; wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),Profile());
        QVERIFY(!wire.send(PacketType::C2S_Login,Login()));
        QTRY_VERIFY_WITH_TIMEOUT(errors > 0,OperationWaitMs);
        QTest::qWait(60);
        QCOMPARE(errors,1); QCOMPARE(ready,0); QCOMPARE(server.accepted,1);
        QVERIFY(!server.plaintextLoginSeen && !server.applicationReceived && !wire.isConnected());
    }

    void stalledHandshakeKeepsTheWholeSetupDeadline()
    {
        WireClient wire;
        Listener server(Mode::PlainStall,serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0;
        wire.connected = [&] { ++ready; wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        QElapsedTimer elapsed; elapsed.start();
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),Profile());
        QTRY_COMPARE_WITH_TIMEOUT(server.accepted,1,OperationWaitMs);
        QTRY_VERIFY_WITH_TIMEOUT(server.rawBytes > 0,OperationWaitMs);
        QCOMPARE(ready,0); QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
        QTRY_VERIFY_WITH_TIMEOUT(errors > 0,6500);
        QVERIFY2(elapsed.elapsed() >= 4000 && elapsed.elapsed() < 6500,"TLS setup timer was cancelled at TCP connect or missed its bounded deadline.");
        QCOMPARE(errors,1); QCOMPARE(ready,0); QCOMPARE(server.accepted,1);
        QVERIFY(!wire.isConnected() && !server.plaintextLoginSeen && !server.applicationReceived);
    }

    void invalidProfiles_data()
    {
        QTest::addColumn<bool>("tls"); QTest::addColumn<QString>("ca"); QTest::addColumn<QString>("peer");
        QTest::addColumn<bool>("emptyHost"); QTest::addColumn<bool>("zeroPort");
        const auto name = QStringLiteral("node1.mmo.internal");
        QTest::newRow("tls_without_ca") << true << QString() << name << false << false;
        QTest::newRow("tls_without_name") << true << trustedCa_ << QString() << false << false;
        QTest::newRow("tls_whitespace_name") << true << trustedCa_ << QStringLiteral("   ") << false << false;
        QTest::newRow("tls_missing_ca_file") << true << fixture_.filePath(QStringLiteral("absent-ca.crt")) << name << false << false;
        QTest::newRow("tls_empty_ca_file") << true << emptyCa_.fileName() << name << false << false;
        QTest::newRow("plain_with_ca") << false << trustedCa_ << QString() << false << false;
        QTest::newRow("plain_with_peer") << false << QString() << name << false << false;
        QTest::newRow("empty_host") << true << trustedCa_ << name << true << false;
        QTest::newRow("zero_port") << true << trustedCa_ << name << false << true;
    }
    void invalidProfiles()
    {
        QFETCH(bool,tls); QFETCH(QString,ca); QFETCH(QString,peer); QFETCH(bool,emptyHost); QFETCH(bool,zeroPort);
        WireClient wire;
        Listener server(Mode::PlainStall,serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0;
        wire.connected = [&] { ++ready; };
        wire.error = [&](const QString&) { ++errors; };
        const TransportProfile profile{tls,ca,peer};
        wire.open(emptyHost ? QString() : QStringLiteral("127.0.0.1"),zeroPort ? quint16(0) : server.serverPort(),profile);
        QTest::qWait(40);
        QCOMPARE(errors,1); QCOMPARE(ready,0); QCOMPARE(server.accepted,0);
        QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
    }

    void packetCallbackReconnectTlsToPlainDropsOldBuffer()
    {
        WireClient wire;
        const auto oldReply = ServerFrame(1)+ServerFrame(2)+ServerFrame(99).left(3);
        Listener oldServer(Mode::Tls,serverConfiguration_,oldReply);
        Listener newServer(Mode::PlainProtocol,serverConfiguration_,ServerFrame(3));
        QVERIFY(oldServer.listen(QHostAddress::LocalHost,0)); QVERIFY(newServer.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0;
        QList<uint32_t> packets;
        bool switched = false,sendFailed = false;
        wire.connected = [&] { ++ready; if (!wire.send(PacketType::C2S_Login,Login())) sendFailed = true; };
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType type,const QByteArray& body) {
            if (type != PacketType::S2C_PlayerLeave || body.size() != qsizetype(sizeof(uint32_t))) { sendFailed = true; return; }
            uint32_t id = 0; std::memcpy(&id,body.constData(),sizeof id); packets.append(id);
            if (id == 1 && !switched) {
                switched = true;
                wire.open(QStringLiteral("127.0.0.1"),newServer.serverPort());
            }
        };
        wire.open(QStringLiteral("127.0.0.1"),oldServer.serverPort(),Profile());
        QTRY_VERIFY_WITH_TIMEOUT(packets.contains(3),OperationWaitMs);
        QTest::qWait(60);
        QCOMPARE(ready,2); QCOMPARE(errors,0); QVERIFY(!sendFailed && switched && wire.isConnected());
        QCOMPARE(packets,QList<uint32_t>({1,3}));
        QVERIFY(oldServer.encrypted && oldServer.applicationReceived && newServer.applicationReceived);
        QCOMPARE(oldServer.accepted,1); QCOMPARE(newServer.accepted,1);
        wire.close();
    }

    void tlsFailureDisconnectedCallbackReconnectDoesNotPoisonNewStream()
    {
        WireClient wire;
        Listener rejectedServer(Mode::Tls,serverConfiguration_);
        Listener newServer(Mode::PlainProtocol,serverConfiguration_,ServerFrame(3));
        QVERIFY(rejectedServer.listen(QHostAddress::LocalHost,0)); QVERIFY(newServer.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0,disconnected = 0,packets = 0;
        bool switched = false,sendFailed = false;
        wire.connected = [&] { ++ready; if (!wire.send(PacketType::C2S_Login,Login())) sendFailed = true; };
        wire.error = [&](const QString&) { ++errors; };
        wire.disconnected = [&] {
            ++disconnected;
            if (!switched) { switched = true; wire.open(QStringLiteral("127.0.0.1"),newServer.serverPort()); }
        };
        wire.packet = [&](PacketType type,const QByteArray& body) {
            uint32_t id = 0;
            if (body.size() == qsizetype(sizeof id)) std::memcpy(&id,body.constData(),sizeof id);
            if (type == PacketType::S2C_PlayerLeave && id == 3) ++packets;
            else sendFailed = true;
        };
        auto rejected = Profile(); rejected.peerName = QStringLiteral("wrong.mmo.internal");
        wire.open(QStringLiteral("127.0.0.1"),rejectedServer.serverPort(),rejected);
        QTRY_COMPARE_WITH_TIMEOUT(packets,1,OperationWaitMs);
        QTest::qWait(60);
        QCOMPARE(ready,1); QCOMPARE(disconnected,1); QCOMPARE(errors,0);
        QVERIFY(switched && !sendFailed && wire.isConnected());
        QVERIFY(newServer.applicationReceived && !rejectedServer.applicationReceived);
        QCOMPARE(rejectedServer.applicationBytes,qsizetype(0));
        wire.disconnected = {}; wire.close();
    }

    void routePrefaceTrustedFragmentedOkPreservesCoalescedFrame()
    {
        WireClient wire; PrefaceListener server(serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0,packets = 0; bool sent = false;
        wire.connected = [&] { ++ready; sent = wire.isConnected() && wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType type,const QByteArray& body) {
            uint32_t id = 0; if (body.size() == qsizetype(sizeof id)) std::memcpy(&id,body.constData(),sizeof id);
            if (type == PacketType::S2C_PlayerLeave && id == 7) ++packets;
        };
        auto profile = PrefaceProfile();
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),profile);
        QTRY_COMPARE_WITH_TIMEOUT(server.selections,1,OperationWaitMs);
        QVERIFY(server.encrypted && server.validSelection && !server.setupError);
        QCOMPARE(server.selection.world,uint64_t(profile.world)); QCOMPARE(server.selection.map,uint64_t(profile.map));
        QCOMPARE(server.selection.region,uint64_t(profile.region));
        QCOMPARE(server.routeBytes.size(),qsizetype(mmo::services::route_preface::RequestBytes));
        QCOMPARE(ready,0); QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
        QCOMPARE(server.applicationBytes,qsizetype(0));
        const auto response = RouteResult(mmo::services::route_preface::Status::Ok);
        QCOMPARE(response.size(),qsizetype(12)); server.Reply(response.left(5));
        QTest::qWait(60);
        QCOMPARE(ready,0); QCOMPARE(errors,0); QCOMPARE(server.applicationBytes,qsizetype(0));
        QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
        server.Reply(response.mid(5)+ServerFrame(7),true);
        QTRY_COMPARE_WITH_TIMEOUT(packets,1,OperationWaitMs);
        QTRY_VERIFY_WITH_TIMEOUT(server.loginSeen,OperationWaitMs);
        QCOMPARE(ready,1); QCOMPARE(errors,0); QCOMPARE(server.accepted,1);
        QVERIFY(sent && wire.isConnected() && !server.playerBeforeApproval);
        QCOMPARE(server.application,ClientLoginFrame()); wire.close();
    }

    void routePrefaceRejectedResult_data()
    {
        QTest::addColumn<QByteArray>("response");
        using Status = mmo::services::route_preface::Status;
        QTest::newRow("refused") << RouteResult(Status::Refused);
        QTest::newRow("retry_later") << RouteResult(Status::RetryLater,1000);
        auto invalid = RouteResult(Status::Ok); invalid[8] = char(1);
        QTest::newRow("invalid_ok_delay") << invalid;
        invalid = RouteResult(Status::Ok); invalid[6] = char(99);
        QTest::newRow("unknown_status") << invalid;
        invalid = RouteResult(Status::Ok); invalid[0] = 'X';
        QTest::newRow("invalid_magic") << invalid;
    }
    void routePrefaceRejectedResult()
    {
        QFETCH(QByteArray,response);
        WireClient wire; PrefaceListener server(serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0,packets = 0;
        wire.connected = [&] { ++ready; wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType,const QByteArray&) { ++packets; };
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),PrefaceProfile());
        QTRY_COMPARE_WITH_TIMEOUT(server.selections,1,OperationWaitMs);
        QVERIFY(server.validSelection && server.encrypted);
        server.Reply(response+ServerFrame(99));
        QTRY_COMPARE_WITH_TIMEOUT(errors,1,OperationWaitMs); QTest::qWait(80);
        QCOMPARE(ready,0); QCOMPARE(packets,0); QCOMPARE(errors,1); QCOMPARE(server.accepted,1);
        QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
        QCOMPARE(server.applicationBytes,qsizetype(0));
        QVERIFY(!server.playerBeforeApproval && !server.loginSeen && !server.setupError);
    }

    void stalledRoutePrefaceKeepsTheWholeSetupDeadline()
    {
        WireClient wire; PrefaceListener server(serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0;
        wire.connected = [&] { ++ready; wire.send(PacketType::C2S_Login,Login()); };
        wire.error = [&](const QString&) { ++errors; };
        QElapsedTimer elapsed; elapsed.start();
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),PrefaceProfile());
        QTRY_COMPARE_WITH_TIMEOUT(server.selections,1,OperationWaitMs);
        QVERIFY(server.encrypted && server.validSelection);
        server.Reply(RouteResult(mmo::services::route_preface::Status::Ok).left(11));
        QTest::qWait(60); QCOMPARE(ready,0); QVERIFY(!wire.isConnected());
        QVERIFY(!wire.send(PacketType::C2S_Login,Login()));
        QTRY_COMPARE_WITH_TIMEOUT(errors,1,6500);
        QVERIFY2(elapsed.elapsed() >= 4000 && elapsed.elapsed() < 6500,"Whole setup deadline was cancelled/reset after TLS encryption or partial route result.");
        QCOMPARE(ready,0); QCOMPARE(errors,1); QCOMPARE(server.accepted,1);
        QCOMPARE(server.applicationBytes,qsizetype(0)); QVERIFY(!server.loginSeen && !server.playerBeforeApproval);
    }

    void routePrefaceConnectedCallbackReconnectDropsOldResultTail()
    {
        WireClient wire; PrefaceListener oldServer(serverConfiguration_);
        Listener newServer(Mode::PlainProtocol,serverConfiguration_,ServerFrame(3));
        QVERIFY(oldServer.listen(QHostAddress::LocalHost,0)); QVERIFY(newServer.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0; bool switched = false,sendFailed = false;
        QList<uint32_t> packets;
        wire.connected = [&] {
            ++ready;
            if (!switched) {
                switched = true; wire.open(QStringLiteral("127.0.0.1"),newServer.serverPort());
            } else if (!wire.send(PacketType::C2S_Login,Login())) sendFailed = true;
        };
        wire.error = [&](const QString&) { ++errors; };
        wire.packet = [&](PacketType type,const QByteArray& body) {
            if (type != PacketType::S2C_PlayerLeave || body.size() != qsizetype(sizeof(uint32_t))) { sendFailed = true; return; }
            uint32_t id = 0; std::memcpy(&id,body.constData(),sizeof id); packets.append(id);
        };
        wire.open(QStringLiteral("127.0.0.1"),oldServer.serverPort(),PrefaceProfile());
        QTRY_COMPARE_WITH_TIMEOUT(oldServer.selections,1,OperationWaitMs);
        oldServer.Reply(RouteResult(mmo::services::route_preface::Status::Ok)+ServerFrame(1)+ServerFrame(2).left(3),true);
        QTRY_VERIFY_WITH_TIMEOUT(packets.contains(3),OperationWaitMs); QTest::qWait(60);
        QCOMPARE(packets,QList<uint32_t>({3})); QCOMPARE(ready,2); QCOMPARE(errors,0);
        QVERIFY(switched && !sendFailed && wire.isConnected() && newServer.applicationReceived);
        QCOMPARE(oldServer.applicationBytes,qsizetype(0));
        QCOMPARE(oldServer.accepted,1); QCOMPARE(newServer.accepted,1); wire.close();
    }

    void invalidRouteProfiles_data()
    {
        QTest::addColumn<int>("mode");
        QTest::newRow("preface_without_tls") << 0;
        QTest::newRow("zero_map") << 1;
        QTest::newRow("map_above_65535") << 2;
        QTest::newRow("world_above_signed_id") << 3;
        QTest::newRow("zero_region") << 4;
        QTest::newRow("selection_without_preface") << 5;
    }
    void invalidRouteProfiles()
    {
        QFETCH(int,mode);
        WireClient wire; PrefaceListener server(serverConfiguration_);
        QVERIFY(server.listen(QHostAddress::LocalHost,0));
        int ready = 0,errors = 0;
        wire.connected = [&] { ++ready; }; wire.error = [&](const QString&) { ++errors; };
        auto profile = PrefaceProfile();
        switch (mode) {
        case 0: profile.tls = false; profile.caFile.clear(); profile.peerName.clear(); break;
        case 1: profile.map = 0; break;
        case 2: profile.map = 65536; break;
        case 3: profile.world = quint64(1) << 63; break;
        case 4: profile.region = 0; break;
        case 5: profile.routePreface = false; break;
        }
        wire.open(QStringLiteral("127.0.0.1"),server.serverPort(),profile);
        QTest::qWait(60);
        QCOMPARE(errors,1); QCOMPARE(ready,0); QCOMPARE(server.accepted,0);
        QVERIFY(!wire.isConnected() && !wire.send(PacketType::C2S_Login,Login()));
    }

private:
    TransportProfile PrefaceProfile() const {
        auto profile = Profile(); profile.routePreface = true;
        profile.world = Q_UINT64_C(0x0102030405060708); profile.map = 0x1234;
        profile.region = Q_UINT64_C(0x1122334455667788); return profile;
    }
    TransportProfile Profile() const { return {true,trustedCa_,QStringLiteral("node1.mmo.internal")}; }
    QDir fixture_;
    QString trustedCa_,untrustedCa_;
    QSslConfiguration serverConfiguration_;
    QTemporaryFile emptyCa_;
};

int main(int argc,char** argv)
{
    QCoreApplication app(argc,argv);
    WireClient backendSelection;
    TlsTests tests;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tests,argc,argv);
}
#include "qt_tls_tests.moc"
