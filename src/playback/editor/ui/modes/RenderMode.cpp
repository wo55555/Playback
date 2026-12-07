#include "RenderMode.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/ReplayEditor.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/InspectorCards.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>

namespace playback::editor::ui {
using namespace playback::state;

using namespace playback::i18n::literals;

namespace {

std::string exportStateLabel(exporting::ExportState state) {
    switch (state) {
    case exporting::ExportState::Preparing:
        return "playback.refactorEditor.export.state.preparing"_tr();
    case exporting::ExportState::Running:
        return "playback.refactorEditor.export.state.running"_tr();
    case exporting::ExportState::Paused:
        return "playback.refactorEditor.export.state.paused"_tr();
    case exporting::ExportState::Finalizing:
        return "playback.refactorEditor.export.state.finalizing"_tr();
    case exporting::ExportState::Cancelling:
        return "playback.refactorEditor.export.state.cancelling"_tr();
    case exporting::ExportState::Completed:
        return "playback.refactorEditor.export.state.completed"_tr();
    case exporting::ExportState::Cancelled:
        return "playback.refactorEditor.export.state.cancelled"_tr();
    case exporting::ExportState::Faulted:
        return "playback.refactorEditor.export.state.faulted"_tr();
    case exporting::ExportState::Idle:
        return "playback.refactorEditor.export.state.idle"_tr();
    }
    return {};
}

void drawSpinner(ImDrawList* drawList, ImVec2 center, float radius, float thickness, ImU32 color) {
    constexpr float Pi    = 3.14159265358979323846f;
    float const     angle = std::fmod(static_cast<float>(ImGui::GetTime()) * 4.0f, Pi * 2.0f);
    drawList->PathArcTo(center, radius, angle, angle + Pi * 1.55f, 32);
    drawList->PathStroke(color, ImDrawFlags_None, thickness);
}

// h:mm:ss once past an hour, mm:ss below it.
std::string formatDuration(double seconds) {
    auto const total = static_cast<long long>(std::max(0.0, seconds) + 0.5);
    char       value[32]{};
    if (total >= 3600) {
        std::snprintf(value, sizeof(value), "%lld:%02lld:%02lld", total / 3600, total / 60 % 60, total % 60);
    } else {
        std::snprintf(value, sizeof(value), "%02lld:%02lld", total / 60, total % 60);
    }
    return value;
}

std::string pathUtf8(std::filesystem::path const& path) {
    auto const utf8 = path.generic_u8string();
    return {reinterpret_cast<char const*>(utf8.data()), utf8.size()};
}

} // namespace

void RenderMode::reset() {
    mClock.reset(Clock::now());
    mFirstFrameActive = {};
    mFirstFrameCount  = 0;
    mHasFirstFrame    = false;
    mLastBatchIndex   = 0;
}

void RenderMode::draw(PanelContext const& ctx) {
    auto&        editor      = ReplayEditor::getInstance();
    auto const&  status      = ctx.state.exportStatus;
    ImVec2 const displaySize = ImGui::GetIO().DisplaySize;

    auto* const background = ImGui::GetBackgroundDrawList();
    background->AddRectFilled({0.0f, 0.0f}, displaySize, IM_COL32(0, 0, 0, 255));
    if (auto const texture = editor.gameTexture()) {
        background->AddImage(ImTextureRef(texture), {0.0f, 0.0f}, displaySize);
    }

    ImGui::SetNextWindowPos({0.0f, 0.0f});
    ImGui::SetNextWindowSize(displaySize);
    // Only a light dim: the frame being rendered should stay readable behind the dialog.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.10f));
    ImGui::Begin(
        "##ExportModalShield",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
            | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav
            | ImGuiWindowFlags_NoBringToFrontOnFocus
    );
    ImGui::End();
    ImGui::PopStyleColor();

    float const  uiScale = metrics::scale();
    auto const&  style   = ImGui::GetStyle();
    ImVec2 const padding{24.0f * uiScale, 22.0f * uiScale};
    core::ui::RectF safeRect = core::ui::computeSafeRect(ctx.displayMetrics);
    if (safeRect.empty()) {
        safeRect = {0.0f, 0.0f, displaySize.x, displaySize.y};
    }
    float const modalWidth = std::max(1.0f, std::min(480.0f * uiScale, safeRect.w - 24.0f));
    ImGui::SetNextWindowPos(
        {safeRect.x + safeRect.w * 0.5f, safeRect.y + safeRect.h * 0.5f},
        ImGuiCond_Always,
        {0.5f, 0.5f}
    );
    // Height fits the rows; every row is laid out in every state, so the height never changes.
    ImGui::SetNextWindowSize({modalWidth, 0.0f}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({modalWidth, 0.0f}, {modalWidth, std::max(1.0f, safeRect.h - 24.0f)});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * uiScale);
    ImGui::SetNextWindowBgAlpha(0.84f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, padding);
    bool const progressVisible = ImGui::Begin(
        "##ExportProgress",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
            | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoCollapse
    );
    ImGui::PopStyleVar(2);
    if (progressVisible) {
        // The usual dim grey washes out over a bright scene.
        constexpr ImU32 SecondaryText = IM_COL32(0xb4, 0xb4, 0xb4, 0xff);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, SecondaryText);
        bool const  cancelling = status.state == exporting::ExportState::Cancelling;
        ImU32 const tone       = cancelling ? theme::kWarning : theme::kAccent;

        auto const  capturedFrames = std::min(status.submittedFrames, status.totalFrames);
        auto const  writtenFrames  = std::min(status.writtenFrames, status.totalFrames);
        auto const  progressFrames = std::max(capturedFrames, writtenFrames);
        float const progress =
            status.totalFrames > 0 ? static_cast<float>(progressFrames) / static_cast<float>(status.totalFrames) : 0.0f;

        auto const now    = Clock::now();
        bool const paused = status.state == exporting::ExportState::Paused;
        if (status.batchIndex != mLastBatchIndex) {
            mClock.reset(now);
            mFirstFrameActive = {};
            mFirstFrameCount  = 0;
            mHasFirstFrame    = false;
            mLastBatchIndex   = status.batchIndex;
        }
        mClock.setPaused(paused, now);

        // Speed is measured from the first delivered frame so warm-up does not drag the estimate down.
        auto const active = mClock.activeElapsed(now);
        if (!mHasFirstFrame && progressFrames > 0) {
            mHasFirstFrame    = true;
            mFirstFrameActive = active;
            mFirstFrameCount  = progressFrames;
        }
        double const elapsed = std::chrono::duration<double>(active).count();
        double       speed   = 0.0;
        if (mHasFirstFrame && progressFrames > mFirstFrameCount) {
            double const span = std::chrono::duration<double>(active - mFirstFrameActive).count();
            if (span >= 1.0) speed = static_cast<double>(progressFrames - mFirstFrameCount) / span;
        }
        bool const   running   = status.state == exporting::ExportState::Running;
        double const remaining = speed > 0.0 ? static_cast<double>(status.totalFrames - progressFrames) / speed : 0.0;

        std::string const format   = status.format == exporting::ExportFormat::Mp4Video
                                       ? "playback.refactorEditor.export.mp4"_tr()
                                       : "playback.refactorEditor.export.pngSequence"_tr();
        std::string const fileName = status.outputPath.empty() ? format : pathUtf8(status.outputPath.filename());

        // Header: tinted tile with the activity spinner, state as the title and the output file beneath it.
        {
            float const  box    = metrics::iconButton() * 1.2f;
            ImVec2 const origin = ImGui::GetCursorScreenPos();
            auto*        dl     = ImGui::GetWindowDrawList();
            dl->AddRectFilled(
                origin,
                {origin.x + box, origin.y + box},
                theme::withAlpha(tone, 0x40),
                theme::kFrameRounding * 2.0f
            );
            drawSpinner(
                dl,
                {origin.x + box * 0.5f, origin.y + box * 0.5f},
                box * 0.28f,
                2.5f * uiScale,
                cancelling ? theme::kWarning : theme::kAccentHover
            );
            std::string const title = status.batchTotal > 1 ? "playback.refactorEditor.render.batchTitle"_tr(
                                                                  exportStateLabel(status.state),
                                                                  status.batchIndex,
                                                                  status.batchTotal
                                                              )
                                                            : exportStateLabel(status.state);
            float const       textX = origin.x + box + style.ItemSpacing.x * 3.0f;
            float const       lineH = ImGui::GetFontSize();
            float const       gap   = 3.0f * uiScale;
            float const       topY  = std::round(origin.y + (box - lineH) * 0.5f);
            float const       right = origin.x + ImGui::GetContentRegionAvail().x;
            dl->PushClipRect({textX, origin.y}, {right, origin.y + box}, true);
            dl->AddText({textX, topY}, cancelling ? theme::kWarning : theme::kText, title.c_str());
            std::string const subtitle = (status.batchTotal > 1 && !status.batchLabel.empty())
                                           ? (status.batchLabel + " - " + fileName)
                                           : fileName;
            float const       fileX    = textX + ImGui::CalcTextSize(title.c_str()).x + gap * 3.0f;
            dl->AddText({fileX, topY}, SecondaryText, ellipsizeEnd(subtitle, std::max(0.0f, right - fileX)).c_str());
            dl->PopClipRect();
            ImGui::Dummy({0.0f, box});
        }
        ImGui::Dummy({0.0f, 10.0f * uiScale});

        // Frames, elapsed and remaining time on one line, the bar under it, then the two controls.
        {
            std::string line = "playback.refactorEditor.render.progressLine"_tr(
                progressFrames,
                status.totalFrames,
                formatDuration(elapsed)
            );
            if (running) {
                line += speed > 0.0 ? "playback.refactorEditor.render.progressRemaining"_tr(formatDuration(remaining))
                                    : "playback.refactorEditor.render.progressEstimating"_tr();
            }
            ImGui::TextDisabled("%s", line.c_str());

            ImGui::PushStyleColor(ImGuiCol_PlotHistogram, tone);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, theme::withAlpha(theme::kInputBg, 0xb0));
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * uiScale);
            ImGui::ProgressBar(progress, {-FLT_MIN, std::round(8.0f * uiScale)}, "");
            ImGui::PopStyleVar();
            ImGui::PopStyleColor(2);
        }
        ImGui::Dummy({0.0f, 12.0f * uiScale});

        std::string const cancelLabel = "playback.refactorEditor.render.cancel"_tr();
        std::string const pauseLabel =
            paused ? "playback.refactorEditor.export.resume"_tr() : "playback.refactorEditor.export.pause"_tr();
        float const buttonHeight = std::round(28.0f * uiScale);
        float const gap          = style.ItemSpacing.x;
        float const availW       = ImGui::GetContentRegionAvail().x;
        float const halfW        = std::floor((availW - gap) * 0.5f);
        float const minW =
            std::max(ImGui::CalcTextSize(cancelLabel.c_str()).x, ImGui::CalcTextSize(pauseLabel.c_str()).x)
            + style.FramePadding.x * 2.0f;
        // Side by side when both labels fit, otherwise one above the other.
        bool const  stacked     = minW > halfW;
        float const buttonWidth = stacked ? availW : halfW;
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * uiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_DisabledAlpha, 0.4f);
        {
            // Disabled outside Running and Paused, so the pair keeps its place while the export starts or finishes.
            bool const canToggle = exporting::canPauseExport(status.state) || exporting::canResumeExport(status.state);
            ImGui::BeginDisabled(!canToggle);
            ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonSubtleHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonSubtleActive);
            if (ImGui::Button(pauseLabel.c_str(), {buttonWidth, buttonHeight})) {
                ctx.submitAction({paused ? EditorActionType::ResumeExport : EditorActionType::PauseExport});
            }
            ImGui::PopStyleColor(3);
            ImGui::EndDisabled();
            if (!stacked) ImGui::SameLine(0.0f, gap);
        }
        if (cancelling) {
            // Same footprint as the button, holding only a spinner while the writer winds down.
            ImVec2 const min = ImGui::GetCursorScreenPos();
            ImVec2 const max{min.x + buttonWidth, min.y + buttonHeight};
            ImGui::Dummy({buttonWidth, buttonHeight});
            auto* dl = ImGui::GetWindowDrawList();
            dl->AddRectFilled(min, max, theme::withAlpha(theme::kButtonSubtle, 0xcc), 6.0f * uiScale);
            drawSpinner(
                dl,
                {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f},
                ImGui::GetFontSize() * 0.45f,
                2.0f * uiScale,
                theme::kWarning
            );
        } else {
            ImGui::PushStyleColor(ImGuiCol_Button, theme::kButtonSubtle);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonSubtleHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonSubtleActive);
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kButtonDangerText);
            if (ImGui::Button(cancelLabel.c_str(), {buttonWidth, buttonHeight})) {
                ctx.submitAction({EditorActionType::CancelExport});
            }
            ImGui::PopStyleColor(4);
        }
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }
    ImGui::End();
}

} // namespace playback::editor::ui
