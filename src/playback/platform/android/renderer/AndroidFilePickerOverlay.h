#pragma once

#include "playback/core/ui/FileBrowserModel.h"
#include "playback/core/ui/HostTypes.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>

namespace playback::platform::android {

class AndroidFilePickerOverlay {
public:
    AndroidFilePickerOverlay();
    ~AndroidFilePickerOverlay();
    AndroidFilePickerOverlay(AndroidFilePickerOverlay const&)            = delete;
    AndroidFilePickerOverlay& operator=(AndroidFilePickerOverlay const&) = delete;

    void openPicker(
        core::ui::FilePickRequest              request,
        std::vector<core::ui::FileBrowserRoot> roots,
        core::ui::FilePickCallback             callback
    );
    void openRevealBrowser(
        std::filesystem::path                  targetPath,
        std::vector<core::ui::FileBrowserRoot> roots,
        std::string                            bannerMessage
    );
    void               showToast(std::string message, float durationSeconds = 3.5f);
    void               cancelActive();
    [[nodiscard]] bool isOpen() const noexcept;
    void               draw(int surfaceW, int surfaceH, float dpiScale);

private:
    struct Request {
        core::ui::FilePickRequest              pick;
        std::vector<core::ui::FileBrowserRoot> roots;
        std::optional<std::string>             revealBanner;
    };

    void                                 enqueue(Request request, core::ui::FilePickCallback callback);
    void                                 drawControls(float scale);
    std::optional<std::filesystem::path> drawEntries(float height, float rowHeight);

    std::mutex                            mMutex;
    std::atomic<bool>                     mOpen{false};
    std::optional<Request>                mPending;
    core::ui::FilePickCallback            mCallback;
    std::string                           mToast;
    std::chrono::steady_clock::time_point mToastUntil{};

    // Render thread only. No filesystem or ImGui work under mMutex.
    core::ui::FileBrowserModel mModel;
    std::optional<std::string> mRevealBanner;
    char                       mSearch[512]{};
    char                       mFolderName[256]{};
    bool                       mCreating{false};
    bool                       mResetScroll{false};
    bool                       mDragging{false};
    int                        mSession{0};
};

} // namespace playback::platform::android
