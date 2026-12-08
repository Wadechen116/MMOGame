// Test-only Map-role client for the real Registry + MMOSocial process harness.
#include "RegistryControlClient.h"
#include "StoreFactory.h"
#include "SocialCodec.h"

#include <cstdio>
#include <cstdlib>
#include <map>

using namespace mmo::services;
namespace {
struct Failure { int line; };
#define CHECK(value) do { if (!(value)) throw Failure{__LINE__}; } while (false)
std::string Environment()
{
#ifdef _WIN32
    char* raw = nullptr; size_t size = 0;
    CHECK(_dupenv_s(&raw,&size,"MMO_SOCIAL_TEST_DB") == 0);
    std::string value = raw ? raw : ""; std::free(raw); return value;
#else
    const char* raw = std::getenv("MMO_SOCIAL_TEST_DB"); return raw ? raw : "";
#endif
}
Frame Exchange(NodeChannel& channel, const Frame& frame)
{
    CHECK(channel.SendFrame(frame));
    Frame response; CHECK(channel.ReceiveFrame(response));
    CHECK(response.sourceNode == 3 && response.sourceBoot == 300 &&
          response.requestHi == frame.requestHi && response.requestLo == frame.requestLo);
    return response;
}
template<class Result,class Request>
Result Call(NodeChannel& channel, const Request& request, uint64_t sequence)
{
    const SocialMessage message = request;
    const auto frame = Exchange(channel,{SocialTypeOf(message),777,sequence,2,200,EncodeSocial(message)});
    SocialMessage response;
    CHECK(DecodeSocial(frame.type,frame.payload,response));
    CHECK(std::holds_alternative<Result>(response));
    return std::get<Result>(response);
}
std::unique_ptr<NodeChannel> Connect(const NodeTlsConfig& tls, uint16_t port)
{
    auto channel = NodeChannel::Connect(tls,"127.0.0.1",port); CHECK(channel);
    const ControlMessage hello = NodeHello{ControlRole::Map};
    const auto frame = Exchange(*channel,{MessageTypeOf(hello),777,1,2,200,EncodeControl(hello)});
    ControlMessage result; CHECK(DecodeControl(frame.type,frame.payload,result));
    CHECK(std::holds_alternative<NodeHelloResult>(result) && std::get<NodeHelloResult>(result).status == WireStatus::Ok);
    return channel;
}
void Run(const std::map<std::string,std::string>& arguments)
{
    const auto arg = [&](const char* name) -> const std::string& { return arguments.at(name); };
    const auto port = [&](const char* name) {
        const auto value = std::stoul(arg(name)); CHECK(value > 0 && value <= 65535); return uint16_t(value);
    };
    RegistryControlClient::Config registry;
    registry.tls = {2,200,1,arg("--ca"),arg("--cert"),arg("--key"),3000};
    registry.port = port("--registry-port");
    registry.registration.role = ControlRole::Map; registry.registration.capacity = 1;
    registry.registration.endpoint.family = 4; registry.registration.endpoint.port = 19003;
    registry.registration.endpoint.address[0] = 127; registry.registration.endpoint.address[3] = 1;
    registry.requestNamespaceHi = 12345;
    RegistryControlClient control(registry);
    CHECK(control.Register().status == WireStatus::Ok);
    CHECK(control.Heartbeat().status == mmo::core::RegStatus::Ok);
    std::string error;
    auto game = mmo::store::OpenGameStore(Environment(),1000,mmo::store::StoreOptions{true},error);
    CHECK(game);
    const auto account = game->CreateAccount("process_social","fixture_password"); CHECK(account.ok());
    const auto sender = game->CreateCharacter(account.value(),"SocialSender",0);
    const auto recipient = game->CreateCharacter(account.value(),"SocialRecipient",0);
    CHECK(sender.ok() && recipient.ok());
    const auto senderLease = game->AcquireCharacterLease(sender.value(),{2,200},60000);
    const auto recipientLease = game->AcquireCharacterLease(recipient.value(),{2,200},60000);
    CHECK(senderLease.ok() && recipientLease.ok());
    const NodeTlsConfig social{2,200,3,arg("--ca"),arg("--cert"),arg("--key"),3000};
    const auto socialPort = port("--social-port");
    const SocialPublish publication{1,uint64_t(sender.value()),senderLease.value().epoch,
        {senderLease.value().epoch,1},ChatScope::Whisper,uint64_t(recipient.value()),"service process fixture"};
    auto first = Connect(social,socialPort);
    const auto original = Call<SocialReceipt>(*first,publication,2);
    CHECK(original.status == SocialStatus::Ok && original.server && original.recipientCount == uint32_t{1});
    first->Close(); first.reset();
    CHECK(control.Heartbeat().status == mmo::core::RegStatus::Ok);
    auto second = Connect(social,socialPort);
    const auto replay = Call<SocialReceipt>(*second,publication,2);
    CHECK(replay.status == SocialStatus::Ok && replay.server == original.server && replay.recipientCount == uint32_t{1});
    auto changed = publication; changed.text = "different body";
    CHECK(Call<SocialReceipt>(*second,changed,3).status == SocialStatus::Conflict);
    const SocialPoll poll{1,uint64_t(recipient.value()),recipientLease.value().epoch};
    const auto candidate = Call<SocialPollResult>(*second,poll,4);
    CHECK(candidate.status == SocialStatus::Ok && candidate.candidate && candidate.candidate->server == *original.server &&
          candidate.candidate->text == publication.text);
    const SocialAccept accept{*candidate.candidate};
    const auto accepted = Call<SocialAcceptResult>(*second,accept,5);
    CHECK(accepted.status == SocialStatus::Ok && accepted.outcome == SocialAcceptOutcome::Accepted);
    second->Close(); second.reset();
    CHECK(control.Heartbeat().status == mmo::core::RegStatus::Ok);
    auto third = Connect(social,socialPort);
    const auto duplicate = Call<SocialAcceptResult>(*third,accept,2);
    CHECK(duplicate.status == SocialStatus::Ok && duplicate.outcome == SocialAcceptOutcome::Duplicate);
    const auto& d = accept.delivery;
    const SocialAck ack{1,uint64_t(recipient.value()),recipientLease.value().epoch,d.server,d.recipientSequence};
    auto wrong = ack; ++wrong.recipientSequence;
    CHECK(Call<SocialAckResult>(*third,wrong,3).status == SocialStatus::NotFound);
    CHECK(Call<SocialAckResult>(*third,ack,4).status == SocialStatus::Ok);
    CHECK(Call<SocialAckResult>(*third,ack,5).status == SocialStatus::Ok);
    const auto empty = Call<SocialPollResult>(*third,poll,6);
    CHECK(empty.status == SocialStatus::Ok && !empty.candidate);
    auto stale = poll; ++stale.recipientLeaseEpoch;
    const auto refused = Call<SocialPollResult>(*third,stale,7);
    CHECK(refused.status == SocialStatus::NotOwner && !refused.candidate);
    third->Close();
    CHECK(game->ReleaseCharacterLease({sender.value(),{2,200},senderLease.value().epoch}).ok());
    CHECK(game->ReleaseCharacterLease({recipient.value(),{2,200},recipientLease.value().epoch}).ok());
}
} // namespace
int main(int argc, char** argv)
{
    try {
        std::map<std::string,std::string> arguments;
        CHECK(argc == 11);
        for (int i = 1; i+1 < argc; i += 2) CHECK(arguments.emplace(argv[i],argv[i+1]).second);
        Run(arguments);
        std::puts("PASS: independent Map-role TLS client completed publish/reconnect/poll/accept/Ack"); return 0;
    } catch (const Failure& e) { std::printf("FAIL: Social process client check line %d\n",e.line); return 1; }
    catch (...) { std::puts("FAIL: Social process client setup or transport"); return 1; }
}
