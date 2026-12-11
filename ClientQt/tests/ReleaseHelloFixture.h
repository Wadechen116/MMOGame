#pragma once
#include <ClientReleaseRules.h>
#include <QByteArray>
#include <QTcpSocket>

namespace mmo::qtclient::test {
// Gameplay fixtures accept the current release. Admission failures are tested
// separately by qt_release_hello_tests without this automatic reply.
inline bool ReplyReleaseHello(QTcpSocket* socket,PacketType type,const QByteArray& body)
{
    if (type!=PacketType::C2S_ClientHello) return false;
    C2S_ClientHello hello{};
    if (!ClientReleaseRules::DecodeHello(body.constData(),std::size_t(body.size()),hello)) {
        socket->disconnectFromHost(); return true;
    }
    const auto result=ClientReleaseRules::ResultFor(hello);
    ClientReleaseRules::ResultBytes bytes{};
    if (!ClientReleaseRules::EncodeResult(result,bytes)) { socket->disconnectFromHost(); return true; }
    const PacketHeader header{PacketType::S2C_HelloResult,uint32_t(bytes.size())};
    QByteArray frame(reinterpret_cast<const char*>(&header),sizeof header);
    frame.append(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size()));
    socket->write(frame);
    if (result.result!=uint8_t(ClientHelloResultCode::Ok)) socket->disconnectFromHost();
    return true;
}
}
