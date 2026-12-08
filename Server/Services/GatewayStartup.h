#pragma once
#include <cstdint>

namespace mmo::services {
// A first ready observation must arrive before the startup budget expires.
// Once admitted, route outages are handled by the control source, not startup.
class GatewayStartup {
public:
    enum class State { Pending, Ready, TimedOut };
    explicit GatewayStartup(uint64_t waitMs) : waitMs_(waitMs) {}
    State Observe(bool ready, uint64_t elapsedMs)
    {
        if (state_ == State::Pending) {
            if (elapsedMs >= waitMs_) state_ = State::TimedOut;
            else if (ready) state_ = State::Ready;
        }
        return state_;
    }
private:
    uint64_t waitMs_;
    State state_ = State::Pending;
};
} // namespace mmo::services
