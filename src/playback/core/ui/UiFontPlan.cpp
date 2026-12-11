#include "playback/core/ui/UiFontPlan.h"

#include "playback/core/util/PathUtf8.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace playback::core::ui {

namespace {

constexpr float kDefaultBaseFontSize = 18.0f;

bool defaultPathExists(std::filesystem::path const& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path, ec) && !ec;
}

} // namespace

bool isNotoCjkTtc(std::filesystem::path const& path) {
    auto ext = util::pathToUtf8(path.extension());
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    if (ext != ".ttc") {
        return false;
    }
    auto const filename = util::pathToUtf8(path.filename());
    return filename.find("Noto") != std::string::npos && filename.find("CJK") != std::string::npos;
}

UiFontPlan buildUiFontPlan(ports::UiFontPaths const& paths, float baseFontSize, PathExistsFn existsFn) {
    UiFontPlan plan;
    plan.baseFontSize = (std::isfinite(baseFontSize) && baseFontSize > 0.0f) ? baseFontSize : kDefaultBaseFontSize;

    auto const checkExists = [&](std::filesystem::path const& path) -> bool {
        if (path.empty()) return false;
        return existsFn ? existsFn(path) : defaultPathExists(path);
    };

    std::unordered_set<std::string> seenPrimary;
    for (auto const& candidate : paths.primarySansFonts) {
        if (!checkExists(candidate)) continue;
        auto pathUtf8 = util::pathToUtf8(candidate);
        if (pathUtf8.empty() || !seenPrimary.insert(pathUtf8).second) continue;

        UiFontCandidate item;
        item.pathUtf8 = std::move(pathUtf8);
        item.glyphSet = UiFontGlyphSet::DefaultLatin;
        plan.primaryCandidates.push_back(std::move(item));
    }

    std::unordered_set<std::string> seenCjk;
    for (auto const& candidate : paths.cjkFonts) {
        if (!checkExists(candidate)) continue;
        auto pathUtf8 = util::pathToUtf8(candidate);
        if (pathUtf8.empty() || !seenCjk.insert(pathUtf8).second) continue;

        UiFontCandidate item;
        item.pathUtf8        = std::move(pathUtf8);
        item.glyphSet        = UiFontGlyphSet::ChineseSimplifiedCommon;
        item.preferredFontNo = isNotoCjkTtc(candidate) ? 2 : 0;
        item.fallbackFontNo  = 0;
        plan.cjkCandidates.push_back(std::move(item));
    }

    if (!paths.iconFont.empty()) {
        auto iconUtf8            = util::pathToUtf8(paths.iconFont);
        plan.iconFontDisplayPath = iconUtf8.empty() ? paths.iconFont.string() : iconUtf8;
        if (checkExists(paths.iconFont) && !iconUtf8.empty()) {
            UiFontCandidate icon;
            icon.pathUtf8      = std::move(iconUtf8);
            icon.glyphSet      = UiFontGlyphSet::LucideIcons;
            icon.glyphOffsetY  = kLucideIconGlyphOffsetY;
            icon.fixedAdvanceX = plan.baseFontSize;
            plan.iconFont      = std::move(icon);
        }
    }

    return plan;
}

} // namespace playback::core::ui
