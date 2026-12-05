#include "ControlCodec.h"
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace mmo::services;
namespace {
int checks = 0;
void Check(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}
using Bytes = std::vector<uint8_t>;
using Field = std::pair<uint16_t, Bytes>;

// Independent test vectors, not the codec's private TLV helpers.
Bytes Raw(const std::vector<Field>& fields) {
    Bytes bytes{1, 0, static_cast<uint8_t>(fields.size() & 255), static_cast<uint8_t>(fields.size() >> 8)};
    for (const auto& field : fields) {
        bytes.push_back(static_cast<uint8_t>(field.first & 255));
        bytes.push_back(static_cast<uint8_t>(field.first >> 8));
        const auto length = static_cast<uint32_t>(field.second.size());
        for (unsigned shift : {0u, 8u, 16u, 24u}) bytes.push_back(static_cast<uint8_t>((length >> shift) & 255));
        bytes.insert(bytes.end(), field.second.begin(), field.second.end());
    }
    return bytes;
}
std::vector<Field> Fields(const Bytes& bytes) {
    std::vector<Field> fields;
    std::size_t offset = 4;
    const auto count = static_cast<std::size_t>(bytes.at(2)) + (static_cast<std::size_t>(bytes.at(3)) << 8);
    for (std::size_t index = 0; index < count; ++index) {
        const auto tag = static_cast<uint16_t>(static_cast<unsigned>(bytes.at(offset)) + (static_cast<unsigned>(bytes.at(offset + 1)) << 8));
        uint32_t length = 0;
        for (unsigned i = 0; i < 4; ++i) length |= static_cast<uint32_t>(bytes.at(offset + 2 + i)) << (8 * i);
        offset += 6;
        fields.push_back({tag, Bytes(bytes.begin() + static_cast<std::ptrdiff_t>(offset),
                                     bytes.begin() + static_cast<std::ptrdiff_t>(offset + length))});
        offset += length;
    }
    return fields;
}
Bytes Replace(const Bytes& bytes, uint16_t tag, Bytes value) {
    auto fields = Fields(bytes);
    for (auto& field : fields) if (field.first == tag) { field.second = std::move(value); return Raw(fields); }
    throw std::runtime_error("test field not found");
}
Bytes Remove(const Bytes& bytes, uint16_t tag) {
    auto fields = Fields(bytes);
    for (auto it = fields.begin(); it != fields.end(); ++it) if (it->first == tag) { fields.erase(it); return Raw(fields); }
    throw std::runtime_error("test field not found");
}
void Reject(uint16_t type, const Bytes& bytes) {
    ControlMessage out = HeartbeatResult{WireStatus::Unauthorized};
    const auto original = EncodeControl(out);
    std::string error;
    Check(!DecodeControl(type, bytes, out, &error), "malformed control message accepted");
    Check(!error.empty(), "rejected message needs an error reason");
    Check(MessageTypeOf(out) == 13 && EncodeControl(out) == original, "failed decode modified caller output");
}
void RejectEncode(const ControlMessage& message) {
    bool rejected = false;
    try { (void)EncodeControl(message); } catch (const std::invalid_argument&) { rejected = true; }
    Check(rejected, "invalid message must throw invalid_argument on encode");
}
void RoundTrip(const ControlMessage& message, uint16_t type) {
    Check(MessageTypeOf(message) == type, "wrong control message type");
    const auto bytes = EncodeControl(message);
    ControlMessage decoded = ControlError{WireStatus::Conflict};
    std::string error = "old diagnostic";
    Check(DecodeControl(type, bytes, decoded, &error), "valid control message failed to decode");
    Check(error.empty() && decoded.index() == message.index() && EncodeControl(decoded) == bytes,
          "round trip changed message or left a stale diagnostic");
}
ServiceEndpoint V4() {
    ServiceEndpoint endpoint;
    endpoint.family = 4; endpoint.port = 9000;
    endpoint.address[0] = 192; endpoint.address[2] = 2; endpoint.address[3] = 1;
    return endpoint;
}
ServiceEndpoint V6() {
    ServiceEndpoint endpoint;
    endpoint.family = 6; endpoint.port = 443;
    endpoint.address[0] = 0x20; endpoint.address[1] = 0x01;
    endpoint.address[2] = 0x0d; endpoint.address[3] = 0xb8; endpoint.address[15] = 1;
    return endpoint;
}
ResolveRegionResult Route() {
    ResolveRegionResult route;
    route.status = WireStatus::Ok; route.region = {1, 2, 3};
    route.ownerNode = 10; route.ownerBoot = 11; route.ownerEpoch = 12;
    route.committedSequence = 0; route.endpoint = V4(); route.ready = true;
    route.leaseRemainingMs = 0x12345678u; route.proofRemainingMs = 0x01020304u;
    return route;
}

void GoldenAndAllMessages() {
    const Bytes helloGolden{1,0,1,0,1,0,1,0,0,0,3};
    Check(EncodeControl(NodeHello{ControlRole::Map}) == helloGolden, "Hello golden bytes differ");
    ControlMessage hello;
    Check(DecodeControl(1, helloGolden, hello) && std::get<NodeHello>(hello).role == ControlRole::Map,
          "golden Hello did not decode to Map");
    const Bytes registerGolden{
        1,0,3,0, 1,0,1,0,0,0,3,
        2,0,7,0,0,0,4,0x28,0x23,192,0,2,1,
        3,0,4,0,0,0,0x78,0x56,0x34,0x12
    };
    Check(EncodeControl(RegisterNode{ControlRole::Map, V4(), 0x12345678u}) == registerGolden,
          "register role/endpoint/capacity golden bytes differ");
    const Heartbeat heartbeat{UINT64_C(0x0102030405060708), UINT64_C(0x8877665544332211),
                              0x04030201u, 0xffffffffu, 1000, true, false};
    const Bytes heartbeatGolden{
        1,0,7,0, 1,0,8,0,0,0,8,7,6,5,4,3,2,1,
        2,0,8,0,0,0,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,
        3,0,4,0,0,0,1,2,3,4, 4,0,4,0,0,0,255,255,255,255,
        5,0,2,0,0,0,0xe8,3, 6,0,1,0,0,0,1, 7,0,1,0,0,0,0
    };
    Check(EncodeControl(heartbeat) == heartbeatGolden, "heartbeat fixed-width golden bytes differ");
    RoundTrip(NodeHello{ControlRole::Gateway}, 1);
    RoundTrip(NodeHelloResult{WireStatus::Ok}, 2);
    RoundTrip(RegisterNode{ControlRole::Map, V4(), 1000}, 10);
    RoundTrip(RegisterNode{ControlRole::Social, V6(), 0}, 10);
    RoundTrip(RegisterNodeResult{WireStatus::Ok, UINT64_C(0xffffffffffffffff)}, 11);
    RoundTrip(RegisterNodeResult{WireStatus::Conflict, std::nullopt}, 11);
    RoundTrip(heartbeat, 12);
    RoundTrip(HeartbeatResult{WireStatus::Ok}, 13);
    RoundTrip(ResolveRegion{{UINT64_C(0xffffffffffffffff), 2, 3}}, 20);
    RoundTrip(Route(), 21);
    ResolveRegionResult retry; retry.status = WireStatus::RetryLater; retry.region = {1,2,3};
    RoundTrip(retry, 21);
    RoundTrip(ControlError{WireStatus::StaleSnapshot}, 65535);
    for (uint16_t code = 0; code <= 14; ++code) {
        RoundTrip(NodeHelloResult{static_cast<WireStatus>(code)}, 2);
        RoundTrip(HeartbeatResult{static_cast<WireStatus>(code)}, 13);
        if (code) RoundTrip(ControlError{static_cast<WireStatus>(code)}, 65535);
    }
    const auto fields = Fields(EncodeControl(Route()));
    Check(fields[8] == Field{uint16_t{9}, {0x78,0x56,0x34,0x12}} && fields[9] == Field{uint16_t{10}, {4,3,2,1}},
          "route remaining TTL tags 9/10 must be explicit uint32 little endian");
}

void StructureAndBounds() {
    const auto route = EncodeControl(Route());
    for (std::size_t size = 0; size < route.size(); ++size) Reject(21, Bytes(route.begin(), route.begin() + static_cast<std::ptrdiff_t>(size)));
    auto invalid = EncodeControl(NodeHello{ControlRole::Map});
    invalid[0] = 2; Reject(1, invalid);
    invalid[0] = 1; invalid[1] = 1; Reject(1, invalid);
    invalid = {1,0,65,0}; Reject(1, invalid);
    Reject(1, {1,0,0,0});
    Reject(1, Raw({{uint16_t{1},{3}}, {uint16_t{1},{2}}}));
    Reject(10, Raw({{uint16_t{2},{4,0x28,0x23,192,0,2,1}}, {uint16_t{1},{3}}, {uint16_t{3},{1,0,0,0}}}));
    Reject(1, Raw({{uint16_t{0},{3}}}));
    Reject(1, Raw({{uint16_t{1},{3}}, {uint16_t{2},{0}}}));
    invalid = EncodeControl(NodeHello{ControlRole::Map});
    invalid[6] = invalid[7] = invalid[8] = invalid[9] = 255;
    Reject(1, invalid); // UINT32_MAX length must not overflow a bounds check.
    invalid = EncodeControl(NodeHello{ControlRole::Map}); invalid.push_back(0); Reject(1, invalid);
    invalid = EncodeControl(NodeHello{ControlRole::Map}); invalid[2] = 2; Reject(1, invalid);
    Reject(1, Raw({{uint16_t{1},{3,0}}}));
    Reject(2, Raw({{uint16_t{1},{0}}}));
    Reject(20, Raw({{uint16_t{1},Bytes(23,1)}}));
    Reject(0, {1,0,0,0}); Reject(3, {1,0,0,0}); Reject(0x8001, {1,0,0,0});

    const auto canonical = EncodeControl(NodeHello{ControlRole::Map});
    auto fields = Fields(canonical); fields.push_back({uint16_t{0x8000},{0,255,42}});
    ControlMessage out;
    Check(DecodeControl(1, Raw(fields), out) && EncodeControl(out) == canonical,
          "unknown optional fields must be skipped and omitted on re-encode");
    fields = Fields(canonical);
    for (uint16_t index = 0; index < 63; ++index) fields.push_back({static_cast<uint16_t>(0x8000 + index), {}});
    Check(DecodeControl(1, Raw(fields), out), "exact maximum field count must decode");
    fields.push_back({uint16_t{0x8040},{}}); Reject(1, Raw(fields));
    Reject(1, Raw({{uint16_t{1},{3}}, {uint16_t{0xffff},{}}, {uint16_t{0x8000},{}}}));
    auto maximum = Raw({{uint16_t{1},{3}}, {uint16_t{0x8000},Bytes(65519,0)}});
    Check(maximum.size() == ControlMaxPayloadBytes && DecodeControl(1, maximum, out),
          "maximum allowed payload must decode without truncation");
    maximum.push_back(0); Reject(1, maximum);
}

void SemanticRejections() {
    RejectEncode(NodeHello{static_cast<ControlRole>(0)});
    RejectEncode(NodeHello{static_cast<ControlRole>(5)});
    Reject(1, Raw({{uint16_t{1},{0}}})); Reject(1, Raw({{uint16_t{1},{255}}}));
    RejectEncode(RegisterNode{ControlRole::Map, V4(), 0});
    Reject(10, Replace(EncodeControl(RegisterNode{ControlRole::Map, V4(), 10}), 3, {0,0,0,0}));
    RejectEncode(RegisterNodeResult{WireStatus::Ok, std::nullopt});
    RejectEncode(RegisterNodeResult{WireStatus::Ok, 0});
    RejectEncode(RegisterNodeResult{WireStatus::Conflict, 1});
    Reject(11, Raw({{uint16_t{1},{0,0}}}));
    Reject(11, Raw({{uint16_t{1},{0,0}}, {uint16_t{2},Bytes(8,0)}}));
    Reject(11, Raw({{uint16_t{1},{7,0}}, {uint16_t{2},{1,0,0,0,0,0,0,0}}}));
    for (uint16_t type : {uint16_t(2),uint16_t(13),uint16_t(65535)}) {
        Reject(type, Raw({{uint16_t{1},{15,0}}})); Reject(type, Raw({{uint16_t{1},{255,255}}}));
    }
    RejectEncode(NodeHelloResult{static_cast<WireStatus>(15)});
    RejectEncode(ControlError{WireStatus::Ok}); Reject(65535, Raw({{uint16_t{1},{0,0}}}));
    auto heartbeat = EncodeControl(Heartbeat{1,1,0,0,0,false,false});
    Reject(12, Replace(heartbeat, 1, Bytes(8,0)));
    Reject(12, Replace(heartbeat, 2, Bytes(8,0)));
    Reject(12, Replace(heartbeat, 5, {0xe9,3}));
    Reject(12, Replace(heartbeat, 6, {2})); Reject(12, Replace(heartbeat, 7, {255}));
    Reject(12, Remove(heartbeat, 3));
    auto badHeartbeat = Heartbeat{1,1,0,0,1001,false,false}; RejectEncode(badHeartbeat);
    RoundTrip(Heartbeat{UINT64_MAX,UINT64_MAX,UINT32_MAX,UINT32_MAX,1000,true,true},12);
    RejectEncode(ResolveRegion{{0,1,1}});
    auto regionBytes = Fields(EncodeControl(ResolveRegion{{1,2,3}}))[0].second;
    for (std::size_t field = 0; field < 3; ++field) {
        auto zero = regionBytes;
        for (std::size_t byte = 0; byte < 8; ++byte) zero[field * 8 + byte] = 0;
        Reject(20, Raw({{uint16_t{1},zero}}));
    }

    const auto route = EncodeControl(Route());
    for (uint16_t tag = 3; tag <= 10; ++tag) Reject(21, Remove(route, tag));
    for (uint16_t tag : {uint16_t(3),uint16_t(4),uint16_t(5)}) Reject(21, Replace(route, tag, Bytes(8,0)));
    Reject(21, Replace(route,8,{0})); Reject(21, Replace(route,8,{2}));
    Reject(21, Replace(route,9,Bytes(4,0))); Reject(21, Replace(route,10,Bytes(4,0)));
    Reject(21, Replace(route,9,Bytes(8,1)));
    auto unavailable = Route(); unavailable.ready = false; RejectEncode(unavailable);
    auto noLease = Route(); noLease.leaseRemainingMs = 0; RejectEncode(noLease);
    auto noProof = Route(); noProof.proofRemainingMs = 0; RejectEncode(noProof);
    auto failure = Route(); failure.status = WireStatus::RetryLater; RejectEncode(failure);
    // Failure must reject every success-only tag, even a zero/false value.
    ResolveRegionResult error; error.status = WireStatus::RetryLater; error.region = {1,2,3};
    auto errorFields = Fields(EncodeControl(error));
    const auto successFields = Fields(route);
    for (std::size_t index = 2; index < successFields.size(); ++index) {
        auto withSuccess = errorFields; withSuccess.push_back(successFields[index]);
        Reject(21, Raw(withSuccess));
    }
    Reject(21, Remove(EncodeControl(error), 2));
    auto extreme = Route(); extreme.committedSequence = UINT64_MAX;
    extreme.leaseRemainingMs = UINT32_MAX; extreme.proofRemainingMs = UINT32_MAX;
    RoundTrip(extreme,21);
}

void Endpoints() {
    const auto good = EncodeControl(RegisterNode{ControlRole::Gateway,V4(),0});
    const std::vector<ServiceEndpoint> invalid = [] {
        std::vector<ServiceEndpoint> result;
        auto value = V4(); value.family = 0; result.push_back(value);
        value = V4(); value.port = 0; result.push_back(value);
        value = V4(); value.address.fill(0); result.push_back(value);
        value = V4(); value.address[0] = 224; result.push_back(value);
        value = V4(); value.address[0] = 239; result.push_back(value);
        value = V4(); for (std::size_t i = 0; i < 4; ++i) value.address[i] = 255; result.push_back(value);
        value = V4(); value.address[15] = 1; result.push_back(value);
        value = V6(); value.address.fill(0); result.push_back(value);
        value = V6(); value.address[0] = 255; result.push_back(value);
        value = V6(); value.address.fill(0); value.address[10] = value.address[11] = 255;
        value.address[12] = 192; value.address[14] = 2; value.address[15] = 1; result.push_back(value);
        return result;
    }();
    for (const auto& endpoint : invalid) RejectEncode(RegisterNode{ControlRole::Gateway,endpoint,0});
    Reject(10, Replace(good,2,{4,0,0,192,0,2,1}));
    Reject(10, Replace(good,2,{4,0x28,0x23,0,0,0,0}));
    Reject(10, Replace(good,2,{4,0x28,0x23,224,1,2,3}));
    Reject(10, Replace(good,2,{4,0x28,0x23,255,255,255,255}));
    Reject(10, Replace(good,2,{6,0x28,0x23,192,0,2,1}));
    Reject(10, Replace(good,2,{4,0x28,0x23,192,0,2,1,0}));
    Reject(10, Replace(good,2,Bytes(19,0)));
    auto v6wire = Fields(EncodeControl(RegisterNode{ControlRole::Gateway,V6(),0}))[1].second;
    v6wire[0] = 4; Reject(10,Replace(good,2,v6wire));
    auto loopback4 = V4(); loopback4.address.fill(0); loopback4.address[0] = 127; loopback4.address[3] = 1;
    auto loopback6 = V6(); loopback6.address.fill(0); loopback6.address[15] = 1;
    RoundTrip(RegisterNode{ControlRole::Gateway,loopback4,0},10);
    RoundTrip(RegisterNode{ControlRole::Registry,loopback6,0},10);
    auto v6route = Route(); v6route.endpoint = V6(); RoundTrip(v6route,21);
}
} // namespace

int main() {
    try {
        GoldenAndAllMessages(); StructureAndBounds(); SemanticRejections(); Endpoints();
        std::printf("Control codec tests passed: %d checks\n",checks);
        return 0;
    } catch (const std::exception& failure) {
        std::fprintf(stderr,"FAIL after %d checks: %s\n",checks,failure.what());
        return 1;
    }
}
