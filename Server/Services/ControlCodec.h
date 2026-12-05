#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace mmo::services {

inline constexpr std::size_t ControlMaxPayloadBytes = 65536;
inline constexpr uint16_t ControlSchemaVersion = 1;
inline constexpr uint16_t ControlMaxFields = 64;

enum class ControlType : uint16_t {
    NodeHello = 1, NodeHelloResult = 2, RegisterNode = 10, RegisterNodeResult = 11,
    Heartbeat = 12, HeartbeatResult = 13, ResolveRegion = 20, ResolveRegionResult = 21, Error = 65535
};
enum class WireStatus : uint16_t {
    Ok = 0, InvalidInput = 1, Unauthorized = 2, NotFound = 3, NotOwner = 4, StaleEpoch = 5,
    ExpiredLease = 6, Conflict = 7, RetryLater = 8, Overloaded = 9, ResyncRequired = 10,
    AlreadyTaken = 11, InventoryFull = 12, LeaseHeld = 13, StaleSnapshot = 14
};
enum class ControlRole : uint8_t { Registry = 1, Gateway = 2, Map = 3, Social = 4 };

struct ServiceEndpoint {
    uint8_t family = 0;
    uint16_t port = 0;
    std::array<uint8_t, 16> address{};
};
struct ControlRegion { uint64_t world = 0, map = 0, region = 0; };
struct NodeHello { ControlRole role = ControlRole::Registry; };
struct NodeHelloResult { WireStatus status = WireStatus::Ok; };
struct RegisterNode {
    ControlRole role = ControlRole::Registry;
    ServiceEndpoint endpoint;
    uint32_t capacity = 0;
};
struct RegisterNodeResult {
    WireStatus status = WireStatus::Ok;
    std::optional<uint64_t> registrationEpoch;
};
struct Heartbeat {
    uint64_t registrationEpoch = 0;
    uint64_t counter = 0;
    uint32_t players = 0;
    uint32_t tickP99Us = 0;
    uint16_t ingressPermille = 0;
    bool ready = false;
    bool draining = false;
};
struct HeartbeatResult { WireStatus status = WireStatus::Ok; };
struct ResolveRegion { ControlRegion region; };
struct ResolveRegionResult {
    WireStatus status = WireStatus::Ok;
    ControlRegion region;
    std::optional<uint64_t> ownerNode, ownerBoot, ownerEpoch, committedSequence;
    std::optional<ServiceEndpoint> endpoint;
    std::optional<bool> ready;
    std::optional<uint32_t> leaseRemainingMs, proofRemainingMs;
};
struct ControlError { WireStatus status = WireStatus::InvalidInput; };
using ControlMessage = std::variant<NodeHello, NodeHelloResult, RegisterNode, RegisterNodeResult,
                                    Heartbeat, HeartbeatResult, ResolveRegion, ResolveRegionResult, ControlError>;

// Syntax/value validation only. In particular, loopback endpoints are legal in
// this codec; production advertisement policy, mTLS role ACLs, registration
// generations, heartbeat ordering and lease/ready proof authority live above it.
namespace control_codec_detail {
inline bool ValidStatus(WireStatus status) { return static_cast<uint16_t>(status) <= 14; }
inline bool ValidRole(ControlRole role) {
    const auto value = static_cast<uint8_t>(role);
    return value >= 1 && value <= 4;
}
inline bool ValidRegion(const ControlRegion& region) { return region.world && region.map && region.region; }
inline bool ValidEndpoint(const ServiceEndpoint& endpoint) {
    if (endpoint.port == 0) return false;
    const auto& address = endpoint.address;
    if (endpoint.family == 4) {
        if (!std::all_of(address.begin() + 4, address.end(), [](uint8_t b) { return b == 0; })) return false;
        const bool unspecified = std::all_of(address.begin(), address.begin() + 4, [](uint8_t b) { return b == 0; });
        const bool broadcast = std::all_of(address.begin(), address.begin() + 4, [](uint8_t b) { return b == 255; });
        return !unspecified && !broadcast && !(address[0] >= 224 && address[0] <= 239);
    }
    if (endpoint.family == 6) {
        if (address[0] == 255 || std::all_of(address.begin(), address.end(), [](uint8_t b) { return b == 0; })) return false;
        const bool mapped = std::all_of(address.begin(), address.begin() + 10, [](uint8_t b) { return b == 0; }) &&
                            address[10] == 255 && address[11] == 255;
        return !mapped;
    }
    return false;
}
inline bool Valid(const NodeHello& value) { return ValidRole(value.role); }
inline bool Valid(const NodeHelloResult& value) { return ValidStatus(value.status); }
inline bool Valid(const RegisterNode& value) {
    return ValidRole(value.role) && ValidEndpoint(value.endpoint) && (value.role != ControlRole::Map || value.capacity != 0);
}
inline bool Valid(const RegisterNodeResult& value) {
    return ValidStatus(value.status) && (value.status == WireStatus::Ok
        ? value.registrationEpoch.has_value() && *value.registrationEpoch != 0 : !value.registrationEpoch.has_value());
}
inline bool Valid(const Heartbeat& value) { return value.registrationEpoch && value.counter && value.ingressPermille <= 1000; }
inline bool Valid(const HeartbeatResult& value) { return ValidStatus(value.status); }
inline bool Valid(const ResolveRegion& value) { return ValidRegion(value.region); }
inline bool Valid(const ResolveRegionResult& value) {
    if (!ValidStatus(value.status) || !ValidRegion(value.region)) return false;
    if (value.status != WireStatus::Ok)
        return !value.ownerNode && !value.ownerBoot && !value.ownerEpoch && !value.committedSequence &&
               !value.endpoint && !value.ready && !value.leaseRemainingMs && !value.proofRemainingMs;
    return value.ownerNode && *value.ownerNode && value.ownerBoot && *value.ownerBoot && value.ownerEpoch && *value.ownerEpoch &&
           value.committedSequence.has_value() && value.endpoint && ValidEndpoint(*value.endpoint) && value.ready && *value.ready &&
           value.leaseRemainingMs && *value.leaseRemainingMs && value.proofRemainingMs && *value.proofRemainingMs;
}
inline bool Valid(const ControlError& value) { return ValidStatus(value.status) && value.status != WireStatus::Ok; }

inline ControlType TypeOf(const NodeHello&) { return ControlType::NodeHello; }
inline ControlType TypeOf(const NodeHelloResult&) { return ControlType::NodeHelloResult; }
inline ControlType TypeOf(const RegisterNode&) { return ControlType::RegisterNode; }
inline ControlType TypeOf(const RegisterNodeResult&) { return ControlType::RegisterNodeResult; }
inline ControlType TypeOf(const Heartbeat&) { return ControlType::Heartbeat; }
inline ControlType TypeOf(const HeartbeatResult&) { return ControlType::HeartbeatResult; }
inline ControlType TypeOf(const ResolveRegion&) { return ControlType::ResolveRegion; }
inline ControlType TypeOf(const ResolveRegionResult&) { return ControlType::ResolveRegionResult; }
inline ControlType TypeOf(const ControlError&) { return ControlType::Error; }

inline void Require(bool condition, const char* reason) { if (!condition) throw std::invalid_argument(reason); }
template <class UInt> inline UInt ReadLe(const uint8_t* bytes) {
    static_assert(std::is_unsigned<UInt>::value, "unsigned wire integers only");
    uint64_t result = 0;
    for (std::size_t index = 0; index < sizeof(UInt); ++index) result |= static_cast<uint64_t>(bytes[index]) << (8 * index);
    return static_cast<UInt>(result);
}
template <class UInt> inline void AppendLe(std::vector<uint8_t>& bytes, UInt value) {
    static_assert(std::is_unsigned<UInt>::value, "unsigned wire integers only");
    for (std::size_t index = 0; index < sizeof(UInt); ++index)
        bytes.push_back(static_cast<uint8_t>((static_cast<uint64_t>(value) >> (8 * index)) & 255));
}
inline std::vector<uint8_t> EndpointBytes(const ServiceEndpoint& endpoint) {
    std::vector<uint8_t> result;
    result.push_back(endpoint.family);
    AppendLe(result, endpoint.port);
    result.insert(result.end(), endpoint.address.begin(), endpoint.address.begin() + (endpoint.family == 4 ? 4 : 16));
    return result;
}
inline std::vector<uint8_t> RegionBytes(const ControlRegion& region) {
    std::vector<uint8_t> result;
    AppendLe(result, region.world); AppendLe(result, region.map); AppendLe(result, region.region);
    return result;
}

class Writer {
public:
    Writer() : bytes_{1, 0, 0, 0} {}
    void Field(uint16_t tag, const std::vector<uint8_t>& value) {
        Require(count_ < ControlMaxFields && tag > last_, "invalid control field order/count");
        Require(bytes_.size() <= ControlMaxPayloadBytes - 6 &&
                value.size() <= ControlMaxPayloadBytes - bytes_.size() - 6, "control payload too large");
        AppendLe(bytes_, tag); AppendLe(bytes_, static_cast<uint32_t>(value.size()));
        bytes_.insert(bytes_.end(), value.begin(), value.end());
        last_ = tag; ++count_;
    }
    template <class UInt> void Number(uint16_t tag, UInt value) {
        std::vector<uint8_t> bytes;
        AppendLe(bytes, value); Field(tag, bytes);
    }
    void Boolean(uint16_t tag, bool value) { Number<uint8_t>(tag, value ? 1 : 0); }
    std::vector<uint8_t> Finish() {
        bytes_[2] = static_cast<uint8_t>(count_ & 255); bytes_[3] = static_cast<uint8_t>(count_ >> 8);
        return std::move(bytes_);
    }
private:
    std::vector<uint8_t> bytes_;
    uint16_t count_ = 0, last_ = 0;
};
inline void Write(Writer& writer, const NodeHello& value) { writer.Number<uint8_t>(1, static_cast<uint8_t>(value.role)); }
inline void Write(Writer& writer, const NodeHelloResult& value) { writer.Number<uint16_t>(1, static_cast<uint16_t>(value.status)); }
inline void Write(Writer& writer, const RegisterNode& value) {
    writer.Number<uint8_t>(1, static_cast<uint8_t>(value.role)); writer.Field(2, EndpointBytes(value.endpoint)); writer.Number(3, value.capacity);
}
inline void Write(Writer& writer, const RegisterNodeResult& value) {
    writer.Number<uint16_t>(1, static_cast<uint16_t>(value.status));
    if (value.registrationEpoch) writer.Number(2, *value.registrationEpoch);
}
inline void Write(Writer& writer, const Heartbeat& value) {
    writer.Number(1, value.registrationEpoch); writer.Number(2, value.counter); writer.Number(3, value.players);
    writer.Number(4, value.tickP99Us); writer.Number(5, value.ingressPermille); writer.Boolean(6, value.ready); writer.Boolean(7, value.draining);
}
inline void Write(Writer& writer, const HeartbeatResult& value) { writer.Number<uint16_t>(1, static_cast<uint16_t>(value.status)); }
inline void Write(Writer& writer, const ResolveRegion& value) { writer.Field(1, RegionBytes(value.region)); }
inline void Write(Writer& writer, const ResolveRegionResult& value) {
    writer.Number<uint16_t>(1, static_cast<uint16_t>(value.status)); writer.Field(2, RegionBytes(value.region));
    if (value.ownerNode) writer.Number(3, *value.ownerNode);
    if (value.ownerBoot) writer.Number(4, *value.ownerBoot);
    if (value.ownerEpoch) writer.Number(5, *value.ownerEpoch);
    if (value.committedSequence) writer.Number(6, *value.committedSequence);
    if (value.endpoint) writer.Field(7, EndpointBytes(*value.endpoint));
    if (value.ready) writer.Boolean(8, *value.ready);
    if (value.leaseRemainingMs) writer.Number(9, *value.leaseRemainingMs);
    if (value.proofRemainingMs) writer.Number(10, *value.proofRemainingMs);
}
inline void Write(Writer& writer, const ControlError& value) { writer.Number<uint16_t>(1, static_cast<uint16_t>(value.status)); }

class Reader {
public:
    Reader(const std::vector<uint8_t>& bytes, uint16_t maxKnownTag) : bytes_(bytes) {
        Require(bytes.size() >= 4 && bytes.size() <= ControlMaxPayloadBytes, "invalid control payload size");
        Require(ReadLe<uint16_t>(bytes.data()) == ControlSchemaVersion, "unsupported control schema version");
        const auto count = ReadLe<uint16_t>(bytes.data() + 2);
        Require(count <= ControlMaxFields, "excessive control field count");
        std::size_t offset = 4;
        uint16_t previous = 0;
        for (uint16_t index = 0; index < count; ++index) {
            Require(bytes.size() - offset >= 6, "truncated control TLV header");
            const auto tag = ReadLe<uint16_t>(bytes.data() + offset);
            const auto length = ReadLe<uint32_t>(bytes.data() + offset + 2);
            offset += 6;
            Require(tag > previous, "duplicate or unordered control field");
            Require(tag <= maxKnownTag || tag >= 0x8000, "unknown mandatory control field");
            Require(length <= bytes.size() - offset, "truncated control field");
            fields_[used_++] = {tag, offset, length};
            previous = tag; offset += length;
        }
        Require(offset == bytes.size(), "trailing control bytes");
    }
    bool Has(uint16_t tag) const { return Find(tag) != nullptr; }
    template <class UInt> UInt Number(uint16_t tag) const {
        const auto& field = Required(tag);
        Require(field.length == sizeof(UInt), "wrong control integer width");
        return ReadLe<UInt>(bytes_.data() + field.offset);
    }
    bool Boolean(uint16_t tag) const {
        const auto value = Number<uint8_t>(tag);
        Require(value <= 1, "invalid control bool");
        return value != 0;
    }
    ControlRegion Region(uint16_t tag) const {
        const auto& field = Required(tag);
        Require(field.length == 24, "wrong control region width");
        const auto* data = bytes_.data() + field.offset;
        return {ReadLe<uint64_t>(data), ReadLe<uint64_t>(data + 8), ReadLe<uint64_t>(data + 16)};
    }
    ServiceEndpoint Endpoint(uint16_t tag) const {
        const auto& field = Required(tag);
        Require(field.length == 7 || field.length == 19, "wrong control endpoint width");
        const auto* data = bytes_.data() + field.offset;
        ServiceEndpoint result;
        result.family = data[0]; result.port = ReadLe<uint16_t>(data + 1);
        Require((result.family == 4 && field.length == 7) || (result.family == 6 && field.length == 19),
                "control endpoint family/length mismatch");
        std::copy(data + 3, data + field.length, result.address.begin());
        return result;
    }
private:
    struct Field { uint16_t tag = 0; std::size_t offset = 0, length = 0; };
    const Field* Find(uint16_t tag) const {
        for (std::size_t index = 0; index < used_; ++index) if (fields_[index].tag == tag) return &fields_[index];
        return nullptr;
    }
    const Field& Required(uint16_t tag) const {
        const auto* field = Find(tag);
        Require(field != nullptr, "missing required control field");
        return *field;
    }
    const std::vector<uint8_t>& bytes_;
    std::array<Field, ControlMaxFields> fields_{};
    std::size_t used_ = 0;
};

inline uint16_t MaxTag(uint16_t type) {
    switch (static_cast<ControlType>(type)) {
    case ControlType::NodeHello: case ControlType::NodeHelloResult: case ControlType::HeartbeatResult:
    case ControlType::ResolveRegion: case ControlType::Error: return 1;
    case ControlType::RegisterNode: return 3;
    case ControlType::RegisterNodeResult: return 2;
    case ControlType::Heartbeat: return 7;
    case ControlType::ResolveRegionResult: return 10;
    }
    throw std::invalid_argument("unknown control message type");
}
inline WireStatus Status(const Reader& reader) { return static_cast<WireStatus>(reader.Number<uint16_t>(1)); }
inline ControlMessage Read(uint16_t type, const Reader& reader) {
    switch (static_cast<ControlType>(type)) {
    case ControlType::NodeHello: return NodeHello{static_cast<ControlRole>(reader.Number<uint8_t>(1))};
    case ControlType::NodeHelloResult: return NodeHelloResult{Status(reader)};
    case ControlType::RegisterNode:
        return RegisterNode{static_cast<ControlRole>(reader.Number<uint8_t>(1)), reader.Endpoint(2), reader.Number<uint32_t>(3)};
    case ControlType::RegisterNodeResult: {
        RegisterNodeResult result; result.status = Status(reader);
        if (reader.Has(2)) result.registrationEpoch = reader.Number<uint64_t>(2);
        return result;
    }
    case ControlType::Heartbeat:
        return Heartbeat{reader.Number<uint64_t>(1), reader.Number<uint64_t>(2), reader.Number<uint32_t>(3),
                         reader.Number<uint32_t>(4), reader.Number<uint16_t>(5), reader.Boolean(6), reader.Boolean(7)};
    case ControlType::HeartbeatResult: return HeartbeatResult{Status(reader)};
    case ControlType::ResolveRegion: return ResolveRegion{reader.Region(1)};
    case ControlType::ResolveRegionResult: {
        ResolveRegionResult result; result.status = Status(reader); result.region = reader.Region(2);
        if (reader.Has(3)) result.ownerNode = reader.Number<uint64_t>(3);
        if (reader.Has(4)) result.ownerBoot = reader.Number<uint64_t>(4);
        if (reader.Has(5)) result.ownerEpoch = reader.Number<uint64_t>(5);
        if (reader.Has(6)) result.committedSequence = reader.Number<uint64_t>(6);
        if (reader.Has(7)) result.endpoint = reader.Endpoint(7);
        if (reader.Has(8)) result.ready = reader.Boolean(8);
        if (reader.Has(9)) result.leaseRemainingMs = reader.Number<uint32_t>(9);
        if (reader.Has(10)) result.proofRemainingMs = reader.Number<uint32_t>(10);
        return result;
    }
    case ControlType::Error: return ControlError{Status(reader)};
    }
    throw std::invalid_argument("unknown control message type");
}
} // namespace control_codec_detail

inline uint16_t MessageTypeOf(const ControlMessage& message) {
    return std::visit([](const auto& value) { return static_cast<uint16_t>(control_codec_detail::TypeOf(value)); }, message);
}
inline std::vector<uint8_t> EncodeControl(const ControlMessage& message) {
    control_codec_detail::Writer writer;
    std::visit([&](const auto& value) {
        control_codec_detail::Require(control_codec_detail::Valid(value), "invalid control message values");
        control_codec_detail::Write(writer, value);
    }, message);
    return writer.Finish();
}
inline bool DecodeControl(uint16_t type, const std::vector<uint8_t>& payload, ControlMessage& out, std::string* error = nullptr) {
    try {
        control_codec_detail::Reader reader(payload, control_codec_detail::MaxTag(type));
        auto candidate = control_codec_detail::Read(type, reader);
        control_codec_detail::Require(std::visit([](const auto& value) { return control_codec_detail::Valid(value); }, candidate),
                                      "invalid control message values");
        out = std::move(candidate); // No caller state changes until complete validation succeeds.
        if (error) error->clear();
        return true;
    } catch (const std::invalid_argument& failure) {
        if (error) *error = failure.what();
        return false;
    }
}

} // namespace mmo::services
