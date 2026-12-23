#pragma once

#include "PacketValidation.h"
#include "ClientReleaseRules.h"
#include "GameplayV2Wire.h"
#include "SensitiveBytes.h"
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
    explicit PacketStream(uint32_t clientBuild = ClientReleaseRules::kClientBuildId) : clientBuild_(clientBuild) {}
    PacketStream(const PacketStream&) = default;
    PacketStream& operator=(const PacketStream& other)
    {
        if (this != &other) {
            Clear(); buffer_ = other.buffer_; offset_ = other.offset_;
            nextHeader_ = other.nextHeader_; failed_ = other.failed_;
            clientBuild_ = other.clientBuild_;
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
            clientBuild_ = other.clientBuild_;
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
        const auto ceiling = GameplayV2Wire::Supports(clientBuild_) ? PacketType::S2C_LeaderboardEntry64 : PacketType::S2C_HelloResult;
        if (GameplayV2Wire::Supports(clientBuild_) && type == 1054) return header.size == 40;
        if (GameplayV2Wire::Supports(clientBuild_) && type == 1055) return header.size == 4;
        if (GameplayV2Wire::Supports(clientBuild_) && type == uint16_t(PacketType::S2C_GuildReady)) return header.size == 7;
        if (GameplayV2Wire::Supports(clientBuild_) && type == uint16_t(PacketType::S2C_GuildInviteNotify)) return header.size == 80;
        if (GameplayV2Wire::Supports(clientBuild_) && type == uint16_t(PacketType::S2C_GuildInviteClosed)) return header.size == 5;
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

} // namespace mmo::client
