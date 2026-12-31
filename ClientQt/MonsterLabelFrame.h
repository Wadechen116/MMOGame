#pragma once

#include "UiLocalization.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace mmo::qtclient {
// Construct on the paint stack. Only requested label keys are translated;
// no translated value survives this frame or a later language replacement.
class MonsterLabelFrame {
public:
    const QString& Name(uint8_t type)
    {
        const std::size_t index = type < 7 ? std::size_t(type) : std::size_t(7);
        if (!values_[index]) values_[index].emplace(uiText(Sources[index]));
        return *values_[index];
    }
private:
    inline static constexpr std::array<const char*,8> Sources{{
        "Slime","Goblin","Skeleton","Orc","Demon","Dragon","Boss","Monster"}};
    std::array<std::optional<QString>,8> values_{};
};
} // namespace mmo::qtclient
