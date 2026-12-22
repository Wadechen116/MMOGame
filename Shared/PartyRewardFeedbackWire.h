#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
namespace PartyRewardFeedbackWire {
// Candidate only. No Protocol.h registration or implicit capability activation.
inline constexpr uint16_t CandidateOpcode = 1054;
inline constexpr uint16_t Version = 1;
struct Receipt {
 uint16_t flags = 0;
 uint64_t requestHi = 0, requestLo = 0, sequence = 0, experience = 0;
 uint32_t gold = 0;
};
struct Context {
 uint32_t acceptedBuild = 0, schema = 0;
 uint16_t negotiatedVersion = 0;
 bool current = false, live = false, entered = false;
};
inline bool Allowed(const Context& c) {
 return c.acceptedBuild == 2 && c.schema == 17 && c.negotiatedVersion == Version && c.current && c.live && c.entered;
}
inline bool Valid(const Receipt& r) {
 return (r.flags & ~uint16_t(3)) == 0 && (r.requestHi || r.requestLo) && r.sequence &&
        r.experience <= uint64_t((std::numeric_limits<int64_t>::max)());
}
using Bytes = std::array<uint8_t,40>;
namespace detail {
inline void Put(uint8_t* p,uint64_t n,unsigned count) { for(unsigned i=0;i<count;++i)p[i]=uint8_t(n>>(8*i)); }
inline uint64_t Get(const uint8_t* p,unsigned count) { uint64_t n=0;for(unsigned i=0;i<count;++i)n|=uint64_t(p[i])<<(8*i);return n; }
}
inline bool Encode(const Context& c,const Receipt& r,Bytes& out) {
 out={};if(!Allowed(c)||!Valid(r))return false;
 detail::Put(out.data(),Version,2);detail::Put(out.data()+2,r.flags,2);
 detail::Put(out.data()+4,r.requestHi,8);detail::Put(out.data()+12,r.requestLo,8);
 detail::Put(out.data()+20,r.sequence,8);detail::Put(out.data()+28,r.experience,8);
 detail::Put(out.data()+36,r.gold,4);return true;
}
inline bool Decode(const Context& c,const void* data,std::size_t size,Receipt& out) {
 out={};if(!Allowed(c)||!data||size!=Bytes{}.size())return false;
 const auto* p=static_cast<const uint8_t*>(data);if(detail::Get(p,2)!=Version)return false;
 Receipt r;r.flags=uint16_t(detail::Get(p+2,2));r.requestHi=detail::Get(p+4,8);r.requestLo=detail::Get(p+12,8);
 r.sequence=detail::Get(p+20,8);r.experience=detail::Get(p+28,8);r.gold=uint32_t(detail::Get(p+36,4));
 if(!Valid(r))return false;
 out=r;return true;
}
}
