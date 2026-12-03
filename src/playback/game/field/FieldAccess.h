#pragma once

#include "playback/profiles/TargetProfile.h"

#include <cassert>
#include <cstddef>
#include <optional>
#include <string_view>

namespace playback::game::field {

[[nodiscard]] inline std::optional<std::size_t> offsetOf(std::string_view key) noexcept {
    auto const* binding = profiles::activeTargetProfile().findField(key);
    if (!binding || binding->offset == static_cast<std::size_t>(-1)) {
        return std::nullopt;
    }
    return binding->offset;
}

template <class T>
[[nodiscard]] T& atOffset(void* base, std::size_t byteOffset) noexcept {
    assert(base != nullptr);
    return *reinterpret_cast<T*>(reinterpret_cast<std::byte*>(base) + byteOffset);
}

template <class T>
[[nodiscard]] T const& atOffset(void const* base, std::size_t byteOffset) noexcept {
    assert(base != nullptr);
    return *reinterpret_cast<T const*>(reinterpret_cast<std::byte const*>(base) + byteOffset);
}

} // namespace playback::game::field
