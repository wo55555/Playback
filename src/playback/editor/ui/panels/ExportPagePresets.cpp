#include "ExportPage.h"

#include "ExportPageLayout.h"
#include "InspectorCards.h"
#include "playback/core/i18n/I18n.h"
#include "playback/editor/ui/EditorTheme.h"
#include "playback/editor/ui/components/PropertyControls.h"
#include "playback/editor/ui/components/Widgets.h"
#include "playback/editor/ui/iconfont.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSummary.h"
#include "playback/ports/PlatformHost.h"

#include "imgui.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::editor::ui {

using namespace playback::i18n::literals;
using namespace export_page_detail;

namespace ex = playback::exporting;

namespace export_page_detail {

bool supportsVideoExport() noexcept;

std::vector<ex::ExportPreset> pngSequenceBuiltInPresets() {
    auto const makePngPreset = [](std::string id, std::string nameKey, uint32_t width, uint32_t height, int64_t fps) {
        ex::ExportPreset preset;
        preset.id                    = std::move(id);
        preset.name                  = std::move(nameKey);
        preset.builtIn               = true;
        preset.container             = ex::ExportContainer::PngSequence;
        preset.videoCodec            = ex::ExportVideoCodec::Png;
        preset.encoder               = ex::ExportEncoderBackend::Software;
        preset.quality               = ex::ExportQuality::Lossless;
        preset.resolutionX           = width;
        preset.resolutionY           = height;
        preset.frameRate             = {fps, 1};
        preset.ssaa                  = 1;
        preset.transparentBackground = false;
        preset.audio                 = false;
        return preset;
    };

    // 0×0 means the captured surface. A host that cannot resize that surface must not offer a larger preset.
    bool const nativeSurface = ports::platformHost().traits().exportsAtNativeSurfaceSize;
    uint32_t   nativeW       = nativeSurface ? 0 : 1920;
    uint32_t   nativeH       = nativeSurface ? 0 : 1080;
    if (!nativeSurface && ImGui::GetCurrentContext() != nullptr) {
        ImVec2 const display = ImGui::GetIO().DisplaySize;
        if (display.x >= static_cast<float>(kMinExportDimension)
            && display.y >= static_cast<float>(kMinExportDimension)) {
            nativeW = static_cast<uint32_t>(std::clamp(
                static_cast<int>(std::lround(display.x)),
                kMinExportDimension,
                static_cast<int>(ex::MaxExportResolution)
            ));
            nativeH = static_cast<uint32_t>(std::clamp(
                static_cast<int>(std::lround(display.y)),
                kMinExportDimension,
                static_cast<int>(ex::MaxExportResolution)
            ));
        }
    }

    if (nativeSurface) {
        return {makePngPreset("builtin.png-native", "export.preset.png_native", nativeW, nativeH, 60)};
    }
    return {
        makePngPreset("builtin.png-1080p60", "export.preset.png_1080p60", 1920, 1080, 60),
        makePngPreset("builtin.png-720p30", "export.preset.png_720p30", 1280, 720, 30),
        makePngPreset("builtin.png-native", "export.preset.png_native", nativeW, nativeH, 60),
    };
}

} // namespace export_page_detail

namespace {

[[nodiscard]] std::string pngPresetLabel(std::string_view key) {
    auto const& catalog = playback::i18n::Catalog::instance();
    if (catalog.hasKey(key)) return playback::i18n::tr(key);
    std::string const fullKey = "playback.refactorEditor." + std::string(key);
    if (catalog.hasKey(fullKey)) return playback::i18n::tr(fullKey);
    if (key == "export.preset.png_1080p60") return "1080p 60 PNG";
    if (key == "export.preset.png_720p30") return "720p 30 PNG";
    if (key == "export.preset.png_native") {
        return catalog.activeLocale().starts_with("zh") ? "原生 60 PNG" : "Native 60 PNG";
    }
    return std::string(key);
}

// "1920×1080 · 60 FPS · H.264", the dim line next to a user preset's name.
std::string presetSummary(ex::ExportPreset const& preset) {
    int64_t const     den = std::max<int64_t>(1, preset.frameRate.denominator);
    long long const   fps = std::llround(static_cast<double>(preset.frameRate.numerator) / static_cast<double>(den));
    std::string const res = std::to_string(preset.resolutionX) + timesSign() + std::to_string(preset.resolutionY);
    return res + " · " + std::to_string(fps) + " FPS · " + std::string(ex::codecDisplayName(preset.videoCodec));
}

// 取消 and a primary button, right-aligned and stacked full width when they don't fit.
// Returns 1 for the primary button, -1 for 取消, 0 otherwise. `danger` draws the primary as red text.
int dialogButtons(
    std::string const& cancel,
    std::string const& primary,
    bool               primaryEnabled,
    char const*        disabledReason,
    bool               danger
) {
    float const scale    = metrics::scale();
    float const h        = metrics::control();
    float const gap      = 6.0f * scale;
    float const pad      = 14.0f * scale;
    float const cancelW  = ImGui::CalcTextSize(cancel.c_str()).x + pad * 2.0f;
    float const primaryW = ImGui::CalcTextSize(primary.c_str()).x + pad * 2.0f;
    float const avail    = ImGui::GetContentRegionAvail().x;
    bool const  stack    = cancelW + gap + primaryW > avail;
    if (!stack) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - cancelW - gap - primaryW);
    int result = 0;
    pushButtonColors(false);
    if (ImGui::Button(cancel.c_str(), {stack ? -FLT_MIN : cancelW, h})) result = -1;
    ImGui::PopStyleColor(4);
    if (!stack) ImGui::SameLine(0.0f, gap);
    pushButtonColors(!danger);
    if (danger) ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
    ImGui::BeginDisabled(!primaryEnabled);
    if (ImGui::Button(primary.c_str(), {stack ? -FLT_MIN : primaryW, h})) result = 1;
    ImGui::EndDisabled();
    ImGui::PopStyleColor(danger ? 5 : 4);
    if (!primaryEnabled && disabledReason) widgets::itemTooltip(trKey(disabledReason).c_str());
    return result;
}

} // namespace

void ExportPage::selectPreset(ex::ExportPreset const& preset) {
    auto const       traits        = ports::platformHost().traits();
    bool const       supportsVideo = export_page_detail::supportsVideoExport() && traits.supportsVideoEncoding;
    ex::ExportPreset copy          = preset;
    if (!supportsVideo) {
        copy.container  = ex::ExportContainer::PngSequence;
        copy.videoCodec = ex::ExportVideoCodec::Png;
        copy.encoder    = ex::ExportEncoderBackend::Software;
        copy.quality    = ex::ExportQuality::Lossless;
        if (!traits.supportsExternalAudio) {
            copy.audio = false;
        }
    }
    auto changes = ex::selectExportPreset(mState, copy, mCaps, ex::queryTransparentBackground(mState.settings));
    if (!traits.supportsExternalAudio) {
        mState.settings.externalAudio = false;
    }
    if (traits.exportsAtNativeSurfaceSize) {
        mState.settings.resolutionX = 0;
        mState.settings.resolutionY = 0;
        mState.settings.ssaa        = 1;
    }
    mCustomResolution = false;
    if (changes.empty()) {
        mState.normalizeNote.clear();
        return;
    }
    mState.normalizeNote.show(std::move(changes), mState.settings);
}

void ExportPage::openPresetDialog(PresetDialog dialog, std::string targetId, std::string const& name) {
    std::size_t length = std::min(name.size(), mPresetNameBuffer.size() - 1);
    // Never cut a UTF-8 sequence in half.
    while (length > 0 && length < name.size() && (static_cast<unsigned char>(name[length]) & 0xc0) == 0x80) --length;
    std::fill(mPresetNameBuffer.begin(), mPresetNameBuffer.end(), '\0');
    std::copy_n(name.data(), length, mPresetNameBuffer.data());
    mPresetDialog        = dialog;
    mPresetTargetId      = std::move(targetId);
    mPresetDialogPending = true;
    mFormatTableOpen     = false;
}

void ExportPage::savePresetStore() {
    bool                  saved = false;
    std::filesystem::path path;
    ex::withUserExportPresets([&](ex::ExportPresetStore& store) {
        path = store.path();
        try {
            saved = store.save();
        } catch (std::exception const&) {
            saved = false;
        }
    });
    mPresetStoreError = saved ? std::string{} : "playback.refactorEditor.export.presetSaveFailed"_tr(pathUtf8(path));
}

void ExportPage::drawPresetsCard() {
    float const         scale  = metrics::scale();
    std::string const   title  = "playback.refactorEditor.export.cardPresets"_tr();
    std::string const   action = "playback.refactorEditor.export.presetSaveAs"_tr();
    CollapsibleCardSpec spec{"##export-presets", title.c_str()};
    if (ex::presetModified(mState)) spec.badge = "playback.refactorEditor.export.presetModified"_tr();
    spec.actionLabel       = action.c_str();
    bool       saveClicked = false;
    bool const open        = beginCollapsibleCard(spec, mPresetsOpen, &saveClicked);
    if (saveClicked) {
        std::string const defaultName = "playback.refactorEditor.export.presetDefaultName"_tr();
        std::string const unique =
            ex::withUserExportPresets([&](auto const& store) { return store.uniqueName(defaultName); });
        openPresetDialog(PresetDialog::Save, {}, unique);
    }
    if (!open) return;

    std::string const selectedId = mState.preset ? mState.preset->id : std::string{};
    auto*             drawList   = ImGui::GetWindowDrawList();

    // Built-ins: chips with a dim lock, wrapping like the scene chips.
    // The chips use the whole card width so several fit on a line in a narrow inspector.
    ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetBuiltInLabel"_tr().c_str());
    {
        constexpr float   chipPad = 4.0f;
        float const       lockGap = metrics::iconTextGap();
        float const       gap     = std::round(3.0f * scale);
        float const       availW  = ImGui::GetContentRegionAvail().x;
        float const       lockW   = ImGui::CalcTextSize(ICON_LOCK).x;
        std::string const locked  = "playback.refactorEditor.export.presetBuiltInLocked"_tr();
        bool const        supportsVideo =
            export_page_detail::supportsVideoExport() && ports::platformHost().traits().supportsVideoEncoding;
        std::vector<ex::ExportPreset> const pngPresets =
            supportsVideo ? std::vector<ex::ExportPreset>{} : export_page_detail::pngSequenceBuiltInPresets();
        auto const&              presets = supportsVideo ? ex::builtInExportPresets() : pngPresets;
        std::vector<std::string> names;
        std::vector<float>       widths;
        for (auto const& preset : presets) {
            names.push_back(supportsVideo ? trKey(preset.name.c_str()) : pngPresetLabel(preset.name));
            widths.push_back(
                std::min(availW, chipPad * 2.0f + lockW + lockGap + ImGui::CalcTextSize(names.back().c_str()).x)
            );
        }
        auto const lines = export_layout::flowLines(widths, gap, availW);
        for (std::size_t i = 0; i < presets.size(); ++i) {
            auto const&        preset = presets[i];
            std::string const& name   = names[i];
            float const        w      = widths[i];
            if (i > 0 && lines[i] == lines[i - 1]) ImGui::SameLine(0.0f, gap);
            ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {1.0f, 0.5f});
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {chipPad, ImGui::GetStyle().FramePadding.y});
            bool const clicked = property::choiceChip((name + "##" + preset.id).c_str(), preset.id == selectedId, w);
            ImGui::PopStyleVar(2);
            ImVec2 const min = ImGui::GetItemRectMin();
            ImVec2 const max = ImGui::GetItemRectMax();
            drawList->AddText(
                {min.x + chipPad, std::round((min.y + max.y - ImGui::GetFontSize()) * 0.5f)},
                theme::kTextDim,
                ICON_LOCK
            );
            widgets::itemTooltip(locked.c_str());
            if (clicked) selectPreset(preset);
        }
    }

    // The user's presets: a row each, with a ⋯ menu.
    ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetMine"_tr().c_str());
    auto const presets = ex::withUserExportPresets([](auto const& store) { return store.presets(); });
    if (presets.empty()) drawWrappedHint("playback.refactorEditor.export.presetMineEmpty"_tr());
    std::optional<ex::ExportPreset> picked;
    float const                     rowH    = metrics::control();
    float const                     btnW    = metrics::iconButton();
    std::string const               moreTip = "playback.refactorEditor.export.presetMore"_tr();
    for (auto const& preset : presets) {
        ImGui::PushID(preset.id.c_str());
        float const  rowW = ImGui::GetContentRegionAvail().x;
        float const  selW = std::max(1.0f, rowW - btnW - 4.0f * scale);
        ImVec2 const pos  = ImGui::GetCursorScreenPos();
        float const  rowY = ImGui::GetCursorPosY();
        if (ImGui::Selectable("##preset-row", preset.id == selectedId, ImGuiSelectableFlags_None, {selW, rowH})) {
            picked = preset;
        }
        float const       textY    = std::round(pos.y + (rowH - ImGui::GetFontSize()) * 0.5f);
        float const       nameW    = ImGui::CalcTextSize(preset.name.c_str()).x;
        float const       summaryX = pos.x + 6.0f * scale + std::max(nameW + 14.0f * scale, 96.0f * scale);
        std::string const summary  = presetSummary(preset);
        std::string const shown    = ellipsizeEnd(summary, std::max(0.0f, pos.x + selW - 4.0f * scale - summaryX));
        if (shown != summary) widgets::itemTooltip((preset.name + "\n" + summary).c_str());
        drawList->PushClipRect(pos, {pos.x + selW - 4.0f * scale, pos.y + rowH}, true);
        drawList->AddText({pos.x + 6.0f * scale, textY}, theme::kText, preset.name.c_str());
        drawList->AddText({summaryX, textY}, theme::kTextDim, shown.c_str());
        drawList->PopClipRect();
        ImGui::SameLine(0.0f, 4.0f * scale);
        ImGui::SetCursorPosY(rowY + std::max(0.0f, (rowH - btnW) * 0.5f));
        if (widgets::iconToggle(
                "##preset-more",
                ICON_MORE,
                moreTip.c_str(),
                mPresetMenuVisible && mPresetTargetId == preset.id
            )) {
            mPresetTargetId    = preset.id;
            mPresetMenuMin     = ImGui::GetItemRectMin();
            mPresetMenuMax     = ImGui::GetItemRectMax();
            mPresetMenuPending = true;
            mFormatTableOpen   = false;
        }
        // Pad with an item: moving the cursor past the last item would extend the card without one.
        float const rowEnd = rowY + rowH + ImGui::GetStyle().ItemSpacing.y;
        if (ImGui::GetCursorPosY() < rowEnd) {
            ImGui::Dummy({0.0f, std::max(0.0f, rowEnd - ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y)});
        }
        ImGui::PopID();
    }
    if (picked) selectPreset(*picked);

    if (mState.preset && !ex::presetModified(mState)) {
        for (char const* note : mState.preset->notes) drawWrappedHint(trKey(note));
    }
    if (!mPresetStoreError.empty()) drawWrappedHint(mPresetStoreError);
    endCollapsibleCard();
}

void ExportPage::drawPresetPopups() {
    float const       scale         = metrics::scale();
    std::string const renameLabel   = "playback.refactorEditor.export.presetRename"_tr();
    std::string const overwriteText = "playback.refactorEditor.export.presetOverwrite"_tr();
    std::string const deleteLabel   = "playback.refactorEditor.export.presetDelete"_tr();
    std::string const cancelLabel   = "playback.refactorEditor.export.presetCancel"_tr();

    // The ⋯ menu opens under its button, right edges aligned.
    float menuW = 0.0f;
    for (auto const* label : {&renameLabel, &overwriteText, &deleteLabel}) {
        menuW = std::max(menuW, ImGui::CalcTextSize(label->c_str()).x);
    }
    menuW += 40.0f * scale;
    if (mPresetMenuPending) {
        mPresetMenuPending = false;
        widgets::openAnchoredPopup("##preset-menu", {mPresetMenuMax.x - menuW, mPresetMenuMin.y}, mPresetMenuMax);
    }
    mPresetMenuVisible = false;
    if (widgets::beginAnchoredPopup("##preset-menu", menuW)) {
        mPresetMenuVisible    = true;
        auto const targetName = ex::withUserExportPresets([&](auto const& store) -> std::optional<std::string> {
            auto const* target = store.find(mPresetTargetId);
            return target ? std::optional<std::string>(target->name) : std::nullopt;
        });
        if (!targetName) {
            ImGui::CloseCurrentPopup();
        } else {
            if (ImGui::Selectable(renameLabel.c_str())) {
                openPresetDialog(PresetDialog::Rename, mPresetTargetId, *targetName);
            }
            if (ImGui::Selectable(overwriteText.c_str())) {
                bool const overwritten = ex::withUserExportPresets([&](ex::ExportPresetStore& store) {
                    return store.overwrite(mPresetTargetId, ex::capturePreset(mState.settings, *targetName));
                });
                if (overwritten) {
                    ex::rebaselinePreset(mState, mPresetTargetId);
                    savePresetStore();
                }
            }
            ImGui::Separator();
            ImGui::PushStyleColor(ImGuiCol_Text, theme::kError);
            if (ImGui::Selectable(deleteLabel.c_str())) {
                openPresetDialog(PresetDialog::Delete, mPresetTargetId, *targetName);
            }
            ImGui::PopStyleColor();
        }
        widgets::endAnchoredPopup();
    }

    if (mPresetDialogPending) {
        mPresetDialogPending = false;
        ImGui::OpenPopup("##preset-dialog");
    }
    if (mPresetDialog == PresetDialog::None) return;
    float const width = 320.0f * scale;
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, {0.5f, 0.5f});
    ImGui::SetNextWindowSizeConstraints({width, 0.0f}, {width, FLT_MAX});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {14.0f * scale, 12.0f * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.0f * scale);
    bool const open = ImGui::BeginPopupModal(
        "##preset-dialog",
        nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings
    );
    ImGui::PopStyleVar(2);
    if (!open) {
        mPresetDialog = PresetDialog::None;
        return;
    }

    std::optional<std::string> targetName;
    if (mPresetDialog != PresetDialog::Save) {
        targetName = ex::withUserExportPresets([&](auto const& store) -> std::optional<std::string> {
            auto const* target = store.find(mPresetTargetId);
            return target ? std::optional<std::string>(target->name) : std::nullopt;
        });
    }
    bool close = mPresetDialog != PresetDialog::Save && !targetName;
    if (!close && mPresetDialog == PresetDialog::Delete) {
        ImGui::TextUnformatted("playback.refactorEditor.export.presetDeleteTitle"_tr().c_str());
        ImGui::Dummy({0.0f, 4.0f * scale});
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetDeleteConfirm"_tr(*targetName).c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy({0.0f, 8.0f * scale});
        int const choice = dialogButtons(cancelLabel, deleteLabel, true, nullptr, true);
        if (choice == 1) {
            std::string const id = mPresetTargetId;
            ex::withUserExportPresets([&](ex::ExportPresetStore& store) { store.remove(id); });
            if (mState.preset && mState.preset->id == id) mState.preset.reset();
            savePresetStore();
        }
        close = choice != 0;
    } else if (!close) {
        bool const saving = mPresetDialog == PresetDialog::Save;
        ImGui::TextUnformatted((saving ? "playback.refactorEditor.export.presetSaveTitle"_tr()
                                       : "playback.refactorEditor.export.presetRenameTitle"_tr())
                                   .c_str());
        ImGui::Dummy({0.0f, 4.0f * scale});
        ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetNameLabel"_tr().c_str());
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-FLT_MIN);
        bool const entered = ImGui::InputTextWithHint(
            "##preset-name",
            "playback.refactorEditor.export.presetNamePlaceholder"_tr().c_str(),
            mPresetNameBuffer.data(),
            mPresetNameBuffer.size(),
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll
        );
        std::string const name  = ex::trimmedPresetName(mPresetNameBuffer.data());
        bool const        valid = !name.empty();
        if (valid && !(targetName && *targetName == name)) {
            std::string const unique =
                ex::withUserExportPresets([&](auto const& store) { return store.uniqueName(name); });
            if (unique != name) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("%s", "playback.refactorEditor.export.presetNameTaken"_tr(unique).c_str());
                ImGui::PopTextWrapPos();
            }
        }
        ImGui::Dummy({0.0f, 8.0f * scale});
        int choice = dialogButtons(
            cancelLabel,
            "playback.refactorEditor.export.presetSave"_tr(),
            valid,
            "playback.refactorEditor.export.presetNameEmpty",
            false
        );
        if (entered && valid) choice = 1;
        if (choice == 1) {
            if (saving) {
                std::string const id = ex::withUserExportPresets([&](ex::ExportPresetStore& store) {
                    return store.add(ex::capturePreset(mState.settings, name)).id;
                });
                ex::rebaselinePreset(mState, id);
            } else {
                ex::withUserExportPresets([&](ex::ExportPresetStore& store) { store.rename(mPresetTargetId, name); });
            }
            savePresetStore();
        }
        close = choice != 0;
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        close = true;
        widgets::consumeEscape();
    }
    if (close) {
        ImGui::CloseCurrentPopup();
        mPresetDialog = PresetDialog::None;
    }
    ImGui::EndPopup();
}

} // namespace playback::editor::ui
