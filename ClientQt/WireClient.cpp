#include "WireClient.h"
#include "RoutePrefaceCodec.h"

#include <QFile>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSignalBlocker>
#include <limits>

namespace {
// Select before constructing the first SSL socket, certificate or key.
QObject* prepareBackend()
{
#ifdef Q_OS_WIN
    const auto preferred = QStringLiteral("schannel");
#else
    const auto preferred = QStringLiteral("openssl");
#endif
    if (QSslSocket::activeBackend() != preferred && QSslSocket::availableBackends().contains(preferred))
        QSslSocket::setActiveBackend(preferred);
    return nullptr;
}
}


namespace mmo::qtclient {
WireClient::WireClient(QObject* parent)
    : WireClient(DevelopmentFeatureProfile::Profile::Disabled,parent) {}
WireClient::WireClient(DevelopmentFeatureProfile::Profile profile,QObject* parent)
    : WireClient(profile,TownFeatureProfile::Profile::Disabled,TownAdvancedProfile::Profile::Disabled,parent) {}
WireClient::WireClient(TownFeatureProfile::Profile profile,QObject* parent)
    : WireClient(DevelopmentFeatureProfile::Profile::Disabled,profile,TownAdvancedProfile::Profile::Disabled,parent) {}
WireClient::WireClient(TownAdvancedProfile::Profile profile,QObject* parent)
    : WireClient(DevelopmentFeatureProfile::Profile::Disabled,TownFeatureProfile::Profile::Disabled,profile,parent) {}
WireClient::WireClient(DevelopmentFeatureProfile::Profile profile,TownFeatureProfile::Profile townProfile,
                       TownAdvancedProfile::Profile advancedTownProfile,QObject* parent)
    : QObject(parent),socket_(prepareBackend()),
      incoming_(advancedTownProfile != TownAdvancedProfile::Profile::Disabled ?
          mmo::client::PacketStream(TownAdvancedProfile::kClientBuild,advancedTownProfile) : townProfile != TownFeatureProfile::Profile::Disabled ?
          mmo::client::PacketStream(TownFeatureProfile::kClientBuild,townProfile) :
          mmo::client::PacketStream(profile == DevelopmentFeatureProfile::Profile::DevelopmentFeaturesV1 ?
              DevelopmentFeatureProfile::kClientBuild : ClientReleaseRules::kClientBuildId,profile)),
      featureProfile_(profile),townProfile_(townProfile),advancedTownProfile_(advancedTownProfile)
{
    socket_.setReadBufferSize(MaxFrame*2);
    connectTimeout_.setSingleShot(true); connectTimeout_.setInterval(5000);
    heartbeat_.setInterval(5000);
    connect(&connectTimeout_,&QTimer::timeout,this,[this] { fail(tr("Connection timed out.")); });
    connect(&heartbeat_,&QTimer::timeout,this,[this] { if (heartbeatEnabled_) send(PacketType::C2S_Heartbeat,QByteArray(1,'\1')); });
    connect(&socket_,&QTcpSocket::connected,this,[this] {
        if (!tls_) transportReady();
    });
    connect(&socket_,&QSslSocket::encrypted,this,[this] { if (tls_) transportReady(); });
    connect(&socket_,&QSslSocket::sslErrors,this,[this](const QList<QSslError>&) {
        if (!closing_) fail(tr("The server certificate could not be verified."));
    });
    connect(&socket_,&QTcpSocket::disconnected,this,[this] {
        const auto attempt = generation_;
        ready_ = false; awaitingRoute_ = false; routeInput_.clear(); routeRequest_.clear();
        connectTimeout_.stop(); heartbeat_.stop(); clearIngress();
        // SSL backends can still be unwinding their failure handler here.
        // Let it finish before user code can replace this socket's connection.
        QTimer::singleShot(0,this,[this,attempt] {
            if (attempt == generation_ && disconnected) disconnected();
        });
    });
    connect(&socket_,&QTcpSocket::readyRead,this,[this] { read(); });
    connect(&socket_,&QTcpSocket::errorOccurred,this,[this](QAbstractSocket::SocketError code) {
        if (!closing_ && code != QAbstractSocket::RemoteHostClosedError)
            fail(tr("Could not communicate with the server."));
    });
}
WireClient::WireClient(EdinburghOutskirtsProfile::Profile profile,QObject* parent)
    : WireClient(profile==EdinburghOutskirtsProfile::Profile::DevelopmentEdinburghV1 ?
        TownAdvancedProfile::Profile::DevelopmentTownV2 : TownAdvancedProfile::Profile::Disabled,parent)
{ outskirtsProfile_ = profile; }
WireClient::~WireClient()
{ QObject::disconnect(&socket_,nullptr,this,nullptr); socket_.abort(); }
void WireClient::open(const QString& host,quint16 port,const TransportProfile& profile)
{
    gatewayRetryAfterMs_ = 0;
    const bool fresh = advanceGeneration();
    const auto attempt = generation_;
    ready_ = false; closing_ = true; connectTimeout_.stop(); heartbeat_.stop();
    awaitingRoute_ = false; routeInput_.clear(); routeRequest_.clear();
    // A replaced stream must not deliver a stale disconnect into the new login.
    { const QSignalBlocker resetSignals(&socket_); socket_.abort(); }
    if (attempt != generation_) return;
    if (!fresh || (outskirtsProfile_ != EdinburghOutskirtsProfile::Profile::Disabled &&
        !EdinburghOutskirtsProfile::LocalEnabled(outskirtsProfile_,localClientBuild())) ||
        (outskirtsProfile_ == EdinburghOutskirtsProfile::Profile::Disabled && advancedTownProfile_ != TownAdvancedProfile::Profile::Disabled &&
        !TownAdvancedProfile::LocalEnabled(advancedTownProfile_,localClientBuild())) || (townProfile_ != TownFeatureProfile::Profile::Disabled &&
        !TownFeatureProfile::LocalEnabled(townProfile_,localClientBuild())) || (featureProfile_ != DevelopmentFeatureProfile::Profile::Disabled &&
        !DevelopmentFeatureProfile::LocalEnabled(featureProfile_,localClientBuild()))) {
        fail(tr("The local development profile is unavailable.")); return;
    }
    closing_ = false; tls_ = profile.tls;
    if (host.trimmed().isEmpty() || !port ||
        (!tls_ && (!profile.caFile.isEmpty() || !profile.peerName.isEmpty() || profile.routePreface)) ||
        (!profile.routePreface && (profile.world || profile.map || profile.region))) {
        fail(tr("Check the connection settings.")); return;
    }
    if (profile.routePreface) {
        mmo::services::route_preface::RequestRecord record{};
        if (!mmo::services::route_preface::EncodeRequest({profile.world,profile.map,profile.region},record)) {
            fail(tr("Check the Gateway destination.")); return;
        }
        routeRequest_ = QByteArray(reinterpret_cast<const char*>(record.data()),qsizetype(record.size()));
    }
    if (tls_) {
        if (!QSslSocket::supportsSsl() || profile.peerName.trimmed().isEmpty() || profile.caFile.isEmpty()) {
            fail(tr("TLS needs an available backend, a CA file and a server name.")); return;
        }
        QFile ca(profile.caFile);
        if (!ca.open(QIODevice::ReadOnly) || ca.size() <= 0 || ca.size() > MaxFrame) {
            fail(tr("Could not load the TLS CA file.")); return;
        }
        const auto certificates = QSslCertificate::fromData(ca.readAll(),QSsl::Pem);
        if (certificates.isEmpty()) { fail(tr("Could not load the TLS CA file.")); return; }
        auto configuration = QSslConfiguration::defaultConfiguration();
        configuration.setCaCertificates(certificates);
        configuration.setPeerVerifyMode(QSslSocket::VerifyPeer);
        configuration.setProtocol(QSsl::TlsV1_2OrLater);
        socket_.setSslConfiguration(configuration);
        socket_.setPeerVerifyName(profile.peerName.trimmed());
    }
    setupElapsed_.start(); connectTimeout_.start();
    if (tls_) socket_.connectToHostEncrypted(host,port);
    else socket_.connectToHost(host,port);
}
void WireClient::transportReady()
{
    if (awaitingRoute_ || ready_) return;
    if (closing_ || !setupElapsed_.isValid() || setupElapsed_.elapsed() >= connectTimeout_.interval()) {
        if (!closing_) fail(tr("Connection timed out."));
        return;
    }
    if (tls_ && !socket_.isEncrypted()) return;
    if (routeRequest_.isEmpty()) { ready(); return; }
    awaitingRoute_ = true;
    const auto size = routeRequest_.size();
    if (socket_.bytesToWrite()+socket_.encryptedBytesToWrite()+size > MaxFrame || socket_.write(routeRequest_) != size) {
        fail(tr("Could not request the Gateway destination.")); return;
    }
    routeRequest_.clear();
}
void WireClient::ready()
{
    if (closing_ || ready_) return;
    if (!setupElapsed_.isValid() || setupElapsed_.elapsed() >= connectTimeout_.interval()) {
        fail(tr("Connection timed out.")); return;
    }
    if (socket_.state() != QAbstractSocket::ConnectedState || (tls_ && !socket_.isEncrypted())) return;
    ready_ = true; connectTimeout_.stop(); if (heartbeatEnabled_) heartbeat_.start();
    if (connected) connected();
}
void WireClient::close()
{
    gatewayRetryAfterMs_ = 0;
    advanceGeneration();
    awaitingRoute_ = false; routeInput_.clear(); routeRequest_.clear();
    ready_ = false; closing_ = true; connectTimeout_.stop(); heartbeat_.stop();
    socket_.disconnectFromHost();
}
bool WireClient::isConnected() const
{ return !generationExhausted_ && ready_ && !closing_ && socket_.state() == QAbstractSocket::ConnectedState && (!tls_ || socket_.isEncrypted()); }
uint32_t WireClient::localClientBuild() const
{
    return outskirtsProfile_ != EdinburghOutskirtsProfile::Profile::Disabled ? EdinburghOutskirtsProfile::kClientBuild :
        advancedTownProfile_ != TownAdvancedProfile::Profile::Disabled ? TownAdvancedProfile::kClientBuild :
        townProfile_ != TownFeatureProfile::Profile::Disabled ? TownFeatureProfile::kClientBuild :
        featureProfile_ == DevelopmentFeatureProfile::Profile::DevelopmentFeaturesV1 ?
        DevelopmentFeatureProfile::kClientBuild : ClientReleaseRules::kClientBuildId;
}
void WireClient::clearIngress()
{
    incoming_.Clear(); bufferedContext_ = {}; worldEpisode_ = 0;
}
bool WireClient::advanceGeneration()
{
    clearIngress();
    if (generation_ == (std::numeric_limits<uint64_t>::max)()) {
        generationExhausted_ = true;
        return false;
    }
    ++generation_;
    return true;
}
bool WireClient::setWorldEpisode(uint64_t episode)
{
    if (!isConnected() || !episode || episode <= worldEpisode_) return false;
    worldEpisode_ = episode;
    return true;
}
void WireClient::setHeartbeatEnabled(bool enabled)
{
    heartbeatEnabled_ = enabled;
    if (enabled && isConnected()) heartbeat_.start(); else heartbeat_.stop();
}
void WireClient::fail(const QString& message)
{
    advanceGeneration();
    const auto attempt = generation_;
    awaitingRoute_ = false; routeInput_.clear(); routeRequest_.clear();
    ready_ = false; closing_ = true; connectTimeout_.stop(); heartbeat_.stop();
    socket_.abort();
    if (attempt != generation_) return;
    QTimer::singleShot(0,this,[this,attempt,message] {
        if (attempt == generation_ && error) error(message);
    });
}
bool WireClient::send(PacketType type,const QByteArray& payload)
{
    if (!isConnected()) return false;
    auto frame = advancedTownProfile_ != TownAdvancedProfile::Profile::Disabled ?
        mmo::client::EncodeClientFrame(type,payload.constData(),size_t(payload.size()),advancedTownProfile_,TownAdvancedProfile::kClientBuild) :
        townProfile_ != TownFeatureProfile::Profile::Disabled ?
        mmo::client::EncodeClientFrame(type,payload.constData(),size_t(payload.size()),townProfile_,localClientBuild()) :
        featureProfile_ == DevelopmentFeatureProfile::Profile::Disabled ?
        mmo::client::EncodeClientFrame(type,payload.constData(),size_t(payload.size())) :
        mmo::client::EncodeClientFrame(type,payload.constData(),size_t(payload.size()),featureProfile_,localClientBuild());
    if (!frame) return false;
    mmo::client::EraseOnExit wipe(frame->data(),type == PacketType::C2S_ClaimTransfer ? frame->size() : 0);
    const auto size = qsizetype(frame->size());
    if (socket_.bytesToWrite()+socket_.encryptedBytesToWrite()+size > MaxFrame) {
        fail(tr("The connection is busy. Please reconnect.")); return false;
    }
    if (socket_.write(frame->data(),size) != size) { fail(tr("Could not send to the server.")); return false; }
    return true;
}
void WireClient::read()
{
    if (awaitingRoute_) {
        namespace route = mmo::services::route_preface;
        const auto attempt = generation_;
        routeInput_.append(socket_.read(qsizetype(route::ResultBytes)-routeInput_.size()));
        if (routeInput_.size() < qsizetype(route::ResultBytes)) return;
        route::Result result;
        if (!route::DecodeResultExact(routeInput_.constData(),size_t(routeInput_.size()),result)) {
            fail(tr("The Gateway sent an invalid route response.")); return;
        }
        if (result.status != route::Status::Ok) {
            gatewayRetryAfterMs_ = result.status == route::Status::RetryLater ? result.retryAfterMs : 0;
            fail(tr("The Gateway destination is unavailable. Please reconnect.")); return;
        }
        awaitingRoute_ = false; routeInput_.clear(); ready();
        if (attempt != generation_) return;
    }
    if (!isConnected()) return;
    auto received = socket_.readAll();
    mmo::client::EraseOnExit wipeReceived(received.data(),size_t(received.size()));
    // A conservative batch stamp also covers a partial frame completed by a
    // later read. Newer bytes may inherit an older stamp and be ignored by the
    // optional probe consumer; old bytes can never inherit a newer world.
    if (!received.isEmpty() && !incoming_.BufferedBytes())
        bufferedContext_ = {generation_,worldEpisode_};
    if (!incoming_.Append(received.constData(),size_t(received.size()))) {
        fail(tr("The server sent invalid or excessive data.")); return;
    }
    while (isConnected()) {
        mmo::client::ServerFrame frame;
        const auto ingress = bufferedContext_;
        const auto result = incoming_.Next(frame);
        if (result == mmo::client::PacketStream::Result::Pending) return;
        if (result == mmo::client::PacketStream::Result::Invalid) {
            fail(tr("The server sent an unsupported packet.")); return;
        }
        if (!incoming_.BufferedBytes()) bufferedContext_ = {};
        mmo::client::EraseOnExit wipeFrame(frame.payload.data(),frame.type == PacketType::S2C_MapTransfer ? frame.payload.size() : 0);
        QByteArray body(frame.payload.data(),qsizetype(frame.payload.size()));
        mmo::client::EraseOnExit wipeBody(body.data(),frame.type == PacketType::S2C_MapTransfer ? size_t(body.size()) : 0);
        const auto attempt = generation_;
        if (packetWithContext) packetWithContext(frame.type,body,ingress);
        else if (packet) packet(frame.type,body);
        if (attempt != generation_ || !isConnected()) return;
    }
}
} // namespace mmo::qtclient
