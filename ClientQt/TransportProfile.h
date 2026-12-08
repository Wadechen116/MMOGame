#pragma once

#include <QString>

namespace mmo::qtclient {
// Non-secret connection settings, preserved separately from login credentials.
struct TransportProfile {
    bool tls = false;
    QString caFile;
    QString peerName;
    bool routePreface = false;
    quint64 world = 0,map = 0,region = 0;
};
} // namespace mmo::qtclient
