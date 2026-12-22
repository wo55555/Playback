#include "playback/ui/HostUi.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/game/System.h"
#include "playback/platform/android/AndroidJniBridge.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/renderer/AndroidFilePickerOverlay.h"
#include "playback/platform/android/runtime/AndroidGameRuntime.h"
#include "playback/utils/Log.h"

#include <system_error>
#include <utility>

namespace playback::exporting {

bool isOfflineRenderClockAvailable() {
    return platform::android::AndroidGameRuntime::instance().isOfflineRenderClockAvailable();
}

} // namespace playback::exporting

namespace playback::platform::android {

AndroidFilePickerOverlay& filePickerOverlay() {
    static auto* picker = new AndroidFilePickerOverlay;
    return *picker;
}

} // namespace playback::platform::android

namespace playback::ui {
namespace {
using platform::android::AndroidJniBridge;
using platform::android::filePickerOverlay;
using platform::android::RevealOutcome;

game::StoragePaths storagePaths() {
    auto result = game::system::storagePaths(game::activeContext());
    if (auto* paths = std::get_if<game::StoragePaths>(&result)) return std::move(*paths);
    return {};
}

std::vector<core::ui::FileBrowserRoot> pickerRoots() {
    auto const paths = storagePaths();
    return AndroidJniBridge::instance().queryStorageRoots(
        std::filesystem::path(paths.root).parent_path(),
        paths.root,
        paths.exports
    );
}
} // namespace

core::ui::PlatformTraits traits() noexcept {
    bool const canEncode = exporting::FfmpegVideoWriter::isAvailable() && exporting::isOfflineRenderClockAvailable();
    return {
        .defaultInputMode           = core::ui::InputMode::Touch,
        .hasDesktopWindow           = false,
        .supportsExternalProcess    = false,
        .caseSensitiveFs            = true,
        .supportsFilePicker         = true,
        .supportsRevealPath         = true,
        .supportsVideoEncoding      = canEncode,
        .supportsGameAudioCapture   = audio::exportcap::isAvailable(),
        .supportsExternalAudio      = true,
        .usesOverlayViewport        = true,
        .exportsAtNativeSurfaceSize = false,
        .supportsCameraRoll         = platform::android::mc::cameraRollAvailable(),
        .supportsHideParticles      = platform::android::mc::particleSuppressionAvailable(),
    };
}

void requestFilePick(core::ui::FilePickRequest request, core::ui::FilePickCallback callback) {
    filePickerOverlay().openPicker(std::move(request), pickerRoots(), std::move(callback));
}

bool revealPath(std::filesystem::path const& path) {
    auto const result = AndroidJniBridge::instance().revealPath(path);
    if (result.outcome == RevealOutcome::OpenedSystemIntent) return true;
    if (result.outcome == RevealOutcome::CopiedPathFallback) {
        filePickerOverlay().openRevealBrowser(path, pickerRoots(), "Path copied to clipboard: " + result.detail);
        return true;
    }
    log::warn(game::activeContext(), "Failed to reveal path: {}", result.detail);
    return false;
}

core::ui::UiFontPaths uiFontPaths() {
    core::ui::UiFontPaths paths;
    auto const appendIfExists = [](std::vector<std::filesystem::path>& dest, std::filesystem::path candidate) {
        std::error_code ec;
        if (std::filesystem::exists(candidate, ec)) dest.push_back(std::move(candidate));
    };

    constexpr char const* kSystemPrimarySansFonts[]{
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
        "/system/fonts/DroidSans.ttf",
    };
    for (auto path : kSystemPrimarySansFonts) appendIfExists(paths.primarySansFonts, path);

    auto const baseModDir  = std::filesystem::path(storagePaths().root).parent_path();
    auto const modFontsDir = baseModDir / "fonts";
    if (!baseModDir.empty()) {
        appendIfExists(paths.cjkFonts, modFontsDir / "ui_cjk.ttf");
        appendIfExists(paths.cjkFonts, modFontsDir / "ui_cjk.otf");
    }
    constexpr char const* kSystemCjkFonts[]{
        "/system/fonts/NotoSansCJK-Regular.ttc",
        "/system/fonts/NotoSansCJK-VF.ttf",
        "/system/fonts/NotoSansSC-Regular.ttf",
        "/system/fonts/NotoSansSC-Regular.otf",
        "/system/fonts/NotoSansHans-Regular.otf",
        "/system/fonts/MiSans-Regular.ttf",
        "/system/fonts/HarmonyOS_Sans_SC_Regular.ttf",
        "/system/fonts/OPPO-Sans-Regular.ttf",
        "/system/fonts/DroidSansFallback.ttf",
        "/system/fonts/NotoSerifCJK-Regular.ttc",
    };
    for (auto path : kSystemCjkFonts) appendIfExists(paths.cjkFonts, path);
    paths.iconFont = modFontsDir / "lucide.ttf";
    return paths;
}

bool requestDeferredWindowClose() { return false; }

} // namespace playback::ui
