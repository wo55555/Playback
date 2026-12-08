#include "playback/editor/ui/components/FeedbackOverlay.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/MessageDialog.h"
#include "playback/editor/ui/iconfont.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

constexpr float kFadeInSeconds  = 0.12f;
constexpr float kFadeOutSeconds = 0.35f;

[[nodiscard]] ImU32 scaleAlpha(ImU32 color, float alphaScale) {
    int const baseAlpha = static_cast<int>((color >> IM_COL32_A_SHIFT) & 0xffu);
    int const scaled =
        static_cast<int>(std::lround(static_cast<float>(baseAlpha) * std::clamp(alphaScale, 0.0f, 1.0f)));
    return theme::withAlpha(color, std::clamp(scaled, 0, 255));
}

} // namespace

void drawFeedbackToast(state::feedback::ToastState const& toast, ImVec2 viewportPos, ImVec2 viewportSize) {
    if (!toast.visible || toast.message.empty() || toast.durationSec <= 0.0f) return;
    if (toast.elapsedSec >= toast.durationSec) return;

    float const fadeInAlpha  = toast.elapsedSec < kFadeInSeconds ? (toast.elapsedSec / kFadeInSeconds) : 1.0f;
    float const remaining    = toast.durationSec - toast.elapsedSec;
    float const fadeOutAlpha = remaining < kFadeOutSeconds ? (remaining / kFadeOutSeconds) : 1.0f;
    float const alpha        = std::clamp(std::min(fadeInAlpha, fadeOutAlpha), 0.0f, 1.0f);
    if (alpha <= 0.001f) return;

    if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) {
        if (ImGuiViewport const* vp = ImGui::GetMainViewport()) {
            viewportPos  = vp->Pos;
            viewportSize = vp->Size;
        }
    }
    if (viewportSize.x <= 0.0f || viewportSize.y <= 0.0f) return;

    float const  scale        = metrics::scale();
    float const  fontSize     = metrics::font();
    float const  padX         = 14.0f * scale;
    float const  padY         = 7.0f * scale;
    float const  bottomMargin = 28.0f * scale;
    float const  maxTextWidth = std::max(60.0f * scale, viewportSize.x - 32.0f * scale - padX * 2.0f);
    ImVec2 const textSize =
        ImGui::CalcTextSize(toast.message.c_str(), toast.message.c_str() + toast.message.size(), false, maxTextWidth);
    ImVec2 const pillSize{textSize.x + padX * 2.0f, textSize.y + padY * 2.0f};
    ImVec2 const pillMin{
        std::round(viewportPos.x + (viewportSize.x - pillSize.x) * 0.5f),
        std::round(viewportPos.y + viewportSize.y - bottomMargin - pillSize.y),
    };
    ImVec2 const pillMax{pillMin.x + pillSize.x, pillMin.y + pillSize.y};
    float const  rounding = pillSize.y * 0.5f;

    auto* const drawList = ImGui::GetForegroundDrawList();
    drawList->AddRectFilled(
        {pillMin.x, pillMin.y + 2.0f * scale},
        {pillMax.x, pillMax.y + 2.0f * scale},
        scaleAlpha(theme::kTooltipShadow, alpha),
        rounding
    );
    drawList->AddRectFilled(pillMin, pillMax, scaleAlpha(theme::kOverlayBg, alpha), rounding);
    drawList->AddRect(pillMin, pillMax, scaleAlpha(theme::kTooltipBorder, alpha), rounding, 0, 1.0f);
    drawList->AddText(
        ImGui::GetFont(),
        fontSize,
        {pillMin.x + padX, pillMin.y + padY},
        scaleAlpha(theme::kText, alpha),
        toast.message.c_str(),
        toast.message.c_str() + toast.message.size(),
        maxTextWidth
    );
}

void drawFeedbackErrorDialog(state::feedback::ErrorDialogState const& error, std::function<void()> const& onDismiss) {
    if (!error.open) return;

    constexpr char const* id = "##editor-error";
    ImGui::OpenPopup(id);
    std::string const title = error.title.empty() ? "playback.refactorEditor.error.exportFailed"_tr() : error.title;
    if (beginMessageDialog(id, ICON_WARNING, theme::kError, title)) {
        if (!error.message.empty()) dialogText(error.message);
        dialogText("playback.refactorEditor.error.detailsInConsole"_tr(), true);
        std::string const ok = "playback.refactorEditor.common.ok"_tr();
        if (dialogButtons({
                {ok, DialogButtonKind::Primary}
        })
            == 0) {
            ImGui::CloseCurrentPopup();
            if (onDismiss) onDismiss();
        }
        endMessageDialog();
    }
}

} // namespace playback::editor::ui
