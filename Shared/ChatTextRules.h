#pragma once

#include <cstdint>
#include <cstddef>
#include <string_view>

namespace ChatTextRules {
inline constexpr size_t MaxBytes = 512;
// Complete UTF-8 without C0/C1 controls, NUL, DEL, overlong encodings,
// surrogates or code points above U+10FFFF. Length is measured in bytes.
inline bool Valid(std::string_view text)
{
    if (text.empty() || text.size() > MaxBytes) return false;
    size_t i = 0;
    while (i < text.size()) {
        const auto first = static_cast<uint8_t>(text[i++]);
        if (first < 0x20 || first == 0x7f) return false;
        if (first < 0x80) continue;
        uint32_t code = 0, minimum = 0; unsigned continuation = 0;
        if (first >= 0xc2 && first <= 0xdf) { code = first & 31u; minimum = 0x80; continuation = 1; }
        else if (first >= 0xe0 && first <= 0xef) { code = first & 15u; minimum = 0x800; continuation = 2; }
        else if (first >= 0xf0 && first <= 0xf4) { code = first & 7u; minimum = 0x10000; continuation = 3; }
        else return false;
        if (text.size()-i < continuation) return false;
        for (unsigned k = 0; k < continuation; ++k) {
            const auto byte = static_cast<uint8_t>(text[i++]);
            if ((byte & 0xc0) != 0x80) return false;
            code = (code << 6) | (byte & 63u);
        }
        if (code < minimum || code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff) ||
            (code >= 0x80 && code <= 0x9f)) return false;
    }
    return true;
}
} // namespace ChatTextRules
