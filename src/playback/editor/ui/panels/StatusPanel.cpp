#include "StatusPanel.h"

#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/panels/StatusBarText.h"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::editor::ui {

using namespace playback::i18n::literals;

namespace {

namespace sb = status_bar;

std::string trKey(char const* key) {
    if (!key || *key == '\0') return {};
    return playback::i18n::lookup(key);
}

char const* toolHintLangKey(state::editor::TimelineTool tool) {
    using state::editor::TimelineTool;
    switch (tool) {
    case TimelineTool::BoxSelect:
        return "playback.refactorEditor.timeline.toolHintBoxSelect";
    case TimelineTool::Razor:
        return "playback.refactorEditor.timeline.toolHintRazor";
    case TimelineTool::Pen:
        return "playback.refactorEditor.timeline.toolHintPen";
    case TimelineTool::Select:
        break;
    }
    return "playback.refactorEditor.timeline.toolHintSelect";
}

ImU32 toneColor(sb::Tone tone) {
    switch (tone) {
    case sb::Tone::Normal:
        return theme::kText;
    case sb::Tone::Accent:
        return theme::kAccent;
    case sb::Tone::Success:
        return theme::kSuccess;
    case sb::Tone::Error:
        return theme::kError;
    case sb::Tone::Dim:
        break;
    }
    return theme::kTextDim;
}

std::string pathText(std::filesystem::path const& path) {
    auto const utf8 = path.generic_u8string();
    return {reinterpret_cast<char const*>(utf8.data()), utf8.size()};
}

} // namespace

void StatusPanel::draw(EditorFrameContext const& ctx) {
    auto const& state        = ctx.state;
    auto const& exportStatus = state.exportStatus;

    int percent = -1;
    if (exportStatus.totalFrames > 0) {
        auto const completed =
            std::min(exportStatus.totalFrames, std::max(exportStatus.submittedFrames, exportStatus.writtenFrames));
        percent = static_cast<int>(completed * 100 / exportStatus.totalFrames);
    }
    bool const canOpenExport = state.capabilities.videoExport && state.totalTicks > 0;
    auto const status =
        sb::exportStatusText(exportStatus.state, percent, canOpenExport, ctx.ui.exportUi.readiness);
    std::string rightText;
    std::string rightTooltip;
    switch (status.kind) {
    case sb::ExportStatusKind::Ready:
        rightText = "playback.refactorEditor.status.readyWith"_tr(status.summary);
        break;
    case sb::ExportStatusKind::Blocked:
        rightTooltip = trKey(sb::fullLangKey(status.langKey).c_str());
        rightText    = sb::shortReason(rightTooltip);
        break;
    case sb::ExportStatusKind::Export:
        rightText = trKey(status.langKey);
        if (status.percent >= 0) rightText += "  " + std::to_string(status.percent) + "%";
        rightTooltip = exportStatus.message;
        if (!exportStatus.outputPath.empty()) {
            if (!rightTooltip.empty()) rightTooltip += "\n";
            rightTooltip += pathText(exportStatus.outputPath);
        }
        break;
    case sb::ExportStatusKind::Unavailable:
        rightText = trKey(status.langKey);
        break;
    }

    std::string const        leftText = trKey(toolHintLangKey(ctx.ui.timelineTool));
    std::vector<std::string> parts;
    for (auto const& part : sb::selectionSummary(sb::countSelection(ctx.selection))) {
        std::string text = trKey(part.langKey);
        if (auto const at = text.find("{}"); at != std::string::npos) text.replace(at, 2, std::to_string(part.count));
        parts.push_back(std::move(text));
    }
    std::string middleText;
    if (auto const joined = sb::joinParts(parts); !joined.empty()) {
        middleText = "playback.refactorEditor.status.selection.selected"_tr(joined);
    }

    ImVec2 const origin   = ImGui::GetCursorScreenPos();
    float const  width    = ImGui::GetContentRegionAvail().x;
    float const  height   = std::max(ImGui::GetFontSize(), ImGui::GetContentRegionAvail().y);
    auto*        drawList = ImGui::GetWindowDrawList();
    drawList->AddRectFilled(origin, {origin.x + width, origin.y + height}, theme::kBgHeader);
    drawList->AddLine(origin, {origin.x + width, origin.y}, theme::kBorder);

    float const pad     = 12.0f * metrics::scale();
    float const gap     = 18.0f * metrics::scale();
    float const textY   = origin.y + (height - ImGui::GetFontSize()) * 0.5f;
    auto const  measure = [](std::string_view text) {
        return ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
    };
    auto const fit = sb::fitSegments(
        width - pad * 2.0f,
        gap,
        measure(leftText),
        middleText.empty() ? 0.0f : measure(middleText),
        measure(rightText)
    );
    std::string const left   = sb::elide(leftText, fit.left, measure);
    std::string const middle = sb::elide(middleText, fit.middle, measure);
    std::string const right  = sb::elide(rightText, fit.right, measure);

    float const leftX   = origin.x + pad;
    float const rightX  = origin.x + width - pad - measure(right);
    float const middleW = measure(middle);
    float const leftEnd = leftX + measure(left) + (left.empty() ? 0.0f : gap);
    float const middleX =
        std::clamp(origin.x + (width - middleW) * 0.5f, leftEnd, std::max(leftEnd, rightX - gap - middleW));
    drawList->AddText({leftX, textY}, theme::kTextDim, left.c_str());
    if (!middle.empty()) drawList->AddText({middleX, textY}, theme::kText, middle.c_str());
    if (right.empty()) return;

    ImGui::SetCursorScreenPos({rightX, origin.y});
    ImGui::InvisibleButton("##status-export", {measure(right), height});
    bool const hovered = ImGui::IsItemHovered();
    if (status.opensExportPage) {
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) ctx.dispatch(state::editor::actions::OpenExportDialog{});
    }
    ImU32 const color = hovered && status.opensExportPage ? theme::kIconHighlight : toneColor(status.tone);
    drawList->AddText({rightX, textY}, color, right.c_str());
    if (hovered && (!rightTooltip.empty() || right != rightText)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 480.0f * metrics::scale());
        ImGui::TextWrapped("%s", (rightTooltip.empty() ? rightText : rightTooltip).c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

} // namespace playback::editor::ui
