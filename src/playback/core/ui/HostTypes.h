#pragma once
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>
namespace playback::core::ui {
enum class InputMode { MouseKeyboard, Touch, Gamepad };

enum class PrimaryPointer : uint8_t { Mouse, Touch };

struct InputCapabilities {
    PrimaryPointer primaryPointer{PrimaryPointer::Mouse};
    bool           hasKeyboard{true};
    bool           hasGamepad{false}; // reserved for future gamepad support

    [[nodiscard]] constexpr bool operator==(InputCapabilities const&) const noexcept = default;
};

struct PlatformTraits {
    InputMode defaultInputMode{InputMode::MouseKeyboard};
    bool      hasDesktopWindow{false};
    bool      supportsExternalProcess{false};
    bool      caseSensitiveFs{false};
    bool      supportsFilePicker{false};
    bool      supportsRevealPath{false};
    bool      supportsVideoEncoding{false};
    bool      supportsGameAudioCapture{false};
    bool      supportsExternalAudio{false};
    bool      usesOverlayViewport{false};
    // Capture is the EGL surface and cannot be resized to the export size, so 0x0 means that surface.
    bool exportsAtNativeSurfaceSize{false};
    bool supportsCameraRoll{false};
    bool supportsHideParticles{false};
};

struct FileFilter {
    std::string              label;
    std::vector<std::string> extensions;
};

enum class FilePickMode : uint8_t { OpenFile, OpenFolder };

struct FilePickRequest {
    FilePickMode            mode{FilePickMode::OpenFile};
    std::string             title;
    std::filesystem::path   initialDir;
    std::vector<FileFilter> filters;
};

using FilePickCallback = std::function<void(std::optional<std::filesystem::path>)>;

struct UiFontPaths {
    std::vector<std::filesystem::path> primarySansFonts;
    std::vector<std::filesystem::path> cjkFonts;
    std::filesystem::path              iconFont;
};


} // namespace playback::core::ui
