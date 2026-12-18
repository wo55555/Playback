#pragma once

#include "playback/core/ui/FileBrowserModel.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace playback::platform::android {

class AndroidFilePickerOverlay;
[[nodiscard]] AndroidFilePickerOverlay& filePickerOverlay();

enum class RevealOutcome : std::uint8_t { Failed, OpenedSystemIntent, CopiedPathFallback };

struct RevealResult {
    RevealOutcome outcome{RevealOutcome::Failed};
    std::string   detail;
};

class AndroidJniBridge final {
public:
    [[nodiscard]] static AndroidJniBridge& instance() noexcept;
    explicit AndroidJniBridge(void* javaVm = nullptr) noexcept;
    AndroidJniBridge(AndroidJniBridge const&)            = delete;
    AndroidJniBridge& operator=(AndroidJniBridge const&) = delete;
    AndroidJniBridge(AndroidJniBridge&& other) noexcept;
    AndroidJniBridge& operator=(AndroidJniBridge&& other) noexcept;

    void                                                 setJavaVm(void* javaVm) noexcept;
    [[nodiscard]] std::vector<core::ui::FileBrowserRoot> queryStorageRoots(
        std::filesystem::path const& modDir,
        std::filesystem::path const& dataDir,
        std::filesystem::path const& exportRootDir
    ) const;
    [[nodiscard]] RevealResult revealPath(std::filesystem::path const& path) const;
    [[nodiscard]] bool         copyTextToClipboard(std::string_view text) const;
    [[nodiscard]] bool         configureSoftKeyboardInputType(bool numericOnly) const;
    [[nodiscard]] int          querySoftKeyboardHeightPx(int surfaceHeightPx = 0) const;

private:
    std::atomic<void*> mJavaVm;
};

} // namespace playback::platform::android
