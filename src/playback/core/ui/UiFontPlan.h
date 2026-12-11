#pragma once

#include "playback/ports/PlatformHost.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace playback::core::ui {

inline constexpr uint16_t kLucideIconRangeMin     = 0xe000;
inline constexpr uint16_t kLucideIconRangeMax     = 0xe6ff;
inline constexpr float    kLucideIconGlyphOffsetY = 3.0f;

enum class UiFontGlyphSet : uint8_t { DefaultLatin, ChineseSimplifiedCommon, LucideIcons };

struct UiFontCandidate {
    std::string    pathUtf8;
    UiFontGlyphSet glyphSet{UiFontGlyphSet::DefaultLatin};
    int            preferredFontNo{0};
    int            fallbackFontNo{0};
    float          glyphOffsetY{0.0f};
    float          fixedAdvanceX{0.0f};
};

struct UiFontPlan {
    float                          baseFontSize{18.0f};
    std::vector<UiFontCandidate>   primaryCandidates;
    std::vector<UiFontCandidate>   cjkCandidates;
    std::optional<UiFontCandidate> iconFont;
    std::string                    iconFontDisplayPath;
};

using PathExistsFn = std::function<bool(std::filesystem::path const&)>;

[[nodiscard]] bool isNotoCjkTtc(std::filesystem::path const& path);

[[nodiscard]] UiFontPlan
buildUiFontPlan(ports::UiFontPaths const& paths, float baseFontSize, PathExistsFn existsFn = {});

} // namespace playback::core::ui
