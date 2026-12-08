#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>

namespace playback::core::protocol {

// Deterministic synthetic IDs assigned to the recorded local player across PC and Android replays.
inline constexpr uint64_t kRecordedPlayerRuntimeId = uint64_t{1} << 62;
inline constexpr int64_t  kRecordedPlayerUniqueId  = std::numeric_limits<int64_t>::max() - 1024;

// RFC 4122 v4-compatible deterministic fallback UUID bytes for synthetic recorded local player.
inline constexpr std::array<uint8_t, 16> kSyntheticRecordedPlayerUuid{
    0x50,
    0x42,
    0x52,
    0x45,
    0x43,
    0x50,
    0x4c,
    0x59,
    0x92,
    0x45,
    0x52,
    0x45,
    0x43,
    0x4f,
    0x52,
    0x44,
};

[[nodiscard]] inline std::string formatUuidString(std::array<uint8_t, 16> const& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out;
    out.reserve(36);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out.push_back('-');
        out.push_back(kHex[(bytes[i] >> 4) & 0x0F]);
        out.push_back(kHex[bytes[i] & 0x0F]);
    }
    return out;
}

} // namespace playback::core::protocol
