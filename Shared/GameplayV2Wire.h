#pragma once

#include "Protocol.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

// Payload codecs for the unpublished Build2 profile. No legacy packet layout,
// opcode, server default, or framing limit is changed by including this file.
namespace GameplayV2Wire {
inline constexpr uint32_t Build = 2;
inline constexpr uint64_t MaxExp = uint64_t((std::numeric_limits<int64_t>::max)());
inline constexpr uint32_t MaxLevel = 1000;
inline constexpr bool Supports(uint32_t acceptedBuild) { return acceptedBuild == Build; }

struct ExpUpdate { uint64_t current = 0, required = 0; uint32_t level = 0; };
struct MonsterDeath {
    uint32_t monsterId = 0, killerId = 0;
    uint64_t exp = 0;
    uint32_t gold = 0;
};
struct RankingEntry {
    uint32_t playerId = 0;
    std::array<char,32> name{};
    uint16_t level = 0;
    uint64_t exp = 0;
    std::array<char,32> guild{};
};
struct MonsterSpawn {
    uint32_t monsterId = 0;
    uint16_t typeId = 0;
    float x = 0, y = 0;
    uint16_t level = 0;
    int32_t hp = 0, maxHp = 0;
};
using ExpBytes = std::array<uint8_t,20>;
using DeathBytes = std::array<uint8_t,20>;
using RankingBytes = std::array<uint8_t,78>;
using SpawnBytes = std::array<uint8_t,24>;

namespace detail {
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "Build2 coordinates require IEEE-754 binary32");
inline void Put(uint8_t* p, uint64_t value, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) p[i] = uint8_t((value >> (8 * i)) & 255u);
}
inline uint64_t Get(const uint8_t* p, unsigned count)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < count; ++i) value |= uint64_t(p[i]) << (8 * i);
    return value;
}
inline void PutFloat(uint8_t* p, float value)
{
    uint32_t bits = 0; std::memcpy(&bits, &value, sizeof bits); Put(p, bits, 4);
}
inline float GetFloat(const uint8_t* p)
{
    const uint32_t bits = uint32_t(Get(p, 4));
    float value = 0; std::memcpy(&value, &bits, sizeof value); return value;
}
inline bool Level(uint32_t level) { return level >= 1 && level <= MaxLevel; }
inline bool Text(const std::array<char,32>& text, bool emptyAllowed)
{
    return (emptyAllowed || text[0] != '\0') && std::memchr(text.data(), 0, text.size()) != nullptr;
}
inline void CopyText(uint8_t* out, const std::array<char,32>& text)
{
    // The destination was cleared and Text() already proved termination. Never
    // serialize bytes left behind a reused value's first NUL.
    const auto* end = static_cast<const char*>(std::memchr(text.data(),0,text.size()));
    if (end) std::memcpy(out,text.data(),std::size_t(end-text.data()));
}
inline bool CanonicalText(const std::array<char,32>& text)
{
    const auto* end = static_cast<const char*>(std::memchr(text.data(),0,text.size()));
    if (!end) return false;
    for (const char* p = end+1; p != text.data()+text.size(); ++p)
        if (*p != '\0') return false;
    return true;
}
template<class Bytes>
inline bool Input(uint32_t build, const void* data, std::size_t size)
{ return Supports(build) && data && size == Bytes{}.size(); }
template<class Bytes>
inline bool CopyInput(uint32_t build, const void* data, std::size_t size, Bytes& copy)
{
    if (!Input<Bytes>(build,data,size)) return false;
    std::memcpy(copy.data(),data,copy.size()); return true;
}
}

inline bool Valid(const ExpUpdate& v)
{ return v.current <= MaxExp && v.required <= MaxExp && detail::Level(v.level); }
inline bool Valid(const MonsterDeath& v) { return v.monsterId != 0 && v.exp <= MaxExp; }
inline bool Valid(const RankingEntry& v)
{
    return v.playerId != 0 && detail::Level(v.level) && v.exp <= MaxExp &&
           detail::Text(v.name, false) && detail::Text(v.guild, true);
}
// Type membership is mandatory at the codec boundary: the caller supplies a
// lookup from the trusted, matched catalog, including any enabled legacy IDs.
template<class KnownType>
inline bool Valid(const MonsterSpawn& v, const KnownType& known)
{
    return v.monsterId != 0 && detail::Level(v.level) && std::isfinite(v.x) && std::isfinite(v.y) &&
           v.hp >= 0 && v.maxHp > 0 && v.hp <= v.maxHp && known(v.typeId);
}

// The caller passes the build recorded after accepted Hello, never a claimed
// client build or server setting. Both directions reject every other profile.
// Invalid input clears the output; decoders publish no partially parsed state.
inline bool EncodeExp(uint32_t acceptedBuild, const ExpUpdate& v, ExpBytes& out)
{
    out = {};
    if (!Supports(acceptedBuild) || !Valid(v)) return false;
    detail::Put(out.data(), v.current, 8); detail::Put(out.data()+8, v.required, 8);
    detail::Put(out.data()+16, v.level, 4); return true;
}
inline bool DecodeExp(uint32_t acceptedBuild, const void* data, std::size_t size, ExpUpdate& out)
{
    ExpBytes input{};
    const bool validInput = detail::CopyInput(acceptedBuild,data,size,input);
    out = {};
    if (!validInput) return false;
    const auto* p = input.data();
    const ExpUpdate v{detail::Get(p,8), detail::Get(p+8,8), uint32_t(detail::Get(p+16,4))};
    if (!Valid(v)) return false;
    out = v; return true;
}
inline bool EncodeDeath(uint32_t acceptedBuild, const MonsterDeath& v, DeathBytes& out)
{
    out = {};
    if (!Supports(acceptedBuild) || !Valid(v)) return false;
    detail::Put(out.data(),v.monsterId,4); detail::Put(out.data()+4,v.killerId,4);
    detail::Put(out.data()+8,v.exp,8); detail::Put(out.data()+16,v.gold,4); return true;
}
inline bool DecodeDeath(uint32_t acceptedBuild, const void* data, std::size_t size, MonsterDeath& out)
{
    DeathBytes input{};
    const bool validInput = detail::CopyInput(acceptedBuild,data,size,input);
    out = {};
    if (!validInput) return false;
    const auto* p = input.data();
    const MonsterDeath v{uint32_t(detail::Get(p,4)),uint32_t(detail::Get(p+4,4)),detail::Get(p+8,8),uint32_t(detail::Get(p+16,4))};
    if (!Valid(v)) return false;
    out = v; return true;
}
inline bool EncodeRanking(uint32_t acceptedBuild, const RankingEntry& v, RankingBytes& out)
{
    out = {};
    if (!Supports(acceptedBuild) || !Valid(v)) return false;
    detail::Put(out.data(),v.playerId,4); detail::CopyText(out.data()+4,v.name);
    detail::Put(out.data()+36,v.level,2); detail::Put(out.data()+38,v.exp,8);
    detail::CopyText(out.data()+46,v.guild); return true;
}
inline bool DecodeRanking(uint32_t acceptedBuild, const void* data, std::size_t size, RankingEntry& out)
{
    RankingBytes input{};
    const bool validInput = detail::CopyInput(acceptedBuild,data,size,input);
    out = {};
    if (!validInput) return false;
    const auto* p = input.data();
    RankingEntry v{};
    v.playerId = uint32_t(detail::Get(p,4)); std::memcpy(v.name.data(),p+4,32);
    v.level = uint16_t(detail::Get(p+36,2)); v.exp = detail::Get(p+38,8);
    std::memcpy(v.guild.data(),p+46,32);
    if (!Valid(v) || !detail::CanonicalText(v.name) || !detail::CanonicalText(v.guild)) return false;
    out = v; return true;
}
template<class KnownType>
inline bool EncodeSpawn(uint32_t acceptedBuild, const MonsterSpawn& v, SpawnBytes& out, const KnownType& known)
{
    out = {};
    if (!Supports(acceptedBuild) || !Valid(v,known)) return false;
    detail::Put(out.data(),v.monsterId,4); detail::Put(out.data()+4,v.typeId,2);
    detail::PutFloat(out.data()+6,v.x); detail::PutFloat(out.data()+10,v.y);
    detail::Put(out.data()+14,v.level,2); detail::Put(out.data()+16,uint32_t(v.hp),4);
    detail::Put(out.data()+20,uint32_t(v.maxHp),4); return true;
}
template<class KnownType>
inline bool DecodeSpawn(uint32_t acceptedBuild, const void* data, std::size_t size, MonsterSpawn& out, const KnownType& known)
{
    SpawnBytes input{};
    const bool validInput = detail::CopyInput(acceptedBuild,data,size,input);
    out = {};
    if (!validInput) return false;
    const auto* p = input.data();
    const uint64_t hp = detail::Get(p+16,4), maxHp = detail::Get(p+20,4);
    if (hp > uint64_t((std::numeric_limits<int32_t>::max)()) || maxHp > uint64_t((std::numeric_limits<int32_t>::max)())) return false;
    const MonsterSpawn v{uint32_t(detail::Get(p,4)),uint16_t(detail::Get(p+4,2)),detail::GetFloat(p+6),detail::GetFloat(p+10),
                         uint16_t(detail::Get(p+14,2)),int32_t(hp),int32_t(maxHp)};
    if (!Valid(v,known)) return false;
    out = v; return true;
}

// Complete frames bind the opcode to the payload's C++ type. In particular,
// the two 20-byte payloads cannot accidentally use one another's opcode.
template<class Payload> struct PacketTraits;
template<> struct PacketTraits<ExpUpdate> {
    using Body = ExpBytes; static constexpr PacketType Opcode = PacketType::S2C_ExpUpdate64;
};
template<> struct PacketTraits<MonsterDeath> {
    using Body = DeathBytes; static constexpr PacketType Opcode = PacketType::S2C_MonsterDie64;
};
template<> struct PacketTraits<RankingEntry> {
    using Body = RankingBytes; static constexpr PacketType Opcode = PacketType::S2C_LeaderboardEntry64;
};
template<> struct PacketTraits<MonsterSpawn> {
    using Body = SpawnBytes; static constexpr PacketType Opcode = PacketType::S2C_MonsterSpawnV2;
};
inline constexpr std::size_t HeaderBytes = 6;
static_assert(sizeof(PacketHeader) == HeaderBytes, "Legacy frame header must stay six bytes");
template<class Payload> struct EncodedFrame {
    static constexpr std::size_t BodySize = std::tuple_size<typename PacketTraits<Payload>::Body>::value;
    static constexpr PacketType Opcode = PacketTraits<Payload>::Opcode;
    std::array<uint8_t,HeaderBytes+BodySize> bytes{};
};
namespace detail {
template<class Payload>
inline void PutFrame(const typename PacketTraits<Payload>::Body& body, EncodedFrame<Payload>& out)
{
    Put(out.bytes.data(),uint16_t(PacketTraits<Payload>::Opcode),2);
    Put(out.bytes.data()+2,body.size(),4);
    std::memcpy(out.bytes.data()+HeaderBytes,body.data(),body.size());
}
template<class Payload>
inline const uint8_t* FrameBody(uint32_t build, const void* data, std::size_t size)
{
    if (!Supports(build) || !data || size != EncodedFrame<Payload>{}.bytes.size()) return nullptr;
    const auto* p = static_cast<const uint8_t*>(data);
    if (Get(p,2) != uint16_t(PacketTraits<Payload>::Opcode) || Get(p+2,4) != EncodedFrame<Payload>::BodySize) return nullptr;
    return p+HeaderBytes;
}
}
inline bool EncodeFrame(uint32_t build, const ExpUpdate& v, EncodedFrame<ExpUpdate>& out)
{
    out = {}; ExpBytes body{};
    if (!EncodeExp(build,v,body)) return false;
    detail::PutFrame(body,out); return true;
}
inline bool EncodeFrame(uint32_t build, const MonsterDeath& v, EncodedFrame<MonsterDeath>& out)
{
    out = {}; DeathBytes body{};
    if (!EncodeDeath(build,v,body)) return false;
    detail::PutFrame(body,out); return true;
}
inline bool EncodeFrame(uint32_t build, const RankingEntry& v, EncodedFrame<RankingEntry>& out)
{
    out = {}; RankingBytes body{};
    if (!EncodeRanking(build,v,body)) return false;
    detail::PutFrame(body,out); return true;
}
template<class KnownType>
inline bool EncodeFrame(uint32_t build, const MonsterSpawn& v, EncodedFrame<MonsterSpawn>& out, const KnownType& known)
{
    out = {}; SpawnBytes body{};
    if (!EncodeSpawn(build,v,body,known)) return false;
    detail::PutFrame(body,out); return true;
}
inline bool DecodeFrame(uint32_t build, const void* data, std::size_t size, ExpUpdate& out)
{
    const auto* body = detail::FrameBody<ExpUpdate>(build,data,size);
    if (!body) { out = {}; return false; }
    return DecodeExp(build,body,ExpBytes{}.size(),out);
}
inline bool DecodeFrame(uint32_t build, const void* data, std::size_t size, MonsterDeath& out)
{
    const auto* body = detail::FrameBody<MonsterDeath>(build,data,size);
    if (!body) { out = {}; return false; }
    return DecodeDeath(build,body,DeathBytes{}.size(),out);
}
inline bool DecodeFrame(uint32_t build, const void* data, std::size_t size, RankingEntry& out)
{
    const auto* body = detail::FrameBody<RankingEntry>(build,data,size);
    if (!body) { out = {}; return false; }
    return DecodeRanking(build,body,RankingBytes{}.size(),out);
}
template<class KnownType>
inline bool DecodeFrame(uint32_t build, const void* data, std::size_t size, MonsterSpawn& out, const KnownType& known)
{
    const auto* body = detail::FrameBody<MonsterSpawn>(build,data,size);
    if (!body) { out = {}; return false; }
    return DecodeSpawn(build,body,SpawnBytes{}.size(),out,known);
}
} // namespace GameplayV2Wire
