#pragma once
// GM (game master) chat commands: pure parsing / permission / rate-limit / text rules (owner: Claude lane).
// Execution lives in GameServer (GmExecute*), which owns the world state. Nothing here touches the network or DB.
//
// Entry: a C2S_Chat message starting with '/' is a command attempt. It is NEVER relayed to anyone. The sender gets
// one S2C_ChatMessage (channel System, senderId 0, senderName kReplySender) and one audit line is written, whatever
// the outcome (non-GM, switch off, rate limited, unknown, permission, bad argument, ok).
// Permission: PlayerEntity::gmLevel, loaded at login from gm_accounts by the authenticated permanent account id.
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace mmo::core::gm {

enum class Cmd : uint8_t { Help, God, Money, Stat, Heal, Level, Item, Goto, Speed, Spawn, Kill, Summon, Kick, Announce, Hide };

struct CmdInfo {
    Cmd cmd;
    const char* name;      // without the '/'
    uint8_t minLevel;      // 1 = self commands, 2 = commands acting on others / everyone
    const char* usage;
};

inline const std::vector<CmdInfo>& Table()
{
    static const std::vector<CmdInfo> t = {
        { Cmd::Help, "help", 1, "/help" },
        { Cmd::God, "god", 1, "/god on|off" },
        { Cmd::Money, "money", 1, "/money <0-4294967295>" },
        { Cmd::Stat, "stat", 1, "/stat <hp|mp|exp|attack|defense> <value|max>" },
        { Cmd::Heal, "heal", 1, "/heal" },
        { Cmd::Level, "level", 1, "/level <1-100>" },
        { Cmd::Item, "item", 1, "/item <itemId> [count 1-50]" },
        { Cmd::Goto, "goto", 1, "/goto <mapId> <x> <y>" },
        { Cmd::Speed, "speed", 1, "/speed <1-10> (server movement allowance only; client speed unchanged)" },
        { Cmd::Spawn, "spawn", 1, "/spawn <monsterType 0-6> [count 1-50]" },
        { Cmd::Kill, "kill", 1, "/kill" },
        { Cmd::Hide, "hide", 1, "/hide on|off" },
        { Cmd::Summon, "summon", 2, "/summon <name>" },
        { Cmd::Kick, "kick", 2, "/kick <name>" },
        { Cmd::Announce, "announce", 2, "/announce <text>" },
    };
    return t;
}

inline const CmdInfo* Find(const std::string& name)
{
    for (const auto& c : Table())
        if (name == c.name) return &c;
    return nullptr;
}

constexpr const char* kReplySender = "[GM]";
constexpr const char* kAnnounceSender = "[Announcement]";
constexpr size_t kMaxAnnounceBytes = 200;    // UTF-8 bytes of /announce text (S2C message field is 256)
constexpr uint32_t kMaxSpawnPerCommand = 50;
constexpr size_t kMaxSpawnedTotal = 500;     // GM-spawned monsters alive or dead per process
constexpr uint32_t kMaxItemsPerCommand = 50;
constexpr float kMinSpeed = 1.0f, kMaxSpeed = 10.0f;
constexpr float kKillRange = 10.0f;          // /kill: nearest alive monster within this many tiles
constexpr int32_t kMaxStatValue = 1000000;   // /stat attack|defense upper bound
constexpr uint32_t kRateWindowMs = 1000;
constexpr uint32_t kRatePerWindow = 10;      // '/' messages per session per window (refusals beyond are audited)
constexpr size_t kAuditKeep = 1024;          // in-memory audit ring (tests / diagnostics); every line is also printed

// Splits on ASCII spaces; at most maxTokens tokens (the last keeps nothing beyond: extra tokens -> size > max).
inline std::vector<std::string> Tokenize(const std::string& s, size_t maxTokens = 8)
{
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size() && out.size() <= maxTokens) {
        while (i < s.size() && s[i] == ' ') ++i;
        if (i >= s.size()) break;
        size_t j = i;
        while (j < s.size() && s[j] != ' ') ++j;
        out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

inline std::string Lower(std::string s)
{
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// Decimal digits only (no sign, no spaces), value <= max. Leading zeros allowed; at most 20 digits.
inline bool ParseU64(const std::string& s, uint64_t max, uint64_t& out)
{
    if (s.empty() || s.size() > 20) return false;
    uint64_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = uint64_t(c - '0');
        if (v > (UINT64_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    if (v > max) return false;
    out = v;
    return true;
}

// "-<digit>...": a negative number (refused with a specific message instead of "not a number").
inline bool IsNegativeNumber(const std::string& s) { return s.size() >= 2 && s[0] == '-' && std::isdigit((unsigned char)s[1]); }

// Finite decimal float: [-]digits[.digits]; nothing else (no exponent, inf, nan, hex).
inline bool ParseFloat(const std::string& s, float& out)
{
    if (s.empty() || s.size() > 16) return false;
    size_t i = s[0] == '-' ? 1 : 0;
    bool digits = false, dot = false;
    for (; i < s.size(); ++i) {
        if (std::isdigit((unsigned char)s[i])) digits = true;
        else if (s[i] == '.' && !dot) dot = true;
        else return false;
    }
    if (!digits) return false;
    const double v = std::strtod(s.c_str(), nullptr);
    if (!std::isfinite(v) || v > 1e7 || v < -1e7) return false;
    out = (float)v;
    return true;
}

// Strict UTF-8 (no overlongs, no surrogates, <= U+10FFFF) without C0 controls / DEL.
inline bool ValidAnnounceText(const std::string& s)
{
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) return false;
        if (c < 0x80) { ++i; continue; }
        int n = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { n = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { n = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { n = 3; cp = c & 0x07; }
        else return false;
        if (i + (size_t)n >= s.size()) return false;
        for (int k = 1; k <= n; ++k) {
            const unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if ((n == 1 && cp < 0x80) || (n == 2 && cp < 0x800) || (n == 3 && cp < 0x10000)) return false;
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        if (cp >= 0x80 && cp < 0xA0) return false;  // C1 controls
        i += (size_t)n + 1;
    }
    return true;
}

// Printable-ASCII copy for logs and reply echoes: every other byte (controls, quotes, backslash, non-ASCII)
// becomes '?', at most maxBytes bytes. Audit lines therefore stay one line and unambiguous.
inline std::string Sanitize(const char* text, size_t maxBytes)
{
    std::string out;
    for (size_t i = 0; text && text[i] && out.size() < maxBytes; ++i) {
        const unsigned char c = (unsigned char)text[i];
        out.push_back((c >= 0x20 && c < 0x7F && c != '"' && c != '\\') ? (char)c : '?');
    }
    return out;
}

// Fixed-window limiter, one per session. Allow() counts the attempt (allowed or not).
struct RateWindow {
    uint64_t windowStart = 0;
    uint32_t count = 0;
    bool Allow(uint64_t now)
    {
        if (now < windowStart || now - windowStart >= kRateWindowMs) { windowStart = now; count = 0; }
        if (count >= kRatePerWindow) return false;
        ++count;
        return true;
    }
};

}  // namespace mmo::core::gm
