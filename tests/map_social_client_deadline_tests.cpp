// Include the production client in this translation unit with a decoder-entry
// scheduling pause. Link mmo_node_channel, NOT mmo_map_social_client: the latter
// would define MakeMapSocialClient twice. No production test seam is needed.
#include "MapSocialClient.h"
#include "SocialTlsFixture.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <thread>

namespace deadline_test {
struct Failure { int line; };
std::atomic<unsigned> checks{0};
void Check(bool value,int line)
{
    checks.fetch_add(1);
    if (!value) throw Failure{line};
}
#define CHECK(value) ::deadline_test::Check(bool(value),__LINE__)

constexpr uint32_t RpcBudgetMs = 600,DecoderPauseMs = 900;
bool pauseEnabled = false,entered = false,validReceiptDecoded = false;
int64_t measuredPauseMs = 0;
} // namespace deadline_test

namespace mmo::services {
bool DeadlineTestDecodeSocial(uint16_t type,const std::vector<uint8_t>& payload,SocialMessage& message)
{
    if (deadline_test::pauseEnabled) {
        deadline_test::entered = true;
        const auto started = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(deadline_test::DecoderPauseMs));
        deadline_test::measuredPauseMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now()-started).count();
    }
    const bool valid = DecodeSocial(type,payload,message);
    if (deadline_test::pauseEnabled) {
        const auto* receipt = valid ? std::get_if<SocialReceipt>(&message) : nullptr;
        deadline_test::validReceiptDecoded = receipt && receipt->status == SocialStatus::Ok &&
            receipt->world == 1 && receipt->sender == 10 && receipt->client == ChatId{3,2} &&
            receipt->server == std::optional<ChatId>{ChatId{9,2}} && receipt->recipientCount == 1;
    }
    return valid;
}
} // namespace mmo::services

#define DecodeSocial DeadlineTestDecodeSocial
#include "../Server/Services/MapSocialClient.cpp"
#undef DecodeSocial

namespace {
using namespace mmo::services;
using Clock = std::chrono::steady_clock;

void Run()
{
    mmo_test::social_tls::Fixtures tls;
    NodeListener listener(tls.Tls(1,1500));
    CHECK(listener.Listen());
    const auto port = listener.BoundPort();
    std::atomic<unsigned> repliesSent{0};
    auto server = std::async(std::launch::async,[&] {
        auto channel = listener.Accept(); CHECK(channel);
        Frame hello; CHECK(channel->ReceiveFrame(hello));
        CHECK(hello.sourceNode == 2 && hello.sourceBoot == 200 && hello.requestHi == 777 && hello.requestLo != 0);
        ControlMessage message; CHECK(DecodeControl(hello.type,hello.payload,message));
        CHECK(std::holds_alternative<NodeHello>(message) && std::get<NodeHello>(message).role == ControlRole::Map);
        const ControlMessage accepted = NodeHelloResult{WireStatus::Ok};
        CHECK(channel->SendFrame({MessageTypeOf(accepted),hello.requestHi,hello.requestLo,1,100,EncodeControl(accepted)}));
        uint64_t previousRequest = hello.requestLo;
        for (uint64_t index = 1; index <= 2; ++index) {
            Frame request; CHECK(channel->ReceiveFrame(request));
            CHECK(request.sourceNode == 2 && request.sourceBoot == 200 && request.requestHi == 777 &&
                  request.requestLo > previousRequest);
            previousRequest = request.requestLo;
            SocialMessage decoded; CHECK(DecodeSocial(request.type,request.payload,decoded));
            const auto* publication = std::get_if<SocialPublish>(&decoded);
            CHECK(publication && publication->world == 1 && publication->sender == 10 &&
                  publication->senderLeaseEpoch == 3 && publication->client == (ChatId{3,index}));
            const SocialMessage receipt = SocialReceipt{SocialStatus::Ok,1,10,{3,index},ChatId{9,index},1};
            CHECK(channel->SendFrame({SocialTypeOf(receipt),request.requestHi,request.requestLo,1,100,EncodeSocial(receipt)}));
            repliesSent.fetch_add(1);
        }
    });

    MapSocialClientConfig config;
    config.tls = tls.Tls(2,1500); config.port = port; config.expectedPeerBoot = 100;
    config.requestNamespaceHi = 777; config.rpcTimeoutMs = deadline_test::RpcBudgetMs;
    auto client = MakeMapSocialClient(config);
    SocialPublish publication{1,10,3,{3,1},ChatScope::Whisper,20,"deadline fixture"};
    // Positive control both warms the persistent channel and prevents an
    // implementation that always returns RetryLater from passing this test.
    const auto ordinary = client->Publish(publication);
    CHECK(ordinary.status == SocialStatus::Ok && ordinary.world == 1 && ordinary.sender == 10 &&
          ordinary.client == (ChatId{3,1}) && ordinary.server == (std::optional<ChatId>{ChatId{9,1}}));

    publication.client.lo = 2;
    deadline_test::pauseEnabled = true;
    const auto started = Clock::now();
    const auto late = client->Publish(publication);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-started).count();
    deadline_test::pauseEnabled = false;
    client->Close(); server.get();

    CHECK(repliesSent.load() == 2);
    CHECK(deadline_test::entered && deadline_test::validReceiptDecoded);
    CHECK(deadline_test::measuredPauseMs >= deadline_test::RpcBudgetMs && elapsed >= deadline_test::RpcBudgetMs);
    CHECK(late.status == SocialStatus::RetryLater && late.world == publication.world &&
          late.sender == publication.sender && late.client == publication.client && !late.server && !late.recipientCount);
    std::printf("PASS Map social client deadline: %u checks, positive Ok, delayed valid reply RetryLater (%lldms > %ums)\n",
        deadline_test::checks.load(),static_cast<long long>(elapsed),deadline_test::RpcBudgetMs);
}
} // namespace

int main()
{
    try { Run(); return 0; }
    catch (const deadline_test::Failure& failure) {
        std::fprintf(stderr,"FAIL Map social client deadline check line %d\n",failure.line); return 1;
    }
    catch (...) { std::fprintf(stderr,"FAIL Map social client deadline fixture\n"); return 1; }
}
