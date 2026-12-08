#pragma once

#include "ChatTextRules.h"
#include "Protocol.h"
#include <cstring>

namespace SocialPlayerRules {
inline bool Zeros(const char* bytes, size_t size)
{
    for (size_t i = 0; i < size; ++i) if (bytes[i] != 0) return false;
    return true;
}
inline bool Name(const char (&name)[32])
{
    const char* end = static_cast<const char*>(std::memchr(name,0,sizeof name));
    if (!end) return false;
    const size_t size = size_t(end-name);
    if (size < 2 || size > 15 || !Zeros(end,sizeof name-size)) return false;
    for (size_t i = 0; i < size; ++i) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}
inline bool Text(const char (&text)[512],uint16_t size)
{
    return size > 0 && size <= sizeof text && ChatTextRules::Valid(std::string_view(text,size)) &&
           Zeros(text+size,sizeof text-size);
}
inline bool Valid(const C2S_SocialCapabilities& p) { return p.version == 1; }
inline bool Valid(const C2S_SocialReceipt& p)
{ return p.world && p.recipientCharacter && (p.serverHi | p.serverLo) && p.recipientSeq; }
inline bool Valid(const C2S_SocialPublish& p)
{
    return Text(p.text,p.textLength) && ((p.scope == 1 && Name(p.targetName)) ||
                                       (p.scope == 2 && Zeros(p.targetName,sizeof p.targetName)));
}
inline bool Valid(const S2C_SocialDelivery& p)
{
    return p.world && p.recipientCharacter && p.senderCharacter && (p.serverHi | p.serverLo) && p.recipientSeq &&
           p.target && Name(p.senderName) && Text(p.text,p.textLength) &&
           ((p.scope == 1 && p.target == p.recipientCharacter) || p.scope == 2);
}
inline bool Valid(const S2C_SocialReady& p)
{ return p.version == 1 ? p.world && p.character : p.version == 0 && p.world == 0 && p.character == 0; }
} // namespace SocialPlayerRules
