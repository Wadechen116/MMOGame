#pragma once

// Syntax and local version selection only. Negotiation grants no peer or
// character authority and does not enable any production RPC dispatch.
#include "PartyAuthorityCodec.h"

namespace mmo::services {

inline constexpr uint16_t PartyCapabilitySchemaVersion = 2;
inline constexpr std::size_t PartyCapabilityMaxPayloadBytes = 1024;
enum class PartyCapabilityType : uint16_t { Request = 206, Result = 207 };

struct PartyCapabilityRequest {
    uint64_t world = 0;
    uint16_t minSchema = 0, maxSchema = 0;
};
struct PartyCapabilityResult {
    PartyCapabilityRequest request;
    PartyRpcStatus status = PartyRpcStatus::Unavailable;
    uint16_t selectedSchema = 0;
};
using PartyCapabilityMessage = std::variant<PartyCapabilityRequest, PartyCapabilityResult>;

inline bool SamePartyCapabilityRequest(const PartyCapabilityRequest& a, const PartyCapabilityRequest& b)
{ return a.world == b.world && a.minSchema == b.minSchema && a.maxSchema == b.maxSchema; }
inline bool ValidPartyCapabilityWorld(uint64_t world)
{ return world != 0 && world <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max()); }
inline bool ValidPartyCapabilityRequest(const PartyCapabilityRequest& value)
{ return ValidPartyCapabilityWorld(value.world) && value.minSchema != 0 && value.maxSchema >= value.minSchema; }
inline bool ValidPartyCapabilityResult(const PartyCapabilityResult& value)
{
    if (!ValidPartyCapabilityRequest(value.request)) return false;
    switch (value.status) {
    case PartyRpcStatus::Ok:
        return value.selectedSchema == PartyCapabilitySchemaVersion &&
            value.request.minSchema <= PartyCapabilitySchemaVersion &&
            value.request.maxSchema >= PartyCapabilitySchemaVersion;
    case PartyRpcStatus::Unauthorized:
    case PartyRpcStatus::Unavailable:
        return value.selectedSchema == 0;
    }
    return false;
}
inline bool ValidPartyCapabilityMessage(const PartyCapabilityMessage& value)
{
    return std::visit([](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, PartyCapabilityRequest>) return ValidPartyCapabilityRequest(v);
        else return ValidPartyCapabilityResult(v);
    }, value);
}
inline uint16_t PartyCapabilityTypeOf(const PartyCapabilityMessage& value)
{
    return static_cast<uint16_t>(std::holds_alternative<PartyCapabilityRequest>(value) ?
        PartyCapabilityType::Request : PartyCapabilityType::Result);
}

namespace party_capability_detail {
inline void Put(std::vector<uint8_t>& bytes, uint64_t value, unsigned width)
{
    for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<uint8_t>(value >> (8 * i)));
}
inline uint64_t Get(const std::vector<uint8_t>& bytes, std::size_t offset, unsigned width)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) value |= uint64_t(bytes[offset + i]) << (8 * i);
    return value;
}
} // namespace party_capability_detail

inline std::vector<uint8_t> EncodePartyCapability(const PartyCapabilityMessage& value)
{
    if (!ValidPartyCapabilityMessage(value)) throw std::invalid_argument("invalid party capability message");
    const auto* result = std::get_if<PartyCapabilityResult>(&value);
    const auto& request = result ? result->request : std::get<PartyCapabilityRequest>(value);
    std::vector<uint8_t> bytes;
    bytes.reserve(result ? 20 : 16);
    party_capability_detail::Put(bytes, PartyCapabilitySchemaVersion, 2);
    party_capability_detail::Put(bytes, 0, 2);
    party_capability_detail::Put(bytes, request.world, 8);
    party_capability_detail::Put(bytes, request.minSchema, 2);
    party_capability_detail::Put(bytes, request.maxSchema, 2);
    if (result) {
        party_capability_detail::Put(bytes, static_cast<uint16_t>(result->status), 2);
        party_capability_detail::Put(bytes, result->selectedSchema, 2);
    }
    return bytes;
}
inline bool DecodePartyCapability(uint16_t type, const std::vector<uint8_t>& bytes, PartyCapabilityMessage& output)
{
    const bool isRequest = type == static_cast<uint16_t>(PartyCapabilityType::Request);
    const bool isResult = type == static_cast<uint16_t>(PartyCapabilityType::Result);
    if ((!isRequest && !isResult) || bytes.size() > PartyCapabilityMaxPayloadBytes ||
        bytes.size() != (isResult ? 20U : 16U)) return false;
    if (party_capability_detail::Get(bytes, 0, 2) != PartyCapabilitySchemaVersion ||
        party_capability_detail::Get(bytes, 2, 2) != 0) return false;
    PartyCapabilityRequest request{party_capability_detail::Get(bytes, 4, 8),
        static_cast<uint16_t>(party_capability_detail::Get(bytes, 12, 2)),
        static_cast<uint16_t>(party_capability_detail::Get(bytes, 14, 2))};
    PartyCapabilityMessage decoded = request;
    if (isResult) decoded = PartyCapabilityResult{request,
        static_cast<PartyRpcStatus>(party_capability_detail::Get(bytes, 16, 2)),
        static_cast<uint16_t>(party_capability_detail::Get(bytes, 18, 2))};
    if (!ValidPartyCapabilityMessage(decoded)) return false;
    output = std::move(decoded);
    return true;
}
inline PartyCapabilityResult ChoosePartyCapability(const PartyCapabilityRequest& request,
    uint64_t configuredWorld, bool usable)
{
    if (!ValidPartyCapabilityRequest(request) || !ValidPartyCapabilityWorld(configuredWorld))
        throw std::invalid_argument("invalid party capability selection input");
    if (request.world != configuredWorld || request.minSchema > PartyCapabilitySchemaVersion ||
        request.maxSchema < PartyCapabilitySchemaVersion)
        return {request, PartyRpcStatus::Unauthorized, 0};
    if (!usable) return {request, PartyRpcStatus::Unavailable, 0};
    return {request, PartyRpcStatus::Ok, PartyCapabilitySchemaVersion};
}

} // namespace mmo::services
