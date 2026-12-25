#pragma once

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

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

[[nodiscard]] constexpr bool isNonZeroUuid(std::array<uint8_t, 16> const& uuid) noexcept {
    for (uint8_t const b : uuid) {
        if (b != 0u) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] inline bool isGameVersionAtLeast(std::string_view version, int minMinor) noexcept {
    if (version.empty()) {
        return true;
    }
    auto parsePart = [](std::string_view& sv, int& out) noexcept {
        if (sv.empty()) {
            return false;
        }
        auto const dotPos = sv.find('.');
        auto const token  = (dotPos == std::string_view::npos) ? sv : sv.substr(0, dotPos);
        if (token.empty()) {
            return false;
        }
        bool const  wildcard = (token.size() >= 2 && (token.back() == 'x' || token.back() == 'X'));
        auto const  numToken = wildcard ? token.substr(0, token.size() - 1) : token;
        auto const* begin    = numToken.data();
        auto const* end      = begin + numToken.size();
        auto const [ptr, ec] = std::from_chars(begin, end, out);
        if (ec != std::errc{} || ptr != end || out < 0) {
            return false;
        }
        if (wildcard) {
            out *= 10;
        }
        if (dotPos == std::string_view::npos) {
            sv = {};
        } else {
            sv.remove_prefix(dotPos + 1);
        }
        return true;
    };

    int major = 0;
    int minor = 0;
    if (!parsePart(version, major) || !parsePart(version, minor)) {
        return true;
    }
    if (major >= 26) {
        return major > 26 || minor >= minMinor;
    }
    int patch = 0;
    if (!parsePart(version, patch)) {
        return true;
    }
    if (major != 1) {
        return major > 1;
    }
    if (minor != 26) {
        return minor > 26;
    }
    return patch >= minMinor;
}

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
