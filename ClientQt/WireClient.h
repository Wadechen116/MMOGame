#pragma once

#include "PacketStream.h"
#include <EdinburghOutskirtsProfile.h>
#include "TransportProfile.h"
#include <QByteArray>
#include <QObject>
#include <QSslSocket>
#include <QElapsedTimer>
#include <QTimer>
#include <functional>

namespace mmo::qtclient {
// All socket operations and callbacks run on the Qt event-loop thread.
class WireClient : public QObject {
public:
    struct IngressContext {
        uint64_t socketGeneration = 0;
        uint64_t worldEpisode = 0;
    };
    explicit WireClient(QObject* parent = nullptr);
    explicit WireClient(DevelopmentFeatureProfile::Profile profile,QObject* parent = nullptr);
    explicit WireClient(TownFeatureProfile::Profile profile,QObject* parent = nullptr);
    explicit WireClient(TownAdvancedProfile::Profile profile,QObject* parent = nullptr);
    explicit WireClient(EdinburghOutskirtsProfile::Profile profile,QObject* parent = nullptr);
    ~WireClient() override;
    void open(const QString& host, quint16 port,const TransportProfile& profile = {});
    void close();
    bool isConnected() const;
    uint64_t socketGeneration() const { return generation_; }
    uint64_t worldEpisode() const { return worldEpisode_; }
    size_t bufferedBytes() const { return incoming_.BufferedBytes(); }
    // Host-owned world identity. Changing it does not relabel or discard bytes
    // already captured from this socket. Only a fresh socket can restart at 1.
    bool setWorldEpisode(uint64_t episode);
    void setHeartbeatEnabled(bool enabled);
    quint32 gatewayRetryAfterMs() const { return gatewayRetryAfterMs_; }
    bool send(PacketType type,const QByteArray& payload = {});
    template<class T> bool send(PacketType type,const T& payload)
    {
        QByteArray bytes(reinterpret_cast<const char*>(&payload),sizeof payload);
        mmo::client::EraseOnExit wipe(bytes.data(),type == PacketType::C2S_ClaimTransfer ? size_t(bytes.size()) : 0);
        return send(type,bytes);
    }
    std::function<void()> connected, disconnected;
    std::function<void(const QString&)> error;
    std::function<void(PacketType,const QByteArray&)> packet;
    // Preferred over packet when installed; the context belongs to byte ingress,
    // not the later application callback. There is exactly one packet dispatch.
    std::function<void(PacketType,const QByteArray&,IngressContext)> packetWithContext;
    static constexpr qsizetype MaxFrame = qsizetype(mmo::client::PacketStream::MaxBody);
private:
    WireClient(DevelopmentFeatureProfile::Profile profile,TownFeatureProfile::Profile townProfile,
               TownAdvancedProfile::Profile advancedTownProfile,QObject* parent);
    void read();
    void fail(const QString& message);
    void ready();
    void transportReady();
    bool advanceGeneration();
    void clearIngress();
    uint32_t localClientBuild() const;
    QSslSocket socket_;
    QTimer connectTimeout_, heartbeat_;
    mmo::client::PacketStream incoming_;
    DevelopmentFeatureProfile::Profile featureProfile_ = DevelopmentFeatureProfile::Profile::Disabled;
    TownFeatureProfile::Profile townProfile_ = TownFeatureProfile::Profile::Disabled;
    TownAdvancedProfile::Profile advancedTownProfile_ = TownAdvancedProfile::Profile::Disabled;
    EdinburghOutskirtsProfile::Profile outskirtsProfile_ = EdinburghOutskirtsProfile::Profile::Disabled;
    IngressContext bufferedContext_{};
    QElapsedTimer setupElapsed_;
    uint64_t generation_ = 0;
    uint64_t worldEpisode_ = 0;
    bool generationExhausted_ = false;
    quint32 gatewayRetryAfterMs_ = 0;
    bool tls_ = false,ready_ = false;
    bool awaitingRoute_ = false;
    QByteArray routeRequest_,routeInput_;
    bool closing_ = false;
    bool heartbeatEnabled_ = true;
};
} // namespace mmo::qtclient
