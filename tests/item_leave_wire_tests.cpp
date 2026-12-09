#include "PacketValidation.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

int main()
{
    static_assert(static_cast<uint16_t>(PacketType::S2C_ItemLeave) == 1040, "ItemLeave packet id");
    static_assert(sizeof(S2C_ItemLeave) == sizeof(uint32_t), "ItemLeave fixed body");
    int checks = 0;
    int failures = 0;
    const auto check = [&](bool valid) { ++checks; if (!valid) ++failures; };
    const S2C_ItemLeave valid{0x12345678};
    std::array<char, sizeof(valid) + 2> bytes{};
    // Misaligned wire storage is read through memcpy, never a struct cast.
    std::memcpy(bytes.data() + 1, &valid, sizeof valid);
    check(PacketValidation::ValidItemLeavePayload(bytes.data() + 1, sizeof valid));
    check(!PacketValidation::ValidItemLeavePayload(nullptr, sizeof valid));
    for (std::size_t n = 0; n < sizeof valid; ++n)
        check(!PacketValidation::ValidItemLeavePayload(bytes.data() + 1, n));
    check(!PacketValidation::ValidItemLeavePayload(bytes.data() + 1, sizeof valid + 1));
    const S2C_ItemLeave zero{};
    check(!PacketValidation::ValidItemLeavePayload(reinterpret_cast<const char*>(&zero), sizeof zero));
    const S2C_ItemLeave maximum{UINT32_MAX};
    check(PacketValidation::ValidItemLeavePayload(reinterpret_cast<const char*>(&maximum), sizeof maximum));
    std::size_t clientSize = 0;
    check(!PacketValidation::ExpectedClientPayloadSize(PacketType::S2C_ItemLeave, clientSize));
    std::printf("item_leave_wire: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
