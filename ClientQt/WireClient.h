#pragma once

#include "PacketStream.h"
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
    explicit WireClient(QObject* parent = nullptr);
    ~WireClient() override;
    void open(const QString& host, quint16 port,const TransportProfile& profile = {});
    void close();
    bool isConnected() const;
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
    static constexpr qsizetype MaxFrame = qsizetype(mmo::client::PacketStream::MaxBody);
private:
    void read();
    void fail(const QString& message);
    void ready();
    void transportReady();
    QSslSocket socket_;
    QTimer connectTimeout_, heartbeat_;
    mmo::client::PacketStream incoming_;
    QElapsedTimer setupElapsed_;
    uint64_t generation_ = 0;
    quint32 gatewayRetryAfterMs_ = 0;
    bool tls_ = false,ready_ = false;
    bool awaitingRoute_ = false;
    QByteArray routeRequest_,routeInput_;
    bool closing_ = false;
    bool heartbeatEnabled_ = true;
};
} // namespace mmo::qtclient
