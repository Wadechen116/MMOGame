#pragma once

#include "PacketValidation.h"
#include "ClientReleaseRules.h"
#include "GameplayV2Wire.h"
#include "DevelopmentFeatureProfile.h"
#include "ClientFeatureCapabilities.h"
#include "ServerProbeWire.h"
#include "SensitiveBytes.h"
#include "TownClientFraming.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <optional>
#include <utility>
#include <vector>

namespace mmo::client {

struct ServerFrame {
    PacketType type{};
    std::vector<char> payload;
};

// Incremental framing only. Session-specific payload validation belongs to the
// consumer. No callbacks run here: a caller may Clear() after delivering a frame.
class PacketStream {
public:
    enum class Result { Pending,Ready,Invalid };
    static constexpr size_t MaxBody = 1024u*1024u;
    static constexpr size_t MaxBufferedBytes = 2u*MaxBody;

    // This is the local binary's framing profile, not session authorization.
    // Payload consumers still require an accepted Hello on each connection.
    explicit PacketStream(uint32_t clientBuild = ClientReleaseRules::kClientBuildId)
        : PacketStream(clientBuild,DevelopmentFeatureProfile::Profile::Disabled) {}
    PacketStream(uint32_t clientBuild,DevelopmentFeatureProfile::Profile profile)
        : clientBuild_(clientBuild),profile_(profile) {}
    PacketStream(uint32_t clientBuild,TownFeatureProfile::Profile profile)
        : clientBuild_(clientBuild),townProfile_(profile) {}
    PacketStream(uint32_t clientBuild,TownAdvancedProfile::Profile profile)
        : clientBuild_(clientBuild),advancedTownProfile_(profile) {}
    PacketStream(const PacketStream&) = default;
    PacketStream& operator=(const PacketStream& other)
    {
        if (this != &other) {
            Clear(); buffer_ = other.buffer_; offset_ = other.offset_;
            nextHeader_ = other.nextHeader_; failed_ = other.failed_;
            clientBuild_ = other.clientBuild_; profile_ = other.profile_; townProfile_ = other.townProfile_;
            advancedTownProfile_ = other.advancedTownProfile_;
        }
        return *this;
    }
    ~PacketStream() { Clear(); }
    PacketStream(PacketStream&& other) noexcept { *this = std::move(other); }
    PacketStream& operator=(PacketStream&& other) noexcept
    {
        if (this != &other) {
            Clear();
            buffer_ = std::move(other.buffer_); offset_ = other.offset_;
            nextHeader_ = other.nextHeader_; failed_ = other.failed_;
            clientBuild_ = other.clientBuild_; profile_ = other.profile_; townProfile_ = other.townProfile_;
            advancedTownProfile_ = other.advancedTownProfile_;
            other.Clear();
        }
        return *this;
    }

    // A rejected append leaves the stream sticky-invalid until Clear(). Complete
    // headers are checked in the virtual old+new span BEFORE allocating/copying
    // their bodies, including headers after already-buffered coalesced frames.
    bool Append(const char* bytes,size_t size)
    {
        if (failed_) return false;
        const size_t retained = BufferedBytes();
        if ((size && !bytes) || size > MaxBufferedBytes-retained) return Fail();
        const size_t available = retained+size;
        size_t scan = nextHeader_-offset_;
        while (scan <= available && available-scan >= sizeof(PacketHeader)) {
            PacketHeader header{};
            char raw[sizeof(PacketHeader)];
            const size_t fromOld = scan < retained ? (std::min)(sizeof raw,retained-scan) : 0;
            if (fromOld) std::memcpy(raw,buffer_.data()+offset_+scan,fromOld);
            if (fromOld < sizeof raw) {
                const size_t fromNew = scan+fromOld-retained;
                std::memcpy(raw+fromOld,bytes+fromNew,sizeof raw-fromOld);
            }
            std::memcpy(&header,raw,sizeof header);
            if (!Valid(header)) return Fail();
            scan += sizeof header+size_t(header.size);
        }
        if (!size) return true;
        if (offset_ && (buffer_.size()+size > MaxBufferedBytes || offset_ >= buffer_.size()/2)) Compact();
        const size_t required = buffer_.size()+size;
        if (required > buffer_.capacity()) {
            size_t capacity = (std::max)(buffer_.capacity(),size_t{1024});
            while (capacity < required) capacity = (std::min)(MaxBufferedBytes,capacity*2);
            std::vector<char> replacement;
            replacement.reserve(capacity);
            replacement.assign(buffer_.begin(),buffer_.end());
            EraseBytes(buffer_.data(),buffer_.size()); buffer_.swap(replacement);
        }
        buffer_.insert(buffer_.end(),bytes,bytes+size);
        nextHeader_ = offset_+scan;
        return true;
    }

    Result Next(ServerFrame& output)
    {
        if (output.type == PacketType::S2C_MapTransfer) EraseBytes(output.payload.data(),output.payload.size());
        output.type = {}; output.payload.clear();
        if (failed_) return Result::Invalid;
        const size_t available = BufferedBytes();
        if (available < sizeof(PacketHeader)) return Result::Pending;
        PacketHeader header{}; std::memcpy(&header,buffer_.data()+offset_,sizeof header);
        if (!Valid(header)) { Fail(); return Result::Invalid; }
        const size_t total = sizeof header+size_t(header.size);
        if (available < total) return Result::Pending;
        if (TownClientFraming::OwnsServerOpcode(static_cast<uint16_t>(header.type)) &&
            !(advancedTownProfile_ != TownAdvancedProfile::Profile::Disabled ?
                TownClientFraming::ValidAdvancedServerBody(static_cast<uint16_t>(header.type),
                    buffer_.data()+offset_+sizeof header,header.size) :
                TownClientFraming::ValidServerBody(static_cast<uint16_t>(header.type),
                    buffer_.data()+offset_+sizeof header,header.size))) {
            Fail(); return Result::Invalid;
        }
        if (output.payload.capacity() < size_t(header.size)) output.payload.reserve(header.size);
        const char* body = buffer_.data()+offset_+sizeof header;
        output.payload.assign(body,body+header.size); output.type = header.type;
        if (header.type == PacketType::S2C_MapTransfer)
            EraseBytes(buffer_.data()+offset_+sizeof header,header.size);
        offset_ += total;
        if (offset_ == buffer_.size()) { buffer_.clear(); offset_ = nextHeader_ = 0; }
        return Result::Ready;
    }

    void Clear() noexcept { EraseBytes(buffer_.data(),buffer_.size()); buffer_.clear(); offset_ = nextHeader_ = 0; failed_ = false; }
    size_t BufferedBytes() const noexcept { return buffer_.size()-offset_; }
    bool Failed() const noexcept { return failed_; }

private:
    bool Valid(const PacketHeader& header) const
    {
        const auto type = static_cast<uint16_t>(header.type);
        if (advancedTownProfile_ != TownAdvancedProfile::Profile::Disabled) {
            // V2 has its own exact identity. Reused V1 bodies retain legacy
            // payload widths, and no unrelated development extension is inherited.
            return header.size <= MaxBody && TownAdvancedProfile::AllowsServerFrame(
                advancedTownProfile_,clientBuild_,type,header.size);
        }
        if (townProfile_ != TownFeatureProfile::Profile::Disabled) {
            if (!TownFeatureProfile::LocalEnabled(townProfile_,clientBuild_)) return false;
            // Build5 uses the owner's legacy payload widths. Town does not
            // inherit Build2 hit/EXP64, Dev3 probe or Dungeon4 extensions.
            return header.size <= MaxBody &&
                ((type >= 1001 && type <= uint16_t(PacketType::S2C_HelloResult)) ||
                 TownFeatureProfile::AllowsServerFrame(townProfile_,clientBuild_,type,header.size));
        }
        if (DevelopmentFeatureProfile::LocalEnabled(profile_,clientBuild_)) {
            // Explicit reviewed baseline plus one extra opcode; never raise a
            // numeric ceiling across the reserved feature range. This checks
            // framing syntax only, before body allocation. Hello/feature/session
            // authorization remains the consumer's responsibility.
            return ((type >= 1001 && type <= uint16_t(PacketType::S2C_LeaderboardEntry64)) ||
                DevelopmentFeatureProfile::AllowsServerFrame(profile_,clientBuild_,type,header.size)) &&
                header.size <= MaxBody;
        }
        const auto ceiling = GameplayV2Wire::Supports(clientBuild_) ? PacketType::S2C_LeaderboardEntry64 : PacketType::S2C_HelloResult;
        return type >= 1001 && type <= uint16_t(ceiling) && header.size <= MaxBody;
    }
    bool Fail() noexcept { Clear(); failed_ = true; return false; }
    void Compact()
    {
        const size_t retained = BufferedBytes();
        if (retained) std::memmove(buffer_.data(),buffer_.data()+offset_,retained);
        EraseBytes(buffer_.data()+retained,buffer_.size()-retained);
        buffer_.resize(retained); nextHeader_ -= offset_; offset_ = 0;
    }
    std::vector<char> buffer_;
    uint32_t clientBuild_ = 0;
    DevelopmentFeatureProfile::Profile profile_ = DevelopmentFeatureProfile::Profile::Disabled;
    TownFeatureProfile::Profile townProfile_ = TownFeatureProfile::Profile::Disabled;
    TownAdvancedProfile::Profile advancedTownProfile_ = TownAdvancedProfile::Profile::Disabled;
    size_t offset_ = 0,nextHeader_ = 0;
    bool failed_ = false;
};

// Length/null checks precede validators that copy typed payloads. A missing body
// is valid only for the protocol's zero-length client operations (e.g. logout).
inline std::optional<std::vector<char>> EncodeClientFrame(PacketType type,const char* payload,size_t size)
{
    size_t expected = 0;
    if (!PacketValidation::ExpectedClientPayloadSize(type,expected) || size != expected ||
        (size && !payload) || !PacketValidation::ValidClientPayload(type,payload)) return std::nullopt;
    // The server accepts unknown negotiation versions to return an application
    // error; this client only emits the version it actually implements.
    if (type == PacketType::C2S_PartyCapabilities &&
        !PartyRules::Valid(PacketValidation::Read<C2S_PartyCapabilities>(payload))) return std::nullopt;
    if (type == PacketType::C2S_ClientHello) {
        C2S_ClientHello hello{};
        if (!ClientReleaseRules::DecodeHello(payload,size,hello) || !ClientReleaseRules::Valid(hello)) return std::nullopt;
    }
    const PacketHeader header{type,uint32_t(size)};
    std::vector<char> output(sizeof header+size);
    std::memcpy(output.data(),&header,sizeof header);
    if (size) std::memcpy(output.data()+sizeof header,payload,size);
    return output;
}

// Optional local development syntax only. The host must still authorize each
// send through its successful Hello and feature lifecycle. The original overload
// and all existing payload validators keep their prior behavior.
inline std::optional<std::vector<char>> EncodeClientFrame(PacketType type,const char* payload,size_t size,
    DevelopmentFeatureProfile::Profile profile,uint32_t clientBuild)
{
    const auto opcode = static_cast<uint16_t>(type);
    if (opcode != ClientFeatureCapabilities::kOpcode && opcode != ServerProbeWire::kPongOpcode)
        return EncodeClientFrame(type,payload,size);
    if (!DevelopmentFeatureProfile::AllowsClientFrame(profile,clientBuild,opcode,size)) return std::nullopt;
    if (opcode == ClientFeatureCapabilities::kOpcode) {
        ClientFeatureCapabilities::Declaration value{};
        if (!ClientFeatureCapabilities::Decode(payload,size,value)) return std::nullopt;
    } else {
        ServerProbeWire::Pong value{};
        if (!ServerProbeWire::DecodePong(payload,size,value)) return std::nullopt;
    }
    const PacketHeader header{type,uint32_t(size)};
    std::vector<char> output(sizeof header+size);
    std::memcpy(output.data(),&header,sizeof header);
    std::memcpy(output.data()+sizeof header,payload,size);
    return output;
}

// Explicit Town syntax only. Existing overloads do not admit town operations.
inline std::optional<std::vector<char>> EncodeClientFrame(PacketType type,const char* payload,size_t size,
    TownFeatureProfile::Profile profile,uint32_t clientBuild)
{
    const auto opcode = static_cast<uint16_t>(type);
    if (!TownFeatureProfile::LocalEnabled(profile,clientBuild)) return std::nullopt;
    bool valid = false;
    if (TownClientFraming::OwnsClientOpcode(opcode)) {
        valid = TownClientFraming::AllowsClientHeader(profile,clientBuild,opcode,size) &&
            TownClientFraming::ValidClientBody(opcode,payload,size);
    } else if (type == PacketType::C2S_CreateCharacter && size == sizeof(C2S_CreateCharacter) && payload) {
        const auto value = PacketValidation::Read<C2S_CreateCharacter>(payload);
        valid = PacketValidation::Terminated(value.name) && value.characterClass <= 4;
    } else {
        return EncodeClientFrame(type,payload,size);
    }
    if (!valid || (size && !payload)) return std::nullopt;
    const PacketHeader header{type,uint32_t(size)};
    std::vector<char> output(sizeof header+size);
    std::memcpy(output.data(),&header,sizeof header);
    if (size) std::memcpy(output.data()+sizeof header,payload,size);
    return output;
}

// V2 admission is independent of V1's identity. Old operations retain their
// original bodies; only this explicit overload admits the new V2 bodies.
inline std::optional<std::vector<char>> EncodeClientFrame(PacketType type,const char* payload,size_t size,
    TownAdvancedProfile::Profile profile,uint32_t clientBuild)
{
    if (!TownAdvancedProfile::LocalEnabled(profile,clientBuild)) return std::nullopt;
    const auto opcode = static_cast<uint16_t>(type);
    if (!TownClientFraming::OwnsClientOpcode(opcode)) {
        if (type == PacketType::C2S_CreateCharacter && size == sizeof(C2S_CreateCharacter) && payload) {
            const auto value = PacketValidation::Read<C2S_CreateCharacter>(payload);
            if (!PacketValidation::Terminated(value.name) || value.characterClass > 4) return std::nullopt;
        } else return EncodeClientFrame(type,payload,size);
    } else if (!TownClientFraming::AllowsClientHeader(profile,clientBuild,opcode,size) ||
               !TownClientFraming::ValidAdvancedClientBody(opcode,payload,size)) return std::nullopt;
    if (size && !payload) return std::nullopt;
    const PacketHeader header{type,uint32_t(size)};
    std::vector<char> output(sizeof header+size);
    std::memcpy(output.data(),&header,sizeof header);
    if (size) std::memcpy(output.data()+sizeof header,payload,size);
    return output;
}

} // namespace mmo::client
