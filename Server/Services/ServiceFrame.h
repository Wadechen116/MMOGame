#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mmo::services {

inline constexpr size_t ServiceHeaderBytes = 48;
inline constexpr size_t ServiceMaxFrameBytes = 1024 * 1024;
inline constexpr uint16_t ServiceFrameVersion = 1;

// Internal-service framing, not a node-authentication protocol. sourceNode and
// sourceBoot are declarations only: the transport must authenticate its peer and
// bind/validate these IDs against that identity before dispatching any message.
// No socket listener, authentication, checksum, or ownership decision lives here.
struct Frame
{
    uint16_t type = 0;
    uint64_t requestHi = 0;
    uint64_t requestLo = 0;
    uint64_t sourceNode = 0;
    uint64_t sourceBoot = 0;
    std::vector<uint8_t> payload;
};

enum class FrameError { None, InvalidHeader, FrameTooLarge, HandlerRejected };

namespace service_frame_detail {
template <typename UInt>
inline UInt ReadLe(const uint8_t* data, size_t offset)
{
    uint64_t value = 0;
    for (size_t i = 0; i < sizeof(UInt); ++i)
        value |= static_cast<uint64_t>(data[offset + i]) << (8 * i);
    return static_cast<UInt>(value);
}

template <typename UInt>
inline void WriteLe(uint8_t* data, size_t offset, UInt value)
{
    const uint64_t wide = value;
    for (size_t i = 0; i < sizeof(UInt); ++i)
        data[offset + i] = static_cast<uint8_t>((wide >> (8 * i)) & 0xffu);
}

inline bool ValidIdentity(const Frame& frame)
{
    return frame.type != 0 && (frame.requestHi | frame.requestLo) != 0 &&
        frame.sourceNode != 0 && frame.sourceBoot != 0;
}
} // namespace service_frame_detail

// Wire header (all integers explicit little endian, no native struct memcpy):
// 0 magic "MMOI", 4 u16 version, 6 u16 header bytes, 8 u32 total frame bytes,
// 12 u16 message type, 14 u16 flags, 16/24 request hi/lo, 32/40 source node/boot.
inline std::vector<uint8_t> EncodeFrame(const Frame& frame)
{
    if (!service_frame_detail::ValidIdentity(frame))
        throw std::invalid_argument("service frame: invalid message or identity");
    if (frame.payload.size() > ServiceMaxFrameBytes - ServiceHeaderBytes)
        throw std::invalid_argument("service frame: payload too large");
    std::vector<uint8_t> encoded(ServiceHeaderBytes + frame.payload.size(), 0);
    encoded[0] = 'M'; encoded[1] = 'M'; encoded[2] = 'O'; encoded[3] = 'I';
    service_frame_detail::WriteLe<uint16_t>(encoded.data(), 4, ServiceFrameVersion);
    service_frame_detail::WriteLe<uint16_t>(encoded.data(), 6, static_cast<uint16_t>(ServiceHeaderBytes));
    service_frame_detail::WriteLe<uint32_t>(encoded.data(), 8, static_cast<uint32_t>(encoded.size()));
    service_frame_detail::WriteLe<uint16_t>(encoded.data(), 12, frame.type);
    service_frame_detail::WriteLe<uint16_t>(encoded.data(), 14, 0);
    service_frame_detail::WriteLe<uint64_t>(encoded.data(), 16, frame.requestHi);
    service_frame_detail::WriteLe<uint64_t>(encoded.data(), 24, frame.requestLo);
    service_frame_detail::WriteLe<uint64_t>(encoded.data(), 32, frame.sourceNode);
    service_frame_detail::WriteLe<uint64_t>(encoded.data(), 40, frame.sourceBoot);
    std::copy(frame.payload.begin(), frame.payload.end(), encoded.begin() + ServiceHeaderBytes);
    return encoded;
}

// Single-consumer incremental decoder; callbacks must not reenter it. Storage
// comprises one fixed header plus at most one validated frame's payload. Input
// batches are consumed frame by frame, never appended wholesale. A completed
// payload is moved out before invoking the callback synchronously.
class FrameDecoder
{
public:
    using Handler = std::function<bool(Frame&&)>;

    bool Feed(const uint8_t* data, size_t size, const Handler& handler)
    {
        if (error_ != FrameError::None) return false;
        if (!data && size != 0) return Fail(FrameError::InvalidHeader);
        while (size != 0)
        {
            if (headerUsed_ < ServiceHeaderBytes)
            {
                const size_t count = (std::min)(size, ServiceHeaderBytes - headerUsed_);
                std::copy_n(data, count, header_.data() + headerUsed_);
                data += count;
                size -= count;
                headerUsed_ += count;
                if (headerUsed_ < ServiceHeaderBytes) return true;
                if (!ParseHeader()) return false;
                current_.payload.reserve(payloadBytes_); // only after ALL header validation succeeded
            }
            const size_t count = (std::min)(size, payloadBytes_ - current_.payload.size());
            if (count != 0)
            {
                current_.payload.insert(current_.payload.end(), data, data + count);
                data += count;
                size -= count;
            }
            if (current_.payload.size() == payloadBytes_)
            {
                Frame complete = std::move(current_);
                ClearFrame();
                try
                {
                    if (!handler || !handler(std::move(complete))) return Fail(FrameError::HandlerRejected);
                }
                catch (...)
                {
                    // Do not allow continuing after a throwing application handler.
                    // Preserve its exception for the caller while poisoning this decoder.
                    Fail(FrameError::HandlerRejected);
                    throw;
                }
            }
        }
        return true;
    }

    // A truncated stream is not malformed until its producer declares EOF.
    bool EndOfInput()
    {
        if (error_ != FrameError::None) return false;
        return BufferedBytes() == 0 || Fail(FrameError::InvalidHeader);
    }

    FrameError Error() const noexcept { return error_; }
    size_t BufferedBytes() const noexcept { return headerUsed_ + current_.payload.size(); }

    void Reset()
    {
        ClearFrame();
        error_ = FrameError::None;
    }

private:
    void ClearFrame()
    {
        current_ = Frame{};
        headerUsed_ = 0;
        payloadBytes_ = 0;
    }

    bool Fail(FrameError error)
    {
        error_ = error;
        ClearFrame(); // release a retained payload immediately; poison survives until Reset
        return false;
    }

    bool ParseHeader()
    {
        if (header_[0] != 'M' || header_[1] != 'M' || header_[2] != 'O' || header_[3] != 'I' ||
            service_frame_detail::ReadLe<uint16_t>(header_.data(), 4) != ServiceFrameVersion ||
            service_frame_detail::ReadLe<uint16_t>(header_.data(), 6) != ServiceHeaderBytes ||
            service_frame_detail::ReadLe<uint16_t>(header_.data(), 14) != 0)
            return Fail(FrameError::InvalidHeader);
        const auto bytes = service_frame_detail::ReadLe<uint32_t>(header_.data(), 8);
        if (bytes < ServiceHeaderBytes) return Fail(FrameError::InvalidHeader);
        if (bytes > ServiceMaxFrameBytes) return Fail(FrameError::FrameTooLarge);
        current_.type = service_frame_detail::ReadLe<uint16_t>(header_.data(), 12);
        current_.requestHi = service_frame_detail::ReadLe<uint64_t>(header_.data(), 16);
        current_.requestLo = service_frame_detail::ReadLe<uint64_t>(header_.data(), 24);
        current_.sourceNode = service_frame_detail::ReadLe<uint64_t>(header_.data(), 32);
        current_.sourceBoot = service_frame_detail::ReadLe<uint64_t>(header_.data(), 40);
        if (!service_frame_detail::ValidIdentity(current_)) return Fail(FrameError::InvalidHeader);
        payloadBytes_ = bytes - ServiceHeaderBytes;
        return true;
    }

    std::array<uint8_t, ServiceHeaderBytes> header_{};
    size_t headerUsed_ = 0;
    size_t payloadBytes_ = 0;
    Frame current_;
    FrameError error_ = FrameError::None;
};

} // namespace mmo::services
