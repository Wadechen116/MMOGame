// One fixed request/reply over the real NodeChannel transport. Test infrastructure
// only: a first-frame boot assertion is not Registry admission or world authority.
#ifndef ASIO_STANDALONE
#define ASIO_STANDALONE
#endif
#include <asio/ip/address.hpp>
#include "NodeChannel.h"

#include <charconv>
#include <csignal>
#include <cstdio>
#include <limits>
#include <set>
#include <string>

namespace {
using namespace mmo::services;
constexpr uint16_t RequestType = 65000, ReplyType = 65001;
constexpr uint64_t RequestHi = UINT64_C(0x4d4d4f50524f4245), RequestLo = 1;
const std::vector<uint8_t> Payload{'M','M','O','-','P','R','O','B','E',1};

struct Options {
    bool listen = false;
    std::string address;
    uint16_t port = 0;
    NodeTlsConfig tls;
    uint64_t peerBoot = 0;
};

bool Number(const std::string& text, uint64_t minimum, uint64_t maximum, uint64_t& value)
{
    if (text.empty() || text.front() < '0' || text.front() > '9') return false;
    uint64_t parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        parsed < minimum || parsed > maximum) return false;
    value = parsed;
    return true;
}

bool Parse(int argc, char** argv, Options& options)
{
    if (argc < 2) return false;
    const std::string mode = argv[1];
    if (mode != "listen" && mode != "connect") return false;
    options.listen = mode == "listen";
    std::set<std::string> seen;
    constexpr uint64_t MaxId = static_cast<uint64_t>((std::numeric_limits<int64_t>::max)());
    for (int i = 2; i < argc; ++i) {
        const std::string name = argv[i];
        if (i + 1 >= argc || !seen.insert(name).second) return false;
        const std::string value = argv[++i];
        uint64_t number = 0;
        if (name == "--address") {
            asio::error_code error;
            static_cast<void>(asio::ip::make_address(value, error));
            if (error || value.find('%') != std::string::npos) return false;
            options.address = value;
        } else if (name == "--port") {
            if (!Number(value, options.listen ? 0 : 1, 65535, number)) return false;
            options.port = static_cast<uint16_t>(number);
        } else if (name == "--node") {
            if (!Number(value, 1, MaxId, options.tls.localNode)) return false;
        } else if (name == "--boot") {
            if (!Number(value, 1, MaxId, options.tls.localBoot)) return false;
        } else if (name == "--peer") {
            const auto separator = value.find('@');
            if (separator == std::string::npos ||
                !Number(value.substr(0, separator), 1, MaxId, options.tls.expectedPeerNode) ||
                !Number(value.substr(separator + 1), 1, MaxId, options.peerBoot)) return false;
        } else if (name == "--ca") options.tls.caFile = value;
        else if (name == "--cert") options.tls.certificateFile = value;
        else if (name == "--key") options.tls.privateKeyFile = value;
        else if (name == "--timeout-ms") {
            if (!Number(value, 1, 60000, number)) return false;
            options.tls.timeoutMs = static_cast<uint32_t>(number);
        } else return false;
    }
    const std::set<std::string> required{"--address", "--port", "--node", "--boot", "--peer", "--ca", "--cert", "--key"};
    for (const auto& name : required) if (!seen.count(name)) return false;
    return !options.tls.caFile.empty() && !options.tls.certificateFile.empty() && !options.tls.privateKeyFile.empty();
}

int Fail(const char* stage, ChannelError error)
{
    std::printf("{\"event\":\"failed\",\"stage\":\"%s\",\"channelError\":%u}\n",
        stage, static_cast<unsigned>(error));
    return 3;
}

Frame Message(const Options& options, uint16_t type)
{
    return {type, RequestHi, RequestLo, options.tls.localNode, options.tls.localBoot, Payload};
}

bool Validate(NodeChannel& channel, const Options& options, const Frame& frame, uint16_t type)
{
    return channel.PeerNode() == options.tls.expectedPeerNode && channel.PeerBoot() == options.peerBoot &&
        frame.sourceNode == options.tls.expectedPeerNode && frame.sourceBoot == options.peerBoot &&
        frame.requestHi == RequestHi && frame.requestLo == RequestLo && frame.type == type && frame.payload == Payload;
}

int Exchange(NodeChannel& channel, const Options& options)
{
    if (!options.listen && !channel.SendFrame(Message(options, RequestType))) return Fail("send", channel.Error());
    Frame incoming;
    if (!channel.ReceiveFrame(incoming)) return Fail("receive", channel.Error());
    if (!Validate(channel, options, incoming, options.listen ? RequestType : ReplyType)) {
        // Expected boot/correlation/payload checks belong to this probe, not
        // NodeChannel's own error state. Do not report a fabricated channel error.
        std::puts("{\"event\":\"failed\",\"stage\":\"peer_or_probe\",\"channelError\":null}");
        return 4;
    }
    if (options.listen && !channel.SendFrame(Message(options, ReplyType))) return Fail("send", channel.Error());
    std::printf("{\"event\":\"passed\",\"localNode\":%llu,\"localBoot\":%llu,\"peerNode\":%llu,\"peerBoot\":%llu}\n",
        static_cast<unsigned long long>(options.tls.localNode), static_cast<unsigned long long>(options.tls.localBoot),
        static_cast<unsigned long long>(channel.PeerNode()), static_cast<unsigned long long>(channel.PeerBoot()));
    return 0;
}
}

int main(int argc, char** argv)
{
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    Options options;
    if (!Parse(argc, argv, options)) {
        std::fputs("{\"event\":\"failed\",\"stage\":\"arguments\",\"channelError\":null}\n", stderr);
        return 2;
    }
    try {
        if (options.listen) {
            NodeListener listener(options.tls);
            if (!listener.Listen(options.address, options.port)) return Fail("listen", listener.Error());
            std::printf("{\"event\":\"ready\",\"port\":%u}\n", static_cast<unsigned>(listener.BoundPort()));
            std::fflush(stdout);
            auto channel = listener.Accept();
            if (!channel) return Fail("accept", listener.Error());
            const int result = Exchange(*channel, options);
            channel->Close(); listener.Close();
            return result;
        }
        // Connect does not expose a ChannelError after failure; never guess its
        // category or print its potentially path-bearing diagnostic string.
        auto channel = NodeChannel::Connect(options.tls, options.address, options.port);
        if (!channel) {
            std::puts("{\"event\":\"failed\",\"stage\":\"connect\",\"channelError\":null}");
            return 3;
        }
        const int result = Exchange(*channel, options);
        channel->Close();
        return result;
    } catch (...) {
        std::puts("{\"event\":\"failed\",\"stage\":\"setup\",\"channelError\":null}");
        return 3;
    }
}
