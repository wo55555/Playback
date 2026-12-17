#pragma once

#include "playback/configuration/Config.h"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::ports {

enum class LogLevel { Trace, Debug, Info, Warn, Error, Fatal };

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

// Narrow platform host port keeping core/state/ui free of LeviLamina/MC/Win32 headers.
class IPlatformHost {
public:
    virtual ~IPlatformHost() = default;

    [[nodiscard]] virtual std::filesystem::path modDir() const    = 0;
    [[nodiscard]] virtual std::filesystem::path dataDir() const   = 0;
    [[nodiscard]] virtual std::filesystem::path configDir() const = 0;

    [[nodiscard]] virtual configuration::Config& config() = 0;

    // Keep references to the shared config inside the callback. Use a snapshot for I/O.
    template <class Fn>
    decltype(auto) withConfigLock(Fn&& fn) {
        std::scoped_lock lock(mConfigMutex);
        return std::forward<Fn>(fn)(config());
    }

    template <class Fn>
    decltype(auto) withConfigLock(Fn&& fn) const {
        std::scoped_lock lock(mConfigMutex);
        return std::forward<Fn>(fn)(const_cast<IPlatformHost*>(this)->config());
    }

    [[nodiscard]] configuration::Config configSnapshot() const {
        std::scoped_lock lock(mConfigMutex);
        return const_cast<IPlatformHost*>(this)->config();
    }

    virtual void log(LogLevel level, std::string_view message) const = 0;

    [[nodiscard]] virtual PlatformTraits traits() const noexcept = 0;

    // Lock-free single-slot vtable replacement (no thread suspension).
    virtual bool patchVtableSlot(void** slot, void* newFn, void** oldFnOut) = 0;

    virtual void requestFilePick(FilePickRequest request, FilePickCallback callback) = 0;

    virtual bool revealPath(std::filesystem::path const& path) = 0;

    [[nodiscard]] virtual UiFontPaths uiFontPaths() const = 0;

    virtual bool requestDeferredWindowClose(void* nativeWindow) = 0;

    [[nodiscard]] virtual std::string currentGameVersion() const = 0;

    [[nodiscard]] virtual int currentProtocolVersion() const = 0;

    // Empty on PC, so the export page keeps its default relative output directory. Android returns the
    // workspace exports folder created with the data directory.
    [[nodiscard]] virtual std::filesystem::path exportRootDir() const = 0;

private:
    mutable std::mutex mConfigMutex;
};

void setPlatformHost(IPlatformHost* host) noexcept;

[[nodiscard]] IPlatformHost* tryPlatformHost() noexcept;

// Returns the active platform host, or a process-local fallback stub in standalone tests.
[[nodiscard]] IPlatformHost& platformHost();

using RenameNoReplaceFn =
    bool (*)(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;
using OpenExclusiveFileFn = std::FILE* (*)(std::filesystem::path const& path, std::error_code& ec) noexcept;

void setRenameNoReplaceHook(RenameNoReplaceFn fn) noexcept;
void setOpenExclusiveFileHook(OpenExclusiveFileFn fn) noexcept;

[[nodiscard]] bool
renameNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;

// Fallbacks claim the destination exclusively, but partial output may be visible if copying fails.
[[nodiscard]] bool
publishFileNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;

// Unlike publication, a move must remove the source or roll back the newly claimed destination.
[[nodiscard]] bool
moveFileNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;

[[nodiscard]] bool publishDirectoryNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept;

[[nodiscard]] std::FILE* openExclusiveBinaryFile(std::filesystem::path const& path, std::error_code& ec) noexcept;

inline void logMessage(LogLevel level, std::string_view message) { platformHost().log(level, message); }

template <typename... Args>
inline void logDebug(std::format_string<Args...> fmt, Args&&... args) {
    platformHost().log(LogLevel::Debug, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
inline void logInfo(std::format_string<Args...> fmt, Args&&... args) {
    platformHost().log(LogLevel::Info, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
inline void logWarn(std::format_string<Args...> fmt, Args&&... args) {
    platformHost().log(LogLevel::Warn, std::format(fmt, std::forward<Args>(args)...));
}

template <typename... Args>
inline void logError(std::format_string<Args...> fmt, Args&&... args) {
    platformHost().log(LogLevel::Error, std::format(fmt, std::forward<Args>(args)...));
}

} // namespace playback::ports
