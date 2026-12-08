#pragma once
// Registration gate of a Map process (owner: Claude lane).
//
// A Map process registers with the Registry BEFORE it takes any authority:
//   1. --boot-id must be nonzero when a registrar is configured (else exit 2).
//   2. Register(node, boot, advertised endpoint, capacity) -- registration is ready=false -- with bounded retry: RetryLater / transport failure (exception) is retried
//      every retryDelayMs until waitMs has passed (then exit 5); Refused -> exit 4 immediately.
//   3. Only after Ok are the stores opened with StoreOptions::requireRegistration = ON (region + character lease
//      Acquire/Renew are then refused in the DB for any boot that is not the node's active registration), the
//      region lease is acquired and players are accepted. The registered boot is used for BOTH lease kinds.
//   4. Heartbeat on a dedicated worker thread (never the tick). Refused -> fail-stop; RetryLater / transport
//      failure for longer than failAfterMs since the last Ok -> fail-stop (the Registry would consider the node
//      stale). The tick thread polls ShouldFailStop and fail-stops exactly like a lost region lease (exit 4).
//   5. Readiness is NOT a registrar call (path A): after region recovery AND the player listener is bound, the Map
//      publishes its region ready proof through the DAL (WorldService::PostReadyProof, Registry engine validation,
//      bound to the registrationEpoch returned by Register). Not routable until it succeeds; NotOwner/StaleEpoch ->
//      fail-stop. Standalone: no proof.
// Without a registrar the process is standalone: enforcement OFF, boot = --boot-id or random.
#include "StoreFactory.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

namespace mmo::core {

enum class RegStatus { Ok, RetryLater, Refused };
struct RegResult {
    RegStatus status = RegStatus::RetryLater;
    std::string detail;
    uint64_t registrationEpoch = 0;  // Register Ok: the epoch of this registration (ready proof binds to it)
    std::optional<uint64_t> freshnessReferenceMs = std::nullopt; // original request start, local steady-clock milliseconds
};

// Advertised player endpoint: explicit numeric IPv4/IPv6 (never 0.0.0.0, ::, empty) + the bound player port.
struct RegistrarEndpoint {
    std::string ip;
    uint16_t port = 0;
};
bool UsableAdvertiseIp(const std::string& ip);

// Implemented by the Registry control client (not part of this lane). Calls may block; they are made from the
// startup thread (Register) and from the heartbeat worker (Heartbeat), never concurrently.
struct IMapRegistrar {
    virtual ~IMapRegistrar() = default;
    virtual RegResult Register(uint64_t node, uint64_t boot, const RegistrarEndpoint& advertised, uint32_t capacity) = 0;
    virtual RegResult RegisterWithBudget(uint64_t node, uint64_t boot, const RegistrarEndpoint& advertised,
                                         uint32_t capacity, uint32_t remainingMs)
    { (void)remainingMs; return Register(node, boot, advertised, capacity); }
    virtual RegResult Heartbeat() = 0;
};

constexpr int kExitBadArguments = 2;
constexpr int kExitRegistrationRefused = 4;
constexpr int kExitRegistryUnreachable = 5;
constexpr uint64_t kMaxBootId = 0x7fffffffffffffffULL;  // stored bit-cast in signed 64-bit columns

// Injectable time source for the startup retry loop (tests use a fake one).
struct GateClock {
    std::function<uint64_t()> nowMs;
    std::function<void(uint32_t)> sleepMs;
};
GateClock SteadyGateClock();

struct StartupRegistration {
    int exitCode = 0;              // 0 = proceed; else kExit* above
    bool registered = false;       // false = standalone
    uint64_t registrationEpoch = 0;   // from Register Ok
    std::optional<uint64_t> freshnessReferenceMs = std::nullopt; // conservative successful Register request start
    uint64_t boot = 0;             // boot id used for region AND character leases
    store::StoreOptions storeOptions;  // requireRegistration == registered
    int attempts = 0;
    std::string detail;
};

struct StartupParams {
    uint64_t node = 0;
    uint64_t bootId = 0;           // 0 = random (standalone only)
    RegistrarEndpoint advertised;  // validated: UsableAdvertiseIp + port != 0 (else exit 2)
    uint32_t capacity = 0;
    uint32_t waitMs = 30000;       // total Register retry budget
    uint32_t retryDelayMs = 500;
};

// registrar == nullptr -> standalone (never fails). Otherwise the decision described in the header comment.
StartupRegistration RegisterAtStartup(IMapRegistrar* registrar, const StartupParams& p, const GateClock& clock);

enum class HeartbeatVerdict { Healthy, Degraded, FailStop };
// status: result of the latest Heartbeat; lastOkMs: time of the last Ok (or of the successful Register).
HeartbeatVerdict DecideHeartbeat(RegStatus status, uint64_t lastOkMs, uint64_t nowMs, uint32_t failAfterMs);

// Heartbeat worker. Start() after a successful Register; the tick thread polls ShouldFailStop (cheap, lock-free
// except for the reason text). A Heartbeat call that hangs is caught by the staleness check in ShouldFailStop.
class RegistrationHeartbeat {
public:
    struct Config {
        std::shared_ptr<IMapRegistrar> registrar;
        uint32_t intervalMs = 3000;
        uint32_t failAfterMs = 9000;
        std::optional<uint64_t> initialReferenceMs = std::nullopt; // hand off StartupRegistration freshness; absent uses construction time
        uint32_t retryIntervalMs = 500; // RetryLater waits min(intervalMs, retryIntervalMs), never a busy loop
    };
    static std::unique_ptr<RegistrationHeartbeat> Start(const Config& cfg);
    ~RegistrationHeartbeat();
    RegistrationHeartbeat(const RegistrationHeartbeat&) = delete;
    RegistrationHeartbeat& operator=(const RegistrationHeartbeat&) = delete;

    // True once the registration must be considered lost; `why` gets the reason. Sticky.
    bool ShouldFailStop(std::string& why);
    void Stop();  // joins the worker; idempotent

    // Health for the authority snapshot; any thread, lock-free. deadlineMs is the fail-stop cutoff (conservative
    // last-Ok freshness reference + failAfterMs) converted to the mmo::platform::NowMs() domain; failed = sticky
    // fail-stop already decided (Refused / stale). Does not itself decide staleness (ShouldFailStop does).
    struct Health {
        bool failed = false;
        uint64_t deadlineMs = 0;  // platform::NowMs() domain; 0 if already past
    };
    Health GetHealth() const;
    // Pure conversion (tested): a deadline in the steady-ms domain -> platform domain, sampled at (platformNow,
    // steadyNow) where steadyNow was read AFTER platformNow (conservative). Past deadline -> platformNow.
    static uint64_t ToPlatformDeadline(uint64_t steadyDeadline, uint64_t platformNow, uint64_t steadyNow);

private:
    explicit RegistrationHeartbeat(const Config& cfg);
    void Run();
    void SetFailStop(const std::string& why);
    static uint64_t NowMs();

    Config cfg_;
    std::atomic<uint64_t> lastOkMs_{0};
    std::atomic<bool> failStop_{false};
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::string reason_;
    std::thread worker_;
};

} // namespace mmo::core
