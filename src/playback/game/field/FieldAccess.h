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

// Tag must define `static constexpr std::string_view key` and `using value_type = ...`.
template <class Tag, class Obj>
[[nodiscard]] auto& ref(Obj& object) noexcept {
    auto const off = offsetOf(Tag::key);
    assert(off.has_value());
    using Value = typename Tag::value_type;
    if constexpr (std::is_const_v<Obj>) {
        return atOffset<Value>(static_cast<void const*>(&object), *off);
    } else {
        return atOffset<Value>(static_cast<void*>(&object), *off);
    }
}

} // namespace playback::game::field
