#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
namespace GuildInviteWire {
inline constexpr uint16_t Version=1;
inline constexpr uint32_t MaxTtlMs=60000;
struct Context { uint16_t negotiatedVersion=0; bool current=false,live=false,entered=false; };
inline bool Allowed(const Context& c) { return c.negotiatedVersion==Version && c.current && c.live && c.entered; }
struct Ready { uint16_t version=0; uint32_t ttlMs=0; uint8_t maxOutstanding=0; };
struct Notify { uint32_t inviteId=0,guildId=0,inviterAlias=0,ttlMs=0; std::array<char,32> guildName{},inviterName{}; };
struct Reply { uint32_t inviteId=0; uint8_t accept=0; };
struct Closed { uint32_t inviteId=0; uint8_t reason=0; };
namespace detail {
inline void Put(uint8_t* p,uint32_t v,unsigned n) { for(unsigned i=0;i<n;++i)p[i]=uint8_t(v>>(8*i)); }
inline uint32_t Get(const uint8_t* p,unsigned n) { uint32_t v=0;for(unsigned i=0;i<n;++i)v|=uint32_t(p[i])<<(8*i);return v; }
// Strict UTF-8, nonempty, NUL-terminated, and canonical zero padding.
inline bool Name(const std::array<char,32>& a) {
 const auto* p=reinterpret_cast<const uint8_t*>(a.data());std::size_t n=0;while(n<32 && p[n])++n;
 if(!n || n==32)return false;
 for(std::size_t i=n;i<32;++i)if(p[i])return false;
 for(std::size_t i=0;i<n;) {
  const uint8_t c=p[i++];if(c<0x80)continue;
  unsigned tail=0;uint32_t v=0,min=0;
  if(c>=0xc2 && c<=0xdf){tail=1;v=c&31;min=0x80;}
  else if(c>=0xe0 && c<=0xef){tail=2;v=c&15;min=0x800;}
  else if(c>=0xf0 && c<=0xf4){tail=3;v=c&7;min=0x10000;}else return false;
  if(i+tail>n)return false;
  while(tail--){const uint8_t b=p[i++];if((b&0xc0)!=0x80)return false;v=(v<<6)|(b&63);}
  if(v<min || v>0x10ffff || (v>=0xd800 && v<=0xdfff))return false;
 }return true;
}
inline bool Input(const void* p,std::size_t n,std::size_t expected){return p && n==expected;}
}
inline bool Valid(const Ready& r){return (!r.version && !r.ttlMs && !r.maxOutstanding) || (r.version==Version && r.ttlMs==MaxTtlMs && r.maxOutstanding==5);}
inline bool Valid(const Notify& r){return r.inviteId && r.guildId && r.inviterAlias && r.ttlMs && r.ttlMs<=MaxTtlMs && detail::Name(r.guildName) && detail::Name(r.inviterName);}
inline bool DecodeCapabilities(const void* data,std::size_t n,uint16_t& version){version=0;if(!detail::Input(data,n,2))return false;version=uint16_t(detail::Get(static_cast<const uint8_t*>(data),2));return true;}
inline std::array<uint8_t,2> EncodeCapabilities(uint16_t version=Version){std::array<uint8_t,2> a{};detail::Put(a.data(),version,2);return a;}
inline bool EncodeReady(const Ready& r,std::array<uint8_t,7>& out){out={};if(!Valid(r))return false;detail::Put(out.data(),r.version,2);detail::Put(out.data()+2,r.ttlMs,4);out[6]=r.maxOutstanding;return true;}
inline bool DecodeReady(const void* data,std::size_t n,Ready& out){out={};if(!detail::Input(data,n,7))return false;const auto* p=static_cast<const uint8_t*>(data);Ready r{uint16_t(detail::Get(p,2)),detail::Get(p+2,4),p[6]};if(!Valid(r))return false;out=r;return true;}
inline bool EncodeNotify(const Context& c,const Notify& r,std::array<uint8_t,80>& out){out={};if(!Allowed(c)||!Valid(r))return false;detail::Put(out.data(),r.inviteId,4);detail::Put(out.data()+4,r.guildId,4);detail::Put(out.data()+8,r.inviterAlias,4);detail::Put(out.data()+12,r.ttlMs,4);std::memcpy(out.data()+16,r.guildName.data(),32);std::memcpy(out.data()+48,r.inviterName.data(),32);return true;}
inline bool DecodeNotify(const Context& c,const void* data,std::size_t n,Notify& out){out={};if(!Allowed(c)||!detail::Input(data,n,80))return false;const auto* p=static_cast<const uint8_t*>(data);Notify r;r.inviteId=detail::Get(p,4);r.guildId=detail::Get(p+4,4);r.inviterAlias=detail::Get(p+8,4);r.ttlMs=detail::Get(p+12,4);std::memcpy(r.guildName.data(),p+16,32);std::memcpy(r.inviterName.data(),p+48,32);if(!Valid(r))return false;out=r;return true;}
inline bool EncodeReply(const Reply& r,std::array<uint8_t,5>& out){out={};if(!r.inviteId || r.accept>1)return false;detail::Put(out.data(),r.inviteId,4);out[4]=r.accept;return true;}
inline bool DecodeReply(const void* data,std::size_t n,Reply& out){out={};if(!detail::Input(data,n,5))return false;const auto* p=static_cast<const uint8_t*>(data);Reply r{detail::Get(p,4),p[4]};if(!r.inviteId || r.accept>1)return false;out=r;return true;}
inline bool EncodeClosed(const Context& c,const Closed& r,std::array<uint8_t,5>& out){out={};if(!Allowed(c)||!r.inviteId || r.reason>4)return false;detail::Put(out.data(),r.inviteId,4);out[4]=r.reason;return true;}
inline bool DecodeClosed(const Context& c,const void* data,std::size_t n,Closed& out){out={};if(!Allowed(c)||!detail::Input(data,n,5))return false;const auto* p=static_cast<const uint8_t*>(data);Closed r{detail::Get(p,4),p[4]};if(!r.inviteId || r.reason>4)return false;out=r;return true;}
}
