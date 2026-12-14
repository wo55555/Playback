#include "playback/editor/ui/panels/EditorModalHost.h"

#include "playback/core/i18n/I18n.h"
#include "playback/core/ui/AdaptiveLayoutSolver.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/editor/ui/panels/DetailsPanel.h"
#include "playback/editor/ui/panels/ExportPage.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportSummary.h"
#include "playback/ports/PlatformHost.h"
#include "playback/utils/ShellUtils.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace playback::editor::ui {
namespace {

using namespace playback::i18n::literals;

std::string trOrFallback(char const* key, char const* fallback) {
    std::string value = i18n::tr(key);
    return (value.empty() || value == key) ? std::string(fallback) : value;
}

template <typename... Args>
std::string trOrFallbackFmt(char const* key, char const* fallback, Args&&... args) {
    std::string value = i18n::tr(key, std::forward<Args>(args)...);
    if (!value.empty() && value != key) {
        return value;
    }
    return fallback;
}

float compactScale(ImVec2 displaySize) { return std::clamp(displaySize.x / 1280.0f, 0.72f, 1.45f); }

ImVec2 targetModalSize(state::editor::EditorModal modal, bool isCompact, float scale, ImVec2 displaySize) {
    if (isCompact) {
        float const s = compactScale(displaySize);
        switch (modal) {
        case state::editor::EditorModal::Export:
            return {960.0f * s, 576.0f * s};
        case state::editor::EditorModal::ExportReceipt:
            return {820.0f * s, 520.0f * s};
        case state::editor::EditorModal::Settings:
        default:
            return {820.0f * s, 560.0f * s};
        }
    }
    switch (modal) {
    case state::editor::EditorModal::Export:
        return {960.0f * scale, 620.0f * scale};
    case state::editor::EditorModal::ExportReceipt:
        return {688.0f * scale, 436.0f * scale};
    case state::editor::EditorModal::Settings:
        return {640.0f * scale, 480.0f * scale};
    default:
        return {640.0f * scale, 480.0f * scale};
    }
}

void drawInfoCell(char const* label, std::string const& value, float scale) {
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme::kTextDim), "%s", label);
    ImGui::Dummy({0.0f, 1.0f * scale});
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme::kText), "%s", value.c_str());
    ImGui::PopTextWrapPos();
}

} // namespace

void EditorModalHost::draw(
    EditorFrameContext const& ctx,
    ExportPage&               exportPage,
    DetailsPanel&             detailsPanel,
    ImTextureID               previewTex,
    bool                      isCompact,
    bool*                     escapeConsumed
) {
    using state::editor::EditorModal;
    EditorModal const modal = ctx.ui.activeModal;
    if (modal != EditorModal::Export && modal != EditorModal::ExportReceipt && modal != EditorModal::Settings) {
        return;
    }

    ImGuiIO const& io          = ImGui::GetIO();
    ImVec2 const   displaySize = io.DisplaySize;
    if (displaySize.x <= 1.0f || displaySize.y <= 1.0f) {
        return;
    }

    float const scale          = metrics::scale();
    bool        closeRequested = false;

    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        widgets::consumeEscape();
        if (escapeConsumed != nullptr) {
            *escapeConsumed = true;
        }
        closeRequested = true;
    }

    // Full-screen dimming scrim; clicks outside the modal dismiss it.
    float const scrimAlpha = isCompact ? 0.62f : 0.55f;
    ImGui::SetNextWindowPos({0.0f, 0.0f}, ImGuiCond_Always);
    ImGui::SetNextWindowSize(displaySize, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, static_cast<int>(scrimAlpha * 255.0f)));
    constexpr ImGuiWindowFlags kScrimFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
                                           | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing
                                           | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav;
    if (ImGui::Begin("##EditorModalScrim", nullptr, kScrimFlags)) {
        if (ImGui::InvisibleButton("##scrim-dismiss", displaySize)) {
            closeRequested = true;
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);

    // Compute safe area and keep compact modals clear of the native top exclusion rect.
    core::ui::RectF safeRect = !ctx.layoutSolution.safeRect.empty() ? ctx.layoutSolution.safeRect
                                                                    : core::ui::computeSafeRect(ctx.displayMetrics);
    if (safeRect.empty()) {
        safeRect = {0.0f, 0.0f, displaySize.x, displaySize.y};
    }
    float const modalScale = isCompact ? compactScale(displaySize) : scale;
    if (isCompact && ctx.layoutSolution.nativeTopExclusionRect.h > 0.0f) {
        float const notchBottom = ctx.layoutSolution.nativeTopExclusionRect.bottom() + 6.0f * modalScale;
        if (notchBottom > safeRect.y) {
            float const delta = notchBottom - safeRect.y;
            safeRect.y        = notchBottom;
            safeRect.h        = std::max(1.0f, safeRect.h - delta);
        }
    }

    float const  padMargin = (isCompact ? 16.0f : 24.0f) * modalScale;
    ImVec2 const desired   = targetModalSize(modal, isCompact, scale, displaySize);
    float const  maxW      = std::max(1.0f, safeRect.w - padMargin * 2.0f);
    float const  maxH      = std::max(1.0f, safeRect.h - padMargin * 2.0f);
    float const  modalW    = std::min(desired.x, maxW);
    float const  modalH    = std::min(desired.y, maxH);
    ImVec2 const modalPos{safeRect.x + (safeRect.w - modalW) * 0.5f, safeRect.y + (safeRect.h - modalH) * 0.5f};

    float const rounding = isCompact ? 16.0f * modalScale : 12.0f * scale;
    float const innerPad = 20.0f * modalScale;

    ImGui::SetNextWindowPos(modalPos, ImGuiCond_Always);
    ImGui::SetNextWindowSize({modalW, modalH}, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {innerPad, 14.0f * modalScale});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, rounding);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, theme::kBgPanel);
    ImGui::PushStyleColor(ImGuiCol_Border, theme::kBorder);

    constexpr ImGuiWindowFlags kModalFlags =
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    if (ImGui::Begin("##EditorActiveModal", nullptr, kModalFlags)) {
        if (modal == EditorModal::Export) {
            std::string const title = "playback.refactorEditor.compactShell.export"_tr();
            drawHeaderBar(title.c_str(), ICON_EXPORT, theme::kAccent, isCompact, modalScale, closeRequested);
            ImGui::Dummy({0.0f, 6.0f * modalScale});
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
            if (ImGui::BeginChild(
                    "##ExportModalBody",
                    {0.0f, 0.0f},
                    ImGuiChildFlags_None,
                    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse
                )) {
                exportPage.drawModalContent(ctx, previewTex, isCompact);
            }
            ImGui::EndChild();
            ImGui::PopStyleVar();
        } else if (modal == EditorModal::ExportReceipt) {
            drawExportReceiptBody(ctx, isCompact, modalScale, closeRequested);
        } else if (modal == EditorModal::Settings) {
            drawSettingsBodyHost(ctx, detailsPanel, isCompact, modalScale, closeRequested);
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);

    if (closeRequested) {
        ctx.dispatch(state::editor::actions::CloseActiveModal{});
    }
}

void EditorModalHost::drawHeaderBar(
    char const* title,
    char const* icon,
    ImU32       iconColor,
    bool        isCompact,
    float       scale,
    bool&       closeRequested
) {
    float const closeSize = isCompact ? 44.0f * scale : metrics::iconButton();
    float const availW    = ImGui::GetContentRegionAvail().x;
    float const startX    = ImGui::GetCursorPosX();
    float const startY    = ImGui::GetCursorPosY();
    float const textH     = ImGui::GetTextLineHeight();
    float const rowH      = std::max(closeSize, textH + 6.0f * scale);

    ImGui::SetCursorPosY(startY + (rowH - textH) * 0.5f);
    if (icon != nullptr && icon[0] != '\0') {
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(iconColor), "%s", icon);
        ImGui::SameLine(0.0f, 8.0f * scale);
    }
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(theme::kText), "%s", title);

    ImGui::SetCursorPos({startX + availW - closeSize, startY + (rowH - closeSize) * 0.5f});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {0.0f, 0.0f});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {0.5f, 0.5f});
    ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kButtonHover);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, theme::kButtonActive);
    ImGui::PushStyleColor(ImGuiCol_Border, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, theme::kTextSecondary);
    if (ImGui::Button((std::string(ICON_CLOSE) + "##modal-close").c_str(), {closeSize, closeSize})) {
        closeRequested = true;
    }
    ImGui::PopStyleColor(6);
    ImGui::PopStyleVar(3);

    ImGui::SetCursorPosY(startY + rowH + 6.0f * scale);
    ImDrawList* const dl    = ImGui::GetWindowDrawList();
    ImVec2 const      lineL = ImGui::GetCursorScreenPos();
    dl->AddLine(lineL, {lineL.x + availW, lineL.y}, theme::kBorderSubtle, 1.0f);
    ImGui::Dummy({0.0f, 6.0f * scale});
}

void EditorModalHost::drawExportReceiptBody(
    EditorFrameContext const& ctx,
    bool                      isCompact,
    float                     scale,
    bool&                     closeRequested
) {
    auto const& status =
        ctx.ui.exportUi.hasLastCompletedExport ? ctx.ui.exportUi.lastCompletedExport : ctx.state.exportStatus;

    std::string const title =
        status.format == exporting::ExportFormat::PngSequence
            ? trOrFallback("playback.refactorEditor.export.receiptTitlePng", "PNG 序列导出完成")
            : [&] {
                  uint32_t const    fileCount = std::max(1u, status.batchTotal);
                  std::string const fallback =
                      fileCount > 1 ? ("已导出 " + std::to_string(fileCount) + " 个文件") : "导出完成";
                  return trOrFallbackFmt(
                      "playback.refactorEditor.export.receiptTitleFile",
                      fallback.c_str(),
                      fileCount
                  );
              }();

    drawHeaderBar(title.c_str(), ICON_CHECK, theme::kSuccess, isCompact, scale, closeRequested);

    std::string const unknownLabel = trOrFallback("playback.refactorEditor.export.receiptUnknown", "—");
    std::string const fullPath     = export_page_detail::pathUtf8(status.outputPath);
    std::string const fileName =
        status.outputPath.has_filename() ? export_page_detail::pathUtf8(status.outputPath.filename()) : fullPath;
    std::string const dirPath =
        status.outputPath.has_parent_path() ? export_page_detail::pathUtf8(status.outputPath.parent_path()) : fullPath;

    float const btnH    = isCompact ? 46.0f * scale : std::max(metrics::control(), 34.0f * scale);
    float const footerH = btnH + (isCompact ? 24.0f : 18.0f) * scale;
    float const bodyH   = std::max(1.0f, ImGui::GetContentRegionAvail().y - footerH);

    if (ImGui::BeginChild("##ExportReceiptBody", {0.0f, bodyH}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        if (isCompact) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, 4.0f * scale});
        }
        // Output file card
        ImGui::PushStyleColor(ImGuiCol_ChildBg, theme::kSurfaceRaised);
        ImGui::PushStyleColor(ImGuiCol_Border, theme::kBorderSubtle);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12.0f * scale, isCompact ? 6.0f * scale : 10.0f * scale});
        if (ImGui::BeginChild(
                "##ReceiptPathCard",
                {0.0f, 0.0f},
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding
            )) {
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(theme::kText),
                "%s",
                fileName.empty() ? unknownLabel.c_str() : fileName.c_str()
            );
            ImGui::Dummy({0.0f, 2.0f * scale});
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(theme::kTextDim),
                "%s",
                dirPath.empty() ? unknownLabel.c_str() : dirPath.c_str()
            );
            ImGui::PopTextWrapPos();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor(2);

        ImGui::Dummy({0.0f, isCompact ? 6.0f * scale : 12.0f * scale});

        int64_t const effStart = (status.effectiveStartTick != 0 || status.effectiveEndTick != 0)
                                   ? status.effectiveStartTick
                                   : status.requestedStartTick;
        int64_t const effEnd   = (status.effectiveStartTick != 0 || status.effectiveEndTick != 0)
                                   ? status.effectiveEndTick
                                   : status.requestedEndTick;

        char span[64]{};
        std::snprintf(
            span,
            sizeof(span),
            "%lld–%lld",
            static_cast<long long>(effStart),
            static_cast<long long>(effEnd)
        );
        std::string const rangeText  = "playback.refactorEditor.transport.tickUnit"_tr(span);
        std::string const framesText = std::to_string(status.writtenFrames);

        std::string specText = unknownLabel;
        if (status.outputWidth > 0 && status.outputHeight > 0) {
            double const fps = status.outputFrameRate.denominator > 0
                                 ? static_cast<double>(status.outputFrameRate.numerator)
                                       / static_cast<double>(status.outputFrameRate.denominator)
                                 : 0.0;
            char         specBuf[96]{};
            if (fps > 0.0) {
                std::snprintf(
                    specBuf,
                    sizeof(specBuf),
                    "%u%s%u / %.0f fps",
                    status.outputWidth,
                    export_page_detail::timesSign(),
                    status.outputHeight,
                    fps
                );
            } else {
                std::snprintf(
                    specBuf,
                    sizeof(specBuf),
                    "%u%s%u",
                    status.outputWidth,
                    export_page_detail::timesSign(),
                    status.outputHeight
                );
            }
            specText = specBuf;
        }

        std::string const formatText = export_page_detail::containerLabel(status.outputContainer) + " / "
                                     + exporting::codecDisplayName(status.outputCodec);
        std::string const sizeText = status.outputBytes > 0 ? exporting::formatBytes(status.outputBytes) : unknownLabel;

        std::string elapsedText = unknownLabel;
        if (status.elapsedSeconds > 0.0) {
            char elapsedBuf[32]{};
            std::snprintf(elapsedBuf, sizeof(elapsedBuf), "%.1f s", status.elapsedSeconds);
            elapsedText = elapsedBuf;
        }

        std::string const rangeLabel   = "playback.refactorEditor.export.timeline"_tr();
        std::string const framesLabel  = trOrFallback("playback.refactorEditor.export.receiptFrames", "帧数");
        std::string const specLabel    = "playback.refactorEditor.export.resolution"_tr();
        std::string const formatLabel  = "playback.refactorEditor.export.format"_tr();
        std::string const sizeLabel    = "playback.replayBrowser.field.fileSize"_tr();
        std::string const elapsedLabel = trOrFallback("playback.refactorEditor.export.receiptElapsed", "耗时");

        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {8.0f * scale, isCompact ? 4.0f * scale : 8.0f * scale});
        if (!isCompact) {
            // Desktop: 2 columns x 3 rows.
            if (ImGui::BeginTable(
                    "##receipt-meta-pc",
                    2,
                    ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX
                )) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                drawInfoCell(rangeLabel.c_str(), rangeText.c_str(), scale);
                ImGui::TableNextColumn();
                drawInfoCell(framesLabel.c_str(), framesText, scale);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                drawInfoCell(specLabel.c_str(), specText, scale);
                ImGui::TableNextColumn();
                drawInfoCell(formatLabel.c_str(), formatText, scale);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                drawInfoCell(sizeLabel.c_str(), sizeText, scale);
                ImGui::TableNextColumn();
                drawInfoCell(elapsedLabel.c_str(), elapsedText, scale);
                ImGui::EndTable();
            }
        } else {
            // Compact: 4 rows.
            if (ImGui::BeginTable(
                    "##receipt-meta-compact",
                    2,
                    ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX
                )) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                drawInfoCell(rangeLabel.c_str(), rangeText.c_str(), scale);
                ImGui::TableNextColumn();
                drawInfoCell(framesLabel.c_str(), framesText, scale);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                drawInfoCell(specLabel.c_str(), specText, scale);
                ImGui::TableNextColumn();
                drawInfoCell(formatLabel.c_str(), formatText, scale);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                drawInfoCell(sizeLabel.c_str(), sizeText, scale);
                ImGui::TableNextColumn();
                drawInfoCell(elapsedLabel.c_str(), elapsedText, scale);

                if (status.batchTotal > 1) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    drawInfoCell(
                        "playback.replayBrowser.field.fileName"_tr().c_str(),
                        fileName.empty() ? unknownLabel : fileName,
                        scale
                    );
                    ImGui::TableNextColumn();
                    drawInfoCell(
                        "playback.replayBrowser.field.filePath"_tr().c_str(),
                        dirPath.empty() ? unknownLabel : dirPath,
                        scale
                    );
                }
                ImGui::EndTable();
            }
        }
        ImGui::PopStyleVar();
        if (isCompact) {
            ImGui::PopStyleVar();
        }
    }
    ImGui::EndChild();

    float const       availW = ImGui::GetContentRegionAvail().x;
    ImDrawList* const dl     = ImGui::GetWindowDrawList();
    ImVec2 const      lineL  = ImGui::GetCursorScreenPos();
    dl->AddLine(lineL, {lineL.x + availW, lineL.y}, theme::kBorderSubtle, 1.0f);
    ImGui::Dummy({0.0f, isCompact ? 6.0f * scale : 10.0f * scale});

    double const now        = ImGui::GetTime();
    bool const   showCopied = now < mCopiedFeedbackUntil;
    bool const   canReveal  = ports::platformHost().traits().supportsRevealPath && !status.outputPath.empty();
    float const  gap        = 8.0f * scale;

    std::string const copyLabel = showCopied ? trOrFallback("playback.refactorEditor.export.copiedPath", "已复制路径")
                                             : "playback.replayBrowser.action.copyPath"_tr();

    if (!isCompact) {
        std::string const backLabel   = trOrFallback("playback.refactorEditor.export.backToEditor", "返回编辑器");
        std::string const locateLabel = trOrFallback("playback.refactorEditor.export.locateFile", "定位文件");
        float const       padX        = 24.0f * scale;
        float const       backW       = ImGui::CalcTextSize(backLabel.c_str()).x + padX;
        float const       copyW = ImGui::CalcTextSize((std::string(ICON_COPY) + "  " + copyLabel).c_str()).x + padX;
        float const       locateW =
            ImGui::CalcTextSize((std::string(ICON_FOLDER_OPEN) + "  " + locateLabel).c_str()).x + padX;

        export_page_detail::pushButtonColors(false);
        if (ImGui::Button((backLabel + "##receipt-back").c_str(), {backW, btnH})) {
            closeRequested = true;
        }
        ImGui::PopStyleColor(4);

        float const rightStart = availW - copyW - gap - locateW;
        if (rightStart > backW + gap) {
            ImGui::SameLine(0.0f, rightStart - backW);
        } else {
            ImGui::SameLine(0.0f, gap);
        }

        export_page_detail::pushButtonColors(false);
        if (ImGui::Button((std::string(ICON_COPY) + "  " + copyLabel + "##receipt-copy").c_str(), {copyW, btnH})) {
            if (!fullPath.empty()) {
                ImGui::SetClipboardText(fullPath.c_str());
                mCopiedFeedbackUntil = now + 2.0;
            }
        }
        ImGui::PopStyleColor(4);

        ImGui::SameLine(0.0f, gap);
        ImGui::BeginDisabled(!canReveal);
        export_page_detail::pushButtonColors(true);
        if (ImGui::Button(
                (std::string(ICON_FOLDER_OPEN) + "  " + locateLabel + "##receipt-locate").c_str(),
                {locateW, btnH}
            )) {
            playback::utils::revealInExplorer(status.outputPath);
        }
        ImGui::PopStyleColor(4);
        ImGui::EndDisabled();
    } else {
        std::string const openLocLabel = trOrFallback("playback.refactorEditor.export.openLocation", "打开位置");
        if (canReveal) {
            float const halfW = (availW - gap) * 0.5f;
            export_page_detail::pushButtonColors(false);
            if (ImGui::Button(
                    (std::string(ICON_COPY) + "  " + copyLabel + "##receipt-copy-c").c_str(),
                    {halfW, btnH}
                )) {
                if (!fullPath.empty()) {
                    ImGui::SetClipboardText(fullPath.c_str());
                    mCopiedFeedbackUntil = now + 2.0;
                }
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine(0.0f, gap);
            export_page_detail::pushButtonColors(true);
            if (ImGui::Button(
                    (std::string(ICON_FOLDER_OPEN) + "  " + openLocLabel + "##receipt-open-c").c_str(),
                    {-FLT_MIN, btnH}
                )) {
                playback::utils::revealInExplorer(status.outputPath);
            }
            ImGui::PopStyleColor(4);
        } else {
            std::string const backLabel = trOrFallback("playback.refactorEditor.export.backToEditor", "返回编辑");
            float const       halfW     = (availW - gap) * 0.5f;
            export_page_detail::pushButtonColors(false);
            if (ImGui::Button((backLabel + "##receipt-back-c").c_str(), {halfW, btnH})) {
                closeRequested = true;
            }
            ImGui::PopStyleColor(4);

            ImGui::SameLine(0.0f, gap);
            export_page_detail::pushButtonColors(true);
            if (ImGui::Button(
                    (std::string(ICON_COPY) + "  " + copyLabel + "##receipt-copy-full").c_str(),
                    {-FLT_MIN, btnH}
                )) {
                if (!fullPath.empty()) {
                    ImGui::SetClipboardText(fullPath.c_str());
                    mCopiedFeedbackUntil = now + 2.0;
                }
            }
            ImGui::PopStyleColor(4);
        }
    }
}

void EditorModalHost::drawSettingsBodyHost(
    EditorFrameContext const& ctx,
    DetailsPanel&             detailsPanel,
    bool                      isCompact,
    float                     scale,
    bool&                     closeRequested
) {
    std::string const title = "playback.refactorEditor.compactShell.settings"_tr();
    drawHeaderBar(title.c_str(), ICON_SETTINGS, theme::kAccent, isCompact, scale, closeRequested);

    float const btnH    = isCompact ? 46.0f * scale : std::max(metrics::control(), 34.0f * scale);
    float const footerH = btnH + 18.0f * scale;
    float const bodyH   = std::max(1.0f, ImGui::GetContentRegionAvail().y - footerH);

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.0f, 0.0f});
    if (ImGui::BeginChild("##SettingsModalBody", {0.0f, bodyH}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            mSettingsPressOnItem = ImGui::IsAnyItemHovered();
        }
        bool const dragActive =
            ImGui::IsMouseDown(ImGuiMouseButton_Left) && ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
        float const dragDelta =
            mSettingsDragScroll.update(dragActive, ImGui::GetIO().MousePos.y, mSettingsPressOnItem, scale);
        if (dragDelta != 0.0f) {
            ImGui::SetScrollY(ImGui::GetScrollY() - dragDelta);
        }

        detailsPanel.drawSettingsBody(ctx);
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();

    float const       availW = ImGui::GetContentRegionAvail().x;
    ImDrawList* const dl     = ImGui::GetWindowDrawList();
    ImVec2 const      lineL  = ImGui::GetCursorScreenPos();
    dl->AddLine(lineL, {lineL.x + availW, lineL.y}, theme::kBorderSubtle, 1.0f);
    ImGui::Dummy({0.0f, 10.0f * scale});

    std::string const closeLabel = "playback.refactorEditor.compactShell.close"_tr();
    export_page_detail::pushButtonColors(false);
    if (ImGui::Button((closeLabel + "##settings-modal-close").c_str(), {-FLT_MIN, btnH})) {
        closeRequested = true;
    }
    ImGui::PopStyleColor(4);
}

} // namespace playback::editor::ui
