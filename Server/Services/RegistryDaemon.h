#pragma once
// Bounded Registry control daemon. Dedicated listener + fixed worker pool; no
// database calls on the listener and no concurrent use of a channel/backend.
#include "RegistryConnection.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mmo::services {

struct TrustedRegistryPeer {
    uint64_t node = 0;
    ControlRole role = ControlRole::Map;
    RegistryAcl acl;
};

struct RegistryDaemonConfig {
    NodeTlsConfig tls; // expectedPeerNode MUST be zero: the trusted list selects certificate identity
    std::string numericAddress = "127.0.0.1";
    uint16_t port = 0; // zero requests an OS-assigned port (tests)
    std::vector<TrustedRegistryPeer> peers;
    // Called on a worker only. The returned backend owns its DB connection and
    // is reused sequentially by that worker; backend must impose DB timeouts.
    std::function<std::unique_ptr<IRegistryBackend>(std::string&)> backendOpener;
    uint32_t maxWorkers = 4; // 1..16
    uint32_t maxQueued = 16; // 1..256 accepted TLS channels, excluding active workers
    uint32_t maxRequests = 64; // 1..4096 per connection, INCLUDING the prefetched Hello
    // Test seam only (R-35): if set, an idle worker calls it while holding the queue mutex, after its
    // wait condition was found false and immediately before it blocks. Production leaves it empty.
    std::function<void()> testBeforeIdleWait;
};

struct RegistryDaemonStats {
    uint64_t accepted = 0, rejectedQueue = 0;
    uint64_t started = 0, finished = 0, backendFailures = 0;
    uint64_t identityRefusals = 0, protocolRefusals = 0;
    uint32_t active = 0, queued = 0, peakActive = 0, peakQueued = 0;
};

class RegistryDaemon {
public:
    // Returns only after the dedicated listener has completed binding (or
    // failed). Errors are fixed descriptions, never TLS paths/DB credentials.
    static std::unique_ptr<RegistryDaemon> Start(RegistryDaemonConfig config, std::string& error);
    ~RegistryDaemon();
    RegistryDaemon(const RegistryDaemon&) = delete;
    RegistryDaemon& operator=(const RegistryDaemon&) = delete;

    uint16_t BoundPort() const;
    RegistryDaemonStats Stats() const;
    bool IsStopping() const;
    void RequestStop(); // safe from another normal thread; no channel operations
    // One owner calls Stop/destructor. Does not close another thread's channel:
    // workers finish bounded in-progress I/O/DB calls, observe stop, then close.
    // Thus shutdown bounds depend on configured TLS and backend DB timeouts.
    void Stop();

private:
    struct Impl;
    explicit RegistryDaemon(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace mmo::services
