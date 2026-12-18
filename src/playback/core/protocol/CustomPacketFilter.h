#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace playback::packet {

// Matches ll::network::makePacketRuntimeId (FNV-1a 64-bit + HashCombiner on non-zero version).
[[nodiscard]] constexpr uint64_t hashCustomPacketId(std::string_view id, uint32_t version = 0) noexcept {
    uint64_t           hash  = 0xcbf29ce484222325ull;
    constexpr uint64_t prime = 0x100000001b3ull;
    for (char c : id) {
        hash ^= static_cast<uint64_t>(c);
        hash *= prime;
    }
    if (version == 0) return hash;
    size_t seed  = static_cast<size_t>(hash);
    seed        ^= static_cast<size_t>(version) + 0x9e3779b9ull + (seed << 6ull) + (seed >> 2ull);
    return static_cast<uint64_t>(seed);
}

[[nodiscard]] inline std::optional<uint64_t> parseCustomPacketRuntimeId(std::string_view spec) noexcept {
    auto const isSpace = [](char c) noexcept {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
    };
    while (!spec.empty() && isSpace(spec.front())) spec.remove_prefix(1);
    while (!spec.empty() && isSpace(spec.back())) spec.remove_suffix(1);
    if (spec.empty()) return std::nullopt;

    if (spec.starts_with("0x") || spec.starts_with("0X")) {
        auto const hex = spec.substr(2);
        if (hex.empty()) return std::nullopt;
        uint64_t value{};
        auto const [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), value, 16);
        if (ec != std::errc{} || ptr != hex.data() + hex.size()) return std::nullopt;
        return value;
    }

    if (auto const atPos = spec.rfind('@'); atPos != std::string_view::npos) {
        auto const verStr = spec.substr(atPos + 1);
        if (!verStr.empty()) {
            uint32_t version{};
            auto const [ptr, ec] = std::from_chars(verStr.data(), verStr.data() + verStr.size(), version, 10);
            if (ec == std::errc{} && ptr == verStr.data() + verStr.size()) {
                auto const name = spec.substr(0, atPos);
                if (name.empty()) return std::nullopt;
                return hashCustomPacketId(name, version);
            }
        }
    }

    return hashCustomPacketId(spec, 0);
}

[[nodiscard]] constexpr std::optional<uint64_t> extractRuntimePacketId(std::string_view payload) noexcept {
    if (payload.size() < sizeof(uint64_t)) return std::nullopt;
    uint64_t runtimeId = 0;
    for (size_t i = 0; i < sizeof(uint64_t); ++i) {
        runtimeId |= static_cast<uint64_t>(static_cast<uint8_t>(payload[i])) << (i * 8);
    }
    return runtimeId;
}

} // namespace playback::packet
