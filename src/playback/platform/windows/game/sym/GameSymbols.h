#pragma once

#include "playback/compat/AbiCompat.h"
#include "playback/profiles/GameSymbolKeys.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace playback::game::sym {

struct VerifiedGameImage {
    uintptr_t base{0};
    size_t    size{0};
};

// Verifies the active target's binary fingerprint (when specified) and returns the game image base and size, or {} on
// mismatch.
[[nodiscard]] VerifiedGameImage verifiedGameImage() noexcept;

// Verifies the active target's binary fingerprint (when specified) and returns the game image base, or 0 on mismatch.
[[nodiscard]] uintptr_t verifiedGameImageBase() noexcept;

// Resolves a named symbol from activeTargetProfile(), returning 0 if unbound or if the binary fingerprint mismatches.
[[nodiscard]] uintptr_t resolveAddress(std::string_view key) noexcept;

template <class Fn>
    requires std::is_function_v<std::remove_pointer_t<Fn>>
[[nodiscard]] Fn resolveFunction(std::string_view key) noexcept {
    return reinterpret_cast<Fn>(resolveAddress(key));
}

// Members must be invoked as members: a class return goes through a hidden pointer after `this`.
template <class Fn>
    requires std::is_member_function_pointer_v<Fn>
[[nodiscard]] Fn resolveMember(std::string_view key) noexcept {
    return playback::game::compat::makeMemberFnPtr<Fn>(resolveAddress(key));
}

// Explicit optional-resolution helpers for callsites that provide a sanctioned non-symbol fallback.
[[nodiscard]] inline uintptr_t resolveOptionalAddress(std::string_view key) noexcept { return resolveAddress(key); }

template <class Fn>
    requires std::is_function_v<std::remove_pointer_t<Fn>>
[[nodiscard]] Fn resolveOptionalFunction(std::string_view key) noexcept {
    return resolveFunction<Fn>(key);
}

template <class Fn>
    requires std::is_member_function_pointer_v<Fn>
[[nodiscard]] Fn resolveOptionalMember(std::string_view key) noexcept {
    return resolveMember<Fn>(key);
}

} // namespace playback::game::sym

namespace playback::game::sig {

// Returns the byte signature pattern bound for `key` in activeTargetProfile(), or empty if unbound.
[[nodiscard]] std::string_view signaturePattern(std::string_view key) noexcept;

} // namespace playback::game::sig
