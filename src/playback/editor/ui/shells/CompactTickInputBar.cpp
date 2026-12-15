#include "playback/editor/ui/shells/CompactTickInputBar.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/editor/ui/EditorTheme.h"

#include "imgui.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>
#include <system_error>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

[[nodiscard]] std::optional<int> parseTickInRange(std::string const& text, int minTick, int maxTick) {
    if (text.empty()) {
        return std::nullopt;
    }
    int         value    = 0;
    char const* begin    = text.data();
    char const* end      = begin + text.size();
    auto const [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    if (value < minTick || value > maxTick) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::string targetTitle(state::editor::TickInputTarget target) {
    switch (target) {
    case state::editor::TickInputTarget::ExportIn:
        return "playback.refactorEditor.transport.editExportIn"_tr();
    case state::editor::TickInputTarget::ExportOut:
        return "playback.refactorEditor.transport.editExportOut"_tr();
    case state::editor::TickInputTarget::Playhead:
    default:
        return "playback.refactorEditor.transport.jumpToTick"_tr();
    }
}

void pushButtonColors(ImU32 bg, ImU32 hover, ImU32 active, ImU32 border, ImU32 text) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(bg));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(hover));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(active));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(border));
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(text));
}

} // namespace

float CompactTickInputBar::draw(EditorFrameContext const& ctx, float imeHeightPx, bool* escapeConsumed) {
    ImVec2 const displaySize = ImGui::GetIO().DisplaySize;
    float const  displayW    = displaySize.x > 0.0f ? displaySize.x : ctx.displayMetrics.framebufferWidth;
    float const  displayH    = displaySize.y > 0.0f ? displaySize.y : ctx.displayMetrics.framebufferHeight;

    auto const& tickInput = ctx.ui.tickInput;
    if (!tickInput.open) {
        mWasOpen         = false;
        mLastPreviewTick = -1;
        return displayH;
    }

    bool const justOpened = !mWasOpen;
    if (justOpened) {
        mWasOpen         = true;
        mLastPreviewTick = tickInput.originTick;
        mEditBuf         = std::to_string(tickInput.draftTick);
        if (!ctx.state.paused) {
            ctx.submitAction({state::EditorActionType::TogglePause});
        }
    }

    core::ui::RectF safeRect = ctx.layoutSolution.safeRect.empty() ? core::ui::computeSafeRect(ctx.displayMetrics)
                                                                   : ctx.layoutSolution.safeRect;
    if (safeRect.empty()) {
        safeRect = {0.0f, 0.0f, displayW, displayH};
    }
    float const s         = editor::ui::resolveCompactShellScale(ctx.uiMetrics.scale, safeRect.w, safeRect.h);
    float const barH      = std::round(64.0f * s);
    float const imeH      = imeHeightPx > 1.0f ? imeHeightPx : std::round(288.0f * s);
    float const barBottom = displayH - imeH;
    float const safeTop   = ctx.layoutSolution.safeRect.empty() ? std::max(0.0f, ctx.displayMetrics.safeArea.top)
                                                                : ctx.layoutSolution.safeRect.y;
    float const maxTop    = std::max(safeTop, displayH - barH);
    float const barTop    = std::clamp(barBottom - barH, safeTop, maxTop);

    int const minTick = std::min(tickInput.minTick, tickInput.maxTick);
    int const maxTick = std::max(tickInput.minTick, tickInput.maxTick);

    std::string const title       = targetTitle(tickInput.target);
    std::string const rangeText   = "playback.refactorEditor.transport.validRange"_tr(minTick, maxTick);
    std::string const cancelLabel = "playback.replayBrowser.dialog.cancel"_tr();
    std::string const okLabel     = "playback.refactorEditor.common.ok"_tr();

    ImGui::SetNextWindowPos(ImVec2(0.0f, barTop));
    ImGui::SetNextWindowSize(ImVec2(displayW, barH));

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImGui::ColorConvertU32ToFloat4(theme::kBgPanel));

    ImGuiWindowFlags const flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                                 | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                                 | ImGuiWindowFlags_NoSavedSettings;

    bool enterPressed  = false;
    bool cancelClicked = false;
    bool okClicked     = false;

    if (ImGui::Begin("##CompactTickInputBar", nullptr, flags)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddLine(ImVec2(0.0f, barTop), ImVec2(displayW, barTop), theme::kBorder, 1.0f);

        float const padX      = std::round(16.0f * s);
        float const gap       = std::round(10.0f * s);
        float const frameH    = std::round(36.0f * s);
        float const framePadY = std::max(2.0f, (frameH - ImGui::GetFontSize()) * 0.5f);
        float const framePadX = std::round(10.0f * s);
        float const rounding  = std::round(6.0f * s);

        float const titleW = ImGui::CalcTextSize(title.c_str()).x;
        float const rangeW = ImGui::CalcTextSize(rangeText.c_str()).x;
        float const cancelW =
            std::max(std::round(64.0f * s), ImGui::CalcTextSize(cancelLabel.c_str()).x + framePadX * 2.0f);
        float const okW    = std::max(std::round(72.0f * s), ImGui::CalcTextSize(okLabel.c_str()).x + framePadX * 2.0f);
        float       inputW = std::round(120.0f * s);

        float const fixedW = titleW + rangeW + cancelW + okW + gap * 4.5f;
        float const availW = std::max(0.0f, displayW - padX * 2.0f);
        if (fixedW + inputW > availW) {
            inputW = std::max(std::round(72.0f * s), availW - fixedW);
        }
        float const totalW = fixedW + inputW;
        float       curX   = std::max(padX, (displayW - totalW) * 0.5f);
        float const textY  = (barH - ImGui::GetTextLineHeight()) * 0.5f;
        float const ctrlY  = (barH - frameH) * 0.5f;

        // Left target title
        ImGui::SetCursorPos(ImVec2(curX, textY));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));
        ImGui::TextUnformatted(title.c_str());
        ImGui::PopStyleColor();
        curX += titleW + gap;

        // Current validation state before drawing input so border and hint reflect it immediately
        std::optional<int> parsedBefore = parseTickInRange(mEditBuf, minTick, maxTick);
        bool const         validBefore  = parsedBefore.has_value();

        // Single numeric input field (relies on native IME TYPE_CLASS_NUMBER, no custom keypad)
        std::array<char, 32> buf{};
        std::size_t const    copyLen = std::min(mEditBuf.size(), buf.size() - 1);
        std::memcpy(buf.data(), mEditBuf.data(), copyLen);
        buf[copyLen] = '\0';

        ImGui::SetCursorPos(ImVec2(curX, ctrlY));
        ImGui::SetNextItemWidth(inputW);
        if (justOpened) {
            ImGui::SetKeyboardFocusHere();
        }

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(framePadX, framePadY));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rounding);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImGui::ColorConvertU32ToFloat4(theme::kInputBg));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImGui::ColorConvertU32ToFloat4(theme::kInputBgHover));
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImGui::ColorConvertU32ToFloat4(theme::kInputBgActive));
        ImGui::PushStyleColor(
            ImGuiCol_Border,
            ImGui::ColorConvertU32ToFloat4(validBefore ? theme::kBorderStrong : theme::kError)
        );
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(theme::kText));

        ImGuiInputTextFlags const inputFlags =
            ImGuiInputTextFlags_CharsDecimal | ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll;
        enterPressed = ImGui::InputText("##CompactTickInputField", buf.data(), buf.size(), inputFlags);

        ImGui::PopStyleColor(5);
        ImGui::PopStyleVar(3);

        if (mEditBuf != buf.data()) {
            mEditBuf = buf.data();
            if (auto const parsed = parseTickInRange(mEditBuf, minTick, maxTick)) {
                ctx.dispatch(state::editor::actions::UpdateTickInputDraft{*parsed});
                if (*parsed != mLastPreviewTick) {
                    ctx.dispatch(state::editor::actions::SeekTo{*parsed});
                    mLastPreviewTick = *parsed;
                }
            }
        }
        curX += inputW + gap;

        std::optional<int> const parsedNow = parseTickInRange(mEditBuf, minTick, maxTick);
        bool const               isValid   = parsedNow.has_value();

        // Valid range hint
        ImGui::SetCursorPos(ImVec2(curX, textY));
        ImGui::PushStyleColor(
            ImGuiCol_Text,
            ImGui::ColorConvertU32ToFloat4(isValid ? theme::kTextSecondary : theme::kError)
        );
        ImGui::TextUnformatted(rangeText.c_str());
        ImGui::PopStyleColor();
        curX += rangeW + gap * 1.5f;

        // Cancel & Confirm buttons
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(framePadX, framePadY));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, rounding);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);

        ImGui::SetCursorPos(ImVec2(curX, ctrlY));
        pushButtonColors(theme::kButton, theme::kButtonHover, theme::kButtonActive, theme::kButtonBorder, theme::kText);
        cancelClicked = ImGui::Button((cancelLabel + "##CompactTickCancel").c_str(), ImVec2(cancelW, frameH));
        ImGui::PopStyleColor(5);
        curX += cancelW + gap;

        ImGui::SetCursorPos(ImVec2(curX, ctrlY));
        ImGui::BeginDisabled(!isValid);
        if (isValid) {
            pushButtonColors(
                theme::kButtonPrimary,
                theme::kButtonPrimaryHover,
                theme::kButtonPrimaryActive,
                theme::kButtonPrimaryBorder,
                theme::kButtonPrimaryText
            );
        } else {
            pushButtonColors(
                theme::kButtonDisabled,
                theme::kButtonDisabled,
                theme::kButtonDisabled,
                theme::kButtonDisabledBorder,
                theme::kButtonDisabledText
            );
        }
        okClicked = ImGui::Button((okLabel + "##CompactTickConfirm").c_str(), ImVec2(okW, frameH));
        ImGui::PopStyleColor(5);
        ImGui::EndDisabled();

        ImGui::PopStyleVar(3);
    }
    ImGui::End();

    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    bool const escPressed = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (cancelClicked || escPressed) {
        if (escPressed && escapeConsumed != nullptr) {
            *escapeConsumed = true;
        }
        ctx.dispatch(state::editor::actions::SeekTo{tickInput.originTick});
        ctx.dispatch(state::editor::actions::CancelTickInput{});
        return barTop;
    }

    if (auto const parsedFinal = parseTickInRange(mEditBuf, minTick, maxTick);
        parsedFinal.has_value() && (okClicked || enterPressed)) {
        int const finalTick = *parsedFinal;
        ctx.dispatch(state::editor::actions::UpdateTickInputDraft{finalTick});
        if (tickInput.target == state::editor::TickInputTarget::Playhead) {
            ctx.dispatch(state::editor::actions::SeekTo{finalTick});
        } else {
            int inTick  = std::clamp(ctx.ui.exportUi.startTick.value_or(minTick), minTick, maxTick);
            int outTick = std::clamp(ctx.ui.exportUi.endTick.value_or(maxTick), minTick, maxTick);
            if (tickInput.target == state::editor::TickInputTarget::ExportIn) {
                inTick = finalTick;
            } else {
                outTick = finalTick;
            }
            if (inTick > outTick) {
                std::swap(inTick, outTick);
            }
            ctx.dispatch(state::editor::actions::SetExportRange{inTick, outTick});
        }
        ctx.dispatch(state::editor::actions::ConfirmTickInput{});
    }

    return barTop;
}

} // namespace playback::editor::ui
