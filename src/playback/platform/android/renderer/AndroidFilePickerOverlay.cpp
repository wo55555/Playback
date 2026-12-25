#include "playback/platform/android/renderer/AndroidFilePickerOverlay.h"

#include "playback/utils/PathUtf8.h"

#include "imgui.h"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace playback::platform::android {
namespace {

constexpr char kPopup[] = "##pb_android_file_picker";

std::string formatSize(std::uint64_t bytes) {
    constexpr char const* units[] = {"B", "KB", "MB", "GB"};
    double                value   = static_cast<double>(bytes);
    int                   unit    = 0;
    while (value >= 1024.0 && unit < 3) {
        value /= 1024.0;
        ++unit;
    }
    char text[40];
    std::snprintf(text, sizeof(text), "%.*f %s", unit ? 1 : 0, value, units[unit]);
    return text;
}

void drawToast(std::string const& message, float width, float height, float scale) {
    ImGui::SetNextWindowPos({width * 0.5f, height - 28 * scale}, ImGuiCond_Always, {0.5f, 1});
    ImGui::SetNextWindowBgAlpha(0.94f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16 * scale, 9 * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 24 * scale);
    constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs
                         | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing;
    if (ImGui::Begin("##pb_android_path_toast", nullptr, flags)) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::min(width * 0.8f, 480 * scale));
        ImGui::TextUnformatted(message.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace

AndroidFilePickerOverlay::AndroidFilePickerOverlay()  = default;
AndroidFilePickerOverlay::~AndroidFilePickerOverlay() = default;

void AndroidFilePickerOverlay::enqueue(Request request, core::ui::FilePickCallback callback) {
    {
        std::lock_guard lock(mMutex);
        mPending = std::move(request);
        mCallback.swap(callback);
        mOpen = true;
    }
    if (callback) callback(std::nullopt);
}

void AndroidFilePickerOverlay::openPicker(
    core::ui::FilePickRequest              request,
    std::vector<core::ui::FileBrowserRoot> roots,
    core::ui::FilePickCallback             callback
) {
    enqueue({std::move(request), std::move(roots), std::nullopt}, std::move(callback));
}

void AndroidFilePickerOverlay::openRevealBrowser(
    std::filesystem::path                  targetPath,
    std::vector<core::ui::FileBrowserRoot> roots,
    std::string                            bannerMessage
) {
    core::ui::FilePickRequest request;
    request.title      = "Browse files";
    request.initialDir = std::move(targetPath);
    enqueue({std::move(request), std::move(roots), std::move(bannerMessage)}, {});
}

void AndroidFilePickerOverlay::showToast(std::string message, float durationSeconds) {
    using namespace std::chrono;
    std::lock_guard lock(mMutex);
    mToast      = std::move(message);
    mToastUntil = steady_clock::now() + duration_cast<steady_clock::duration>(duration<float>(durationSeconds));
}

void AndroidFilePickerOverlay::cancelActive() {
    core::ui::FilePickCallback callback;
    {
        std::lock_guard lock(mMutex);
        mPending.reset();
        mCallback.swap(callback);
        mOpen = false;
    }
    if (callback) callback(std::nullopt);
}

bool AndroidFilePickerOverlay::isOpen() const noexcept { return mOpen.load(); }

void AndroidFilePickerOverlay::drawControls(float scale) {
    bool const folder = mModel.mode() == core::ui::FilePickMode::OpenFolder;
    ImGui::TextUnformatted(mModel.title().empty() ? (folder ? "Select folder" : "Open file") : mModel.title().c_str());
    if (mRevealBanner && !mRevealBanner->empty()) ImGui::TextWrapped("%s", mRevealBanner->c_str());

    auto const& style      = ImGui::GetStyle();
    float const width      = ImGui::GetContentRegionAvail().x;
    auto        nextButton = [&](char const* label) {
        float const need = ImGui::CalcTextSize(label).x + 2 * style.FramePadding.x + style.ItemSpacing.x;
        if (ImGui::GetItemRectMax().x + need <= ImGui::GetCursorScreenPos().x + width) ImGui::SameLine();
    };
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetFrameHeight() * 0.5f);
    for (std::size_t i = 0; i < mModel.roots().size(); ++i) {
        auto const& root = mModel.roots()[i];
        if (i) nextButton(root.label.c_str());
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Button(root.label.c_str())) mResetScroll = mModel.selectRoot(i);
        ImGui::PopID();
    }
    ImGui::PopStyleVar();

    ImGui::BeginDisabled(!mModel.canNavigateUp());
    if (ImGui::Button("Up")) mResetScroll = mModel.navigateUp();
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Refresh")) mModel.refresh();
    bool hidden = mModel.showHidden();
    nextButton("Hidden     ");
    if (ImGui::Checkbox("Hidden", &hidden)) mModel.setShowHidden(hidden);
    if (folder) {
        nextButton("+ New Folder");
        if (ImGui::Button("+ New Folder")) {
            mCreating      = !mCreating;
            mFolderName[0] = '\0';
        }
    }
    ImGui::TextWrapped("%s", core::util::pathToUtf8(mModel.currentDir()).c_str());
    if (mCreating) {
        float const button = ImGui::CalcTextSize("Create").x + style.FramePadding.x * 2;
        ImGui::SetNextItemWidth(-button - style.ItemSpacing.x);
        ImGui::InputTextWithHint("##folder", "Folder name", mFolderName, sizeof(mFolderName));
        ImGui::SameLine();
        if (ImGui::Button("Create") && mModel.createSubdirectory(mFolderName)) {
            mCreating    = false;
            mResetScroll = true;
        }
    }

    auto const& filters = mModel.filters();
    float const combo   = std::min(width * 0.42f, 220 * scale);
    ImGui::SetNextItemWidth(filters.size() > 1 ? -combo - style.ItemSpacing.x : -1.0f);
    if (mModel.searchQuery().empty()) mSearch[0] = '\0';
    if (ImGui::InputTextWithHint("##search", "Search", mSearch, sizeof(mSearch))) {
        mModel.setSearchQuery(mSearch);
        mResetScroll = true;
    }
    if (filters.size() > 1) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(combo);
        if (ImGui::BeginCombo("##filter", filters[mModel.activeFilterIndex()].label.c_str())) {
            for (std::size_t i = 0; i < filters.size(); ++i) {
                ImGui::PushID(static_cast<int>(i));
                if (ImGui::Selectable(
                        filters[i].label.c_str(),
                        i == mModel.activeFilterIndex(),
                        0,
                        {0, ImGui::GetFrameHeight()}
                    )) {
                    mModel.setActiveFilterIndex(i);
                    mResetScroll = true;
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    }
    if (!mModel.errorMessage().empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 120, 105, 255));
        ImGui::TextWrapped("%s", mModel.errorMessage().c_str());
        ImGui::PopStyleColor();
    }
}

std::optional<std::filesystem::path> AndroidFilePickerOverlay::drawEntries(float height, float rowHeight) {
    std::optional<std::size_t> tapped;
    bool                       doubleTap = false;
    auto const&                entries   = mModel.entries();
    float const                stride    = rowHeight + ImGui::GetStyle().ItemSpacing.y;
    ImGui::SetNextWindowContentSize({0, stride * entries.size()});
    if (mResetScroll) {
        float const center = mModel.selectedIndex().value_or(0) * stride - (height - rowHeight) * 0.5f;
        ImGui::SetNextWindowScroll({0, std::max(0.0f, center)});
        mResetScroll = false;
    }
    if (ImGui::BeginChild("##entries", {0, height}, ImGuiChildFlags_Borders)) {
        if (entries.empty()) ImGui::TextDisabled("No matching entries");
        if (ImGui::IsMouseClicked(0)) mDragging = false;
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(entries.size()), stride);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                auto const& entry    = entries[i];
                bool const  selected = mModel.selectedIndex() == static_cast<std::size_t>(i);
                ImGui::PushID(i);
                ImVec2 const   pos     = ImGui::GetCursorScreenPos();
                float const    width   = ImGui::GetContentRegionAvail().x;
                constexpr auto flags   = ImGuiSelectableFlags_AllowDoubleClick | ImGuiSelectableFlags_NoAutoClosePopups;
                bool const     pressed = ImGui::Selectable("##row", selected, flags, {width, rowHeight});
                if (ImGui::IsItemActive() && ImGui::IsMouseDragging(0)) mDragging = true;
                if (pressed && !mDragging) {
                    tapped    = i;
                    doubleTap = selected && ImGui::IsMouseDoubleClicked(0);
                }
                // Draw names literally (including ##) and reserve a separate column for metadata.
                auto*       list  = ImGui::GetWindowDrawList();
                float const y     = pos.y + (rowHeight - ImGui::GetTextLineHeight()) * 0.5f;
                auto const  tag   = entry.isDirectory ? std::string("[DIR]") : formatSize(entry.sizeBytes);
                float const right = pos.x + width - ImGui::CalcTextSize(tag.c_str()).x;
                list->AddText({right, y}, ImGui::GetColorU32(ImGuiCol_TextDisabled), tag.c_str());
                list->PushClipRect(pos, {right - ImGui::GetStyle().ItemSpacing.x, pos.y + rowHeight}, true);
                list->AddText({pos.x, y}, ImGui::GetColorU32(ImGuiCol_Text), entry.name.c_str());
                list->PopClipRect();
                ImGui::PopID();
            }
        }
        if (mDragging && ImGui::IsMouseDown(0)) ImGui::SetScrollY(ImGui::GetScrollY() - ImGui::GetIO().MouseDelta.y);
    }
    ImGui::EndChild();

    // Navigation replaces the entire entry vector, so handle it after clipping and drawing.
    if (tapped) {
        if (entries[*tapped].isDirectory) {
            (void)mModel.activateEntry(*tapped);
            mResetScroll = true;
        } else if (doubleTap && !mRevealBanner && mModel.mode() == core::ui::FilePickMode::OpenFile) {
            return mModel.activateEntry(*tapped);
        } else {
            mModel.selectEntry(*tapped);
        }
    }
    return std::nullopt;
}

void AndroidFilePickerOverlay::draw(int surfaceW, int surfaceH, float dpiScale) {
    if (surfaceW <= 0 || surfaceH <= 0 || !ImGui::GetCurrentContext()) return;
    float const            scale = std::clamp(dpiScale, 0.85f, 2.5f);
    std::optional<Request> request;
    std::string            toast;
    bool                   open;
    {
        std::lock_guard lock(mMutex);
        open = mOpen.load();
        request.swap(mPending);
        if (!open && std::chrono::steady_clock::now() < mToastUntil) toast = mToast;
    }
    if (!open) {
        if (mModel.isOpen()) mModel.reset();
        if (ImGui::IsPopupOpen(kPopup) && ImGui::BeginPopupModal(kPopup)) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        if (!toast.empty()) drawToast(toast, surfaceW, surfaceH, scale);
        return;
    }
    if (request) {
        mModel.open(std::move(request->pick), std::move(request->roots));
        mRevealBanner = std::move(request->revealBanner);
        mCreating = mDragging = false;
        mResetScroll          = true;
        ++mSession;
    }
    if (request || !ImGui::IsPopupOpen(kPopup)) ImGui::OpenPopup(kPopup);
    ImGui::SetNextWindowPos({surfaceW * 0.5f, surfaceH * 0.5f}, ImGuiCond_Always, {0.5f, 0.5f});
    ImGui::SetNextWindowSize({std::min(surfaceW * 0.96f, 850 * scale), std::min(surfaceH * 0.95f, 690 * scale)});
    float const row = std::max(40 * scale, ImGui::GetTextLineHeight() + 8 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12 * scale, 10 * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {6 * scale, 4 * scale});
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {8 * scale, (row - ImGui::GetTextLineHeight()) * 0.5f});
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 17 * scale);
    constexpr auto flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove
                         | ImGuiWindowFlags_NoSavedSettings;
    bool                                 close = false;
    std::optional<std::filesystem::path> result;
    if (ImGui::BeginPopupModal(kPopup, nullptr, flags)) {
        ImGui::PushID(mSession);
        drawControls(scale);
        ImGui::PopID();
        float const gap = ImGui::GetStyle().ItemSpacing.y;
        result          = drawEntries(std::max(row * 1.5f, ImGui::GetContentRegionAvail().y - row - gap), row);
        ImGui::PushID(mSession);
        float const width = ImGui::GetContentRegionAvail().x;
        close = ImGui::Button(mRevealBanner ? "Close" : "Cancel", {mRevealBanner ? width : width * 0.32f, row});
        if (!mRevealBanner) {
            ImGui::SameLine();
            ImGui::BeginDisabled(!mModel.canConfirm());
            auto const* label = mModel.mode() == core::ui::FilePickMode::OpenFolder ? "Select This Folder" : "Open";
            if (ImGui::Button(label, {-1, row})) result = mModel.confirm();
            ImGui::EndDisabled();
        }
        ImGui::PopID();
        close = close || result.has_value();
        if (close) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(6);
    if (!close) return;

    mModel.reset();
    core::ui::FilePickCallback callback;
    {
        std::lock_guard lock(mMutex);
        // A replacement queued during this frame owns the new callback.
        if (mPending || !mOpen.load()) return;
        mOpen = false;
        mCallback.swap(callback);
    }
    if (callback) callback(std::move(result));
}

} // namespace playback::platform::android
