#pragma once

#include <bit>
#include <cstdint>
#include <type_traits>

namespace playback::runtime {

// Game functions the 26.60 SDK declares but does not export.
enum class GameFunction : uint8_t {
    NetworkItemStackDescriptorGetItemStack,
    ContainerScreenIsStillValid,
    BgfxContextShutdownBegin,
    GameRulesSetGameRule,
    Count,
};

// The function's address in the supported game build, or 0 for every function in any other build.
[[nodiscard]] uintptr_t gameAddress(GameFunction function);

// Members must be called as members: a class return goes through a hidden pointer after `this`.
template <class Fn>
    requires(std::is_member_function_pointer_v<Fn> && sizeof(Fn) == sizeof(uintptr_t))
[[nodiscard]] Fn gameMember(GameFunction function) {
    return std::bit_cast<Fn>(gameAddress(function));
}

} // namespace playback::runtime
