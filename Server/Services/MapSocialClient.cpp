#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio/ip/address.hpp>
#include "MapSocialClient.h"
#include <chrono>
#include <limits>

namespace mmo::services {
namespace {
bool Same(const SocialAck& a,const SocialAck& b)
{
    return a.world == b.world && a.recipient == b.recipient && a.recipientLeaseEpoch == b.recipientLeaseEpoch &&
        a.server == b.server && a.recipientSequence == b.recipientSequence;
}
class Client final : public IMapSocialClient {
public:
    explicit Client(MapSocialClientConfig config) : config_(std::move(config))
    {
        asio::error_code error;
        const auto address = asio::ip::make_address(config_.numericAddress,error);
        if (error || address.is_unspecified() || address.is_multicast() || !config_.port ||
            !config_.tls.localNode || !config_.tls.localBoot || !config_.tls.expectedPeerNode ||
            !config_.expectedPeerBoot || !config_.requestNamespaceHi || !config_.rpcTimeoutMs || config_.rpcTimeoutMs > 60000 ||
            !config_.tls.timeoutMs || config_.tls.timeoutMs > 60000 || config_.tls.caFile.empty() ||
            config_.tls.certificateFile.empty() || config_.tls.privateKeyFile.empty())
            throw std::invalid_argument("invalid Map social client configuration");
    }
    SocialReceipt Publish(const SocialPublish& request) override
    {
        const auto value = Call<SocialReceipt>(request);
        if (value && value->world == request.world && value->sender == request.sender && value->client == request.client) return *value;
        Close(); return {SocialStatus::RetryLater,request.world,request.sender,request.client,std::nullopt,std::nullopt};
    }
    SocialPollResult Poll(const SocialPoll& request) override
    {
        const auto value = Call<SocialPollResult>(request);
        if (value && value->poll.world == request.world && value->poll.recipient == request.recipient &&
            value->poll.recipientLeaseEpoch == request.recipientLeaseEpoch) return *value;
        Close(); return {SocialStatus::RetryLater,request,std::nullopt};
    }
    SocialAcceptResult Accept(const SocialAccept& request) override
    {
        const auto& d = request.delivery;
        const SocialAck identity{d.world,d.recipient,d.recipientLeaseEpoch,d.server,d.recipientSequence};
        const auto value = Call<SocialAcceptResult>(request);
        if (value && Same(value->identity,identity)) return *value;
        Close(); return {SocialStatus::RetryLater,identity,SocialAcceptOutcome::Unknown};
    }
    SocialAckResult Ack(const SocialAck& request) override
    {
        const auto value = Call<SocialAckResult>(request);
        if (value && Same(value->ack,request)) return *value;
        Close(); return {SocialStatus::RetryLater,request};
    }
    void Close() override { if (channel_) channel_->Close(); channel_.reset(); }
private:
    using Clock = std::chrono::steady_clock;
    using Deadline = Clock::time_point;
    static uint32_t Remaining(Deadline deadline)
    {
        const auto value = std::chrono::duration_cast<std::chrono::milliseconds>(deadline-Clock::now()).count();
        return value > 0 ? uint32_t((std::min)(value,int64_t{60000})) : 0;
    }
    bool Timeout(Deadline deadline)
    { const auto remaining = Remaining(deadline); return channel_ && remaining && channel_->SetOperationTimeout(remaining); }
    std::optional<Frame> FrameFor(uint16_t type,std::vector<uint8_t> payload)
    {
        if (sequence_ == (std::numeric_limits<uint64_t>::max)()) return std::nullopt;
        return Frame{type,config_.requestNamespaceHi,++sequence_,config_.tls.localNode,config_.tls.localBoot,std::move(payload)};
    }
    std::optional<Frame> Exchange(const Frame& request,Deadline deadline)
    {
        Frame response;
        if (!Timeout(deadline) || !channel_->SendFrame(request) || !Timeout(deadline) ||
            !channel_->ReceiveFrame(response) || !Remaining(deadline) ||
            channel_->PeerNode() != config_.tls.expectedPeerNode || channel_->PeerBoot() != config_.expectedPeerBoot ||
            response.sourceNode != config_.tls.expectedPeerNode || response.sourceBoot != config_.expectedPeerBoot ||
            response.requestHi != request.requestHi || response.requestLo != request.requestLo) {
            Close(); return std::nullopt;
        }
        return response;
    }
    bool Connect(Deadline deadline)
    {
        if (channel_ && channel_->IsOpen()) return true;
        Close();
        const auto remaining = Remaining(deadline);
        if (remaining < 2) return false;
        auto tls = config_.tls; tls.timeoutMs = (std::min)(tls.timeoutMs,remaining/2);
        channel_ = NodeChannel::Connect(tls,config_.numericAddress,config_.port);
        if (!channel_ || !Remaining(deadline)) { Close(); return false; }
        const ControlMessage hello = NodeHello{ControlRole::Map};
        const auto request = FrameFor(MessageTypeOf(hello),EncodeControl(hello));
        const auto response = request ? Exchange(*request,deadline) : std::nullopt;
        ControlMessage message;
        if (!response || !DecodeControl(response->type,response->payload,message) ||
            !std::holds_alternative<NodeHelloResult>(message) || std::get<NodeHelloResult>(message).status != WireStatus::Ok ||
            !Remaining(deadline)) {
            Close(); return false;
        }
        return true;
    }
    template<class Result,class Request> std::optional<Result> Call(const Request& request)
    {
        const auto deadline = Clock::now()+std::chrono::milliseconds(config_.rpcTimeoutMs);
        try {
            const SocialMessage message = request;
            const auto payload = EncodeSocial(message); // validate before opening a socket
            if (!Connect(deadline)) return std::nullopt;
            const auto frame = FrameFor(SocialTypeOf(message),payload);
            const auto response = frame ? Exchange(*frame,deadline) : std::nullopt;
            SocialMessage decoded;
            if (!response || !DecodeSocial(response->type,response->payload,decoded) ||
                !std::holds_alternative<Result>(decoded) || !Remaining(deadline)) {
                Close(); return std::nullopt;
            }
            return std::get<Result>(decoded);
        } catch (...) { Close(); return std::nullopt; }
    }
    MapSocialClientConfig config_;
    uint64_t sequence_ = 0;
    std::unique_ptr<NodeChannel> channel_;
};
} // namespace
std::unique_ptr<IMapSocialClient> MakeMapSocialClient(MapSocialClientConfig config)
{ return std::make_unique<Client>(std::move(config)); }
} // namespace mmo::services
