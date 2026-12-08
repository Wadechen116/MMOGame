#pragma once
#include <PortalRules.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

namespace mmo::client {
inline void WipeTransferBytes(void* memory,std::size_t size) noexcept
{
    auto* bytes = static_cast<volatile uint8_t*>(memory);
    while (size--) *bytes++ = 0;
}
// One volatile handoff, one attempt and one absolute budget. This object never
// supplies randomness, transport authority, persistence or account credentials.
class Transfer {
public:
    enum class Phase { Idle, Connecting, Claiming, Finalizing, AwaitWorld };
    Transfer() = default;
    Transfer(const Transfer&) = delete;
    Transfer& operator=(const Transfer&) = delete;
    ~Transfer() { Clear(); }
    bool Start(const S2C_MapTransfer& handoff,const std::array<uint8_t,16>& attempt,uint64_t now) {
        Clear();
        if (!PortalRules::Valid(handoff) || std::all_of(attempt.begin(),attempt.end(),[](uint8_t b){return b==0;})) return false;
        const auto duration = std::min<uint64_t>(30000,handoff.remainingMs);
        if (now > (std::numeric_limits<uint64_t>::max)()-duration) return false;
        std::copy_n(handoff.ticket,ticket_.size(),ticket_.begin());
        std::copy_n(handoff.transferId,transferId_.size(),transferId_.begin()); attempt_ = attempt;
        world = handoff.world; map = handoff.map; region = handoff.region;
        deadline_ = now+duration; phase_ = Phase::Connecting; return true;
    }
    void Clear() noexcept {
        WipeTransferBytes(ticket_.data(),ticket_.size()); WipeTransferBytes(attempt_.data(),attempt_.size());
        WipeTransferBytes(transferId_.data(),transferId_.size());
        phase_ = Phase::Idle; deadline_ = retryAt_ = 0; targetSession_ = 0; entered_ = finalizeSent_ = false;
        world = region = 0; map = 0;
    }
    bool Active() const { return phase_ != Phase::Idle; }
    bool Live(uint64_t now) const { return Active() && now < deadline_; }
    Phase State() const { return phase_; }
    uint64_t Deadline() const { return deadline_; }
    uint64_t RetryAt() const { return retryAt_; }
    uint32_t TargetSession() const { return targetSession_; }
    bool Claim(C2S_ClaimTransfer& output,uint64_t now) {
        if (!Live(now) || (phase_ != Phase::Connecting && phase_ != Phase::Claiming)) return false;
        std::copy(ticket_.begin(),ticket_.end(),output.ticket); std::copy(attempt_.begin(),attempt_.end(),output.attemptId);
        phase_ = Phase::Claiming; retryAt_ = 0; return true;
    }
    bool Correlated(const S2C_TransferResult& result) const {
        return PortalRules::Valid(result) && std::equal(attempt_.begin(),attempt_.end(),result.attemptId);
    }
    bool RetryCorrelated(const S2C_TransferResult& result) const {
        return Correlated(result) && (!PortalRules::Nonzero(result.transferId) ||
            std::equal(transferId_.begin(),transferId_.end(),result.transferId));
    }
    bool Claimed(const S2C_TransferResult& result,uint64_t now) {
        if (!Live(now) || !Correlated(result) || result.status != uint16_t(TransferStatus::Claimed) ||
            !std::equal(transferId_.begin(),transferId_.end(),result.transferId)) return false;
        if (phase_ == Phase::Finalizing || phase_ == Phase::AwaitWorld)
            return result.sessionId == targetSession_; // same-stream duplicate
        if (phase_ != Phase::Claiming) return false;
        targetSession_ = result.sessionId; phase_ = Phase::Finalizing;
        WipeTransferBytes(ticket_.data(),ticket_.size()); retryAt_ = 0; return true;
    }
    bool Finalize(C2S_FinalizeTransfer& output,uint64_t now) {
        if (!Live(now) || phase_ != Phase::Finalizing) return false;
        std::copy(transferId_.begin(),transferId_.end(),output.transferId);
        std::copy(attempt_.begin(),attempt_.end(),output.attemptId); retryAt_ = 0; finalizeSent_ = true; return true;
    }
    bool Complete(const S2C_TransferResult& result,uint64_t now) {
        if (!Live(now) || !finalizeSent_ || (phase_ != Phase::Finalizing && phase_ != Phase::AwaitWorld) || !Correlated(result) ||
            result.status != uint16_t(TransferStatus::Complete) || result.sessionId != targetSession_ ||
            !std::equal(transferId_.begin(),transferId_.end(),result.transferId)) return false;
        phase_ = Phase::AwaitWorld; retryAt_ = 0; return true;
    }
    bool Entered(uint32_t session,uint64_t now) {
        if (!Live(now) || phase_ != Phase::AwaitWorld || session != targetSession_ || entered_) return false;
        entered_ = true; return true;
    }
    bool Retry(uint32_t delay,uint64_t now) {
        if (!Live(now)) return false;
        const auto wait = std::clamp<uint64_t>(delay,500,2000);
        if (deadline_-now <= wait) return false;
        retryAt_ = now+wait; return true;
    }
    uint64_t world = 0,region = 0;
    uint32_t map = 0;
private:
    std::array<uint8_t,32> ticket_{};
    std::array<uint8_t,16> attempt_{},transferId_{};
    Phase phase_ = Phase::Idle;
    uint64_t deadline_ = 0,retryAt_ = 0;
    uint32_t targetSession_ = 0;
    bool entered_ = false,finalizeSent_ = false;
};
} // namespace mmo::client
