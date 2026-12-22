#pragma once
#include "ClientReleaseRules.h"
#include <cstddef>
#include <cstdint>
#include <limits>

namespace mmo::client {
// Connection-local state only. This gate never authenticates an account itself.
class ReleaseHandshake {
public:
    enum class State { Idle, Awaiting, Accepted, Rejected, Failed };
    enum class Reply { Accepted, UpdateRequired, Malformed, Invalid, TimedOut };
    static constexpr uint64_t TimeoutMs = 5000;

    void Reset() { state_=State::Idle; started_=deadline_=0; acceptedBuild_=0; }
    bool Begin(uint64_t now,ClientReleaseRules::HelloBytes& bytes)
    {
        bytes={};
        if (state_!=State::Idle) return false;
        if (now>(std::numeric_limits<uint64_t>::max)()-TimeoutMs ||
            !ClientReleaseRules::EncodeHello(ClientReleaseRules::Hello(),bytes)) {
            state_=State::Failed; return false;
        }
        started_=now; deadline_=now+TimeoutMs; state_=State::Awaiting; return true;
    }
    bool Expire(uint64_t now)
    {
        if (state_!=State::Awaiting || (now>=started_ && now<deadline_)) return false;
        state_=State::Failed; return true;
    }
    Reply Receive(const void* bytes,std::size_t size,uint64_t now)
    {
        if (state_!=State::Awaiting) { state_=State::Failed; return Reply::Invalid; }
        if (Expire(now)) return Reply::TimedOut;
        S2C_HelloResult result{};
        if (!ClientReleaseRules::DecodeResult(bytes,size,result)) { state_=State::Failed; return Reply::Invalid; }
        if (result.result==uint8_t(ClientHelloResultCode::UpdateRequired)) { state_=State::Rejected; return Reply::UpdateRequired; }
        if (result.result==uint8_t(ClientHelloResultCode::Malformed)) { state_=State::Rejected; return Reply::Malformed; }
        if (result.serverReleaseProtocolVersion!=ClientReleaseRules::kReleaseProtocolVersion ||
            result.requiredClientBuild!=ClientReleaseRules::kClientBuildId) {
            state_=State::Failed; return Reply::Invalid;
        }
        acceptedBuild_=result.requiredClientBuild; state_=State::Accepted; return Reply::Accepted;
    }
    bool CanAuthenticate() const { return state_==State::Accepted; }
    uint32_t AcceptedBuild() const { return CanAuthenticate() ? acceptedBuild_ : 0; }
    State Current() const { return state_; }
private:
    State state_=State::Idle;
    uint64_t started_=0,deadline_=0;
    uint32_t acceptedBuild_=0;
};
} // namespace mmo::client
