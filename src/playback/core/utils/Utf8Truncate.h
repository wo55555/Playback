#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace playback::core::utils {

// Truncates input to at most maxBytes on a UTF-8 code-point boundary while stripping
// invalid UTF-8 byte sequences (overlong encodings, surrogates, > U+10FFFF, stray
// continuations, truncated trailing sequences) so nlohmann::json::dump() never throws.
[[nodiscard]] inline std::string truncateUtf8Bytes(std::string_view input, std::size_t maxBytes) {
    std::string out;
    if (maxBytes == 0 || input.empty()) return out;
    out.reserve(input.size() < maxBytes ? input.size() : maxBytes);

    std::size_t i = 0;
    while (i < input.size()) {
        auto const b0 = static_cast<std::uint8_t>(input[i]);
        if (b0 <= 0x7Fu) {
            if (out.size() + 1 > maxBytes) break;
            out.push_back(static_cast<char>(b0));
            ++i;
            continue;
        }

        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 < input.size()) {
                auto const b1 = static_cast<std::uint8_t>(input[i + 1]);
                if ((b1 & 0xC0u) == 0x80u) {
                    if (out.size() + 2 > maxBytes) break;
                    out.append(input.data() + i, 2);
                    i += 2;
                    continue;
                }
            }
            ++i;
            continue;
        }

        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 < input.size()) {
                auto const b1 = static_cast<std::uint8_t>(input[i + 1]);
                auto const b2 = static_cast<std::uint8_t>(input[i + 2]);
                bool const b1Valid =
                    b0 == 0xE0u ? (b1 >= 0xA0u && b1 <= 0xBFu)
                  : b0 == 0xEDu ? (b1 >= 0x80u && b1 <= 0x9Fu)
                                : ((b1 & 0xC0u) == 0x80u);
                if (b1Valid && (b2 & 0xC0u) == 0x80u) {
                    if (out.size() + 3 > maxBytes) break;
                    out.append(input.data() + i, 3);
                    i += 3;
                    continue;
                }
            }
            ++i;
            continue;
        }

        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 < input.size()) {
                auto const b1 = static_cast<std::uint8_t>(input[i + 1]);
                auto const b2 = static_cast<std::uint8_t>(input[i + 2]);
                auto const b3 = static_cast<std::uint8_t>(input[i + 3]);
                bool const b1Valid =
                    b0 == 0xF0u ? (b1 >= 0x90u && b1 <= 0xBFu)
                  : b0 == 0xF4u ? (b1 >= 0x80u && b1 <= 0x8Fu)
                                : ((b1 & 0xC0u) == 0x80u);
                if (b1Valid && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
                    if (out.size() + 4 > maxBytes) break;
                    out.append(input.data() + i, 4);
                    i += 4;
                    continue;
                }
            }
            ++i;
            continue;
        }

        // Invalid lead byte or stray continuation byte (b0 & 0xC0) == 0x80.
        ++i;
    }

    return out;
}

// Normalizes a world display name: replaces ASCII control chars (< 0x20 or 0x7F)
// with ' ', preserves valid UTF-8 (including '/' and '\\'), truncates on a UTF-8
// boundary to maxBytes, trims leading/trailing ASCII spaces, and falls back to
// "Playback Replay" if empty or "."/"..".
[[nodiscard]] inline std::string sanitizeWorldDisplayName(std::string_view input, std::size_t maxBytes = 256) {
    constexpr std::string_view kFallback = "Playback Replay";

    std::string normalized;
    normalized.reserve(input.size());
    for (char ch : input) {
        auto const byte = static_cast<std::uint8_t>(ch);
        normalized.push_back((byte < 0x20u || byte == 0x7Fu) ? ' ' : ch);
    }

    auto const trimSpaces = [](std::string_view view) noexcept -> std::string_view {
        auto const first = view.find_first_not_of(' ');
        if (first == std::string_view::npos) return {};
        auto const last = view.find_last_not_of(' ');
        return view.substr(first, last - first + 1);
    };

    std::string truncated = truncateUtf8Bytes(trimSpaces(normalized), maxBytes);
    auto const  trimmed   = trimSpaces(truncated);
    if (trimmed.empty() || trimmed == "." || trimmed == "..") return truncateUtf8Bytes(kFallback, maxBytes);
    return std::string(trimmed);
}

} // namespace playback::core::utils
