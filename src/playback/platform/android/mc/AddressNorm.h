#pragma once

#include <cstdint>

namespace playback::platform::android::mc {

// Strip TBI/MTE tags only for address comparisons, range checks, image offset math,
// and symbol or vtable address resolution. Always preserve the original tagged
// pointer when dereferencing heap objects under MTE.
inline constexpr std::uintptr_t kAarch64AddressTagMask = 0x00FFFFFFFFFFFFFFULL;

[[nodiscard]] constexpr std::uintptr_t stripTag(std::uintptr_t addr) noexcept { return addr & kAarch64AddressTagMask; }

[[nodiscard]] inline std::uintptr_t stripTag(void const* ptr) noexcept {
    return stripTag(reinterpret_cast<std::uintptr_t>(ptr));
}

[[nodiscard]] constexpr std::uint8_t addressTag(std::uintptr_t addr) noexcept {
    return static_cast<std::uint8_t>((addr >> 56U) & 0xFFU);
}

[[nodiscard]] constexpr bool hasAddressTag(std::uintptr_t addr) noexcept { return addressTag(addr) != 0U; }

[[nodiscard]] constexpr bool
isNormalizedAddressInRange(std::uintptr_t addr, std::uintptr_t base, std::uintptr_t end) noexcept {
    auto const value = stripTag(addr);
    auto const first = stripTag(base);
    auto const last  = stripTag(end);
    return value != 0 && first < last && value >= first && value < last;
}

[[nodiscard]] constexpr bool normalizedAddressEquals(std::uintptr_t lhs, std::uintptr_t rhs) noexcept {
    return stripTag(lhs) == stripTag(rhs);
}

} // namespace playback::platform::android::mc
