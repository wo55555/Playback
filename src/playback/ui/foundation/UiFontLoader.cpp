#include "playback/ui/foundation/UiFontLoader.h"

#include "playback/core/ui/UiFontPlan.h"
#include "playback/game/System.h"
#include "playback/ui/HostUi.h"
#include "playback/utils/Log.h"

#include "imgui.h"
#if defined(IMGUI_ENABLE_FREETYPE)
#include "misc/freetype/imgui_freetype.h"
#endif

#include <string>

namespace playback::ui {

void applyUiFontPlan(ImGuiIO& io, core::ui::UiFontPlan const& plan) {
#if defined(IMGUI_ENABLE_FREETYPE)
    io.Fonts->FontLoaderFlags = ImGuiFreeTypeLoaderFlags_LightHinting;
#endif

    ImFont*     font = nullptr;
    std::string loadedPath;

    for (auto const& c : plan.primaryCandidates) {
        if (c.pathUtf8.empty()) continue;
        font = io.Fonts->AddFontFromFileTTF(c.pathUtf8.c_str(), plan.baseFontSize);
        if (font) {
            loadedPath = c.pathUtf8;
            break;
        }
    }

    auto tryAddCjk = [&](std::string const& pathUtf8, bool merge, int fontNo) -> ImFont* {
        ImFontConfig cjkCfg;
        cjkCfg.MergeMode = merge;
        cjkCfg.FontNo    = fontNo;
        return io.Fonts->AddFontFromFileTTF(
            pathUtf8.c_str(),
            plan.baseFontSize,
            &cjkCfg,
            io.Fonts->GetGlyphRangesChineseSimplifiedCommon()
        );
    };

    for (auto const& c : plan.cjkCandidates) {
        if (c.pathUtf8.empty() || c.pathUtf8 == loadedPath) continue;

        bool const merge        = (font != nullptr);
        int        loadedFontNo = c.preferredFontNo;
        ImFont*    added        = tryAddCjk(c.pathUtf8, merge, c.preferredFontNo);
        if (!added && c.fallbackFontNo != c.preferredFontNo) {
            loadedFontNo = c.fallbackFontNo;
            added        = tryAddCjk(c.pathUtf8, merge, c.fallbackFontNo);
        }
        if (added) {
            if (!font) {
                font       = added;
                loadedPath = c.pathUtf8;
            } else {
                log::info(
                    game::activeContext(),
                    "Merged CJK fallback font from {} (FontNo={})",
                    c.pathUtf8,
                    loadedFontNo
                );
            }
            break;
        }
    }

    if (font) {
        io.FontDefault = font;
        log::info(game::activeContext(), "Loaded replay UI font from {}", loadedPath);
    } else {
        io.Fonts->AddFontDefault();
        log::warn(game::activeContext(), "No system UI font loaded; using ImGui default font");
    }

    bool iconLoaded = false;
    if (plan.iconFont.has_value() && !plan.iconFont->pathUtf8.empty()) {
        auto const&  icon = *plan.iconFont;
        ImFontConfig cfg;
        cfg.MergeMode        = true;
        cfg.GlyphOffset.y    = icon.glyphOffsetY;
        cfg.GlyphMinAdvanceX = icon.fixedAdvanceX;
        cfg.GlyphMaxAdvanceX = icon.fixedAdvanceX;
        static constexpr ImWchar kIconRange[]{
            core::ui::kLucideIconRangeMin,
            core::ui::kLucideIconRangeMax,
            0,
        };
        iconLoaded =
            io.Fonts->AddFontFromFileTTF(icon.pathUtf8.c_str(), plan.baseFontSize, &cfg, kIconRange) != nullptr;
    }
    if (!plan.iconFontDisplayPath.empty() && !iconLoaded) {
        log::warn(game::activeContext(), "Unable to load replay icon font from {}", plan.iconFontDisplayPath);
    }
}

void loadReplayUiFonts(ImGuiIO& io, float baseFontSize) {
    auto const plan = core::ui::buildUiFontPlan(ui::uiFontPaths(), baseFontSize);
    applyUiFontPlan(io, plan);
}

} // namespace playback::ui
