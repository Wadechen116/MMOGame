#pragma once

// Game-facing API stays stable while both transports run the same core/tests.
#ifdef MMO_USE_ASIO
#include "AsioNetworkManager.h"
using NetworkSession = AsioNetworkSession;
using NetworkManager = AsioNetworkManager;
#else
#include "LegacyNetworkManager.h"
#endif
