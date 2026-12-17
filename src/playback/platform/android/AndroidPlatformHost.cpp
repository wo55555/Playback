#include "playback/platform/android/AndroidPlatformHost.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/platform/android/AndroidJniBridge.h"
#include "playback/platform/android/renderer/AndroidFilePickerOverlay.h"
#include "playback/profiles/TargetProfile.h"

#include <pl/Logger.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

#if defined(__ANDROID__) || defined(__unix__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace playback::platform::android {

namespace {

#if defined(__ANDROID__) || defined(__unix__)
[[nodiscard]] int queryPageProtection(uintptr_t targetAddress) noexcept {
    std::ifstream maps("/proc/self/maps");
    if (!maps.is_open()) {
        return PROT_READ;
    }

    std::string line;
    while (std::getline(maps, line)) {
        auto const dashPos = line.find('-');
        if (dashPos == std::string::npos) continue;
        auto const spacePos = line.find(' ', dashPos + 1);
        if (spacePos == std::string::npos || spacePos + 4 > line.size()) continue;

        uintptr_t startAddr  = 0;
        uintptr_t endAddr    = 0;
        auto const [p1, ec1] = std::from_chars(line.data(), line.data() + dashPos, startAddr, 16);
        auto const [p2, ec2] = std::from_chars(line.data() + dashPos + 1, line.data() + spacePos, endAddr, 16);
        if (ec1 != std::errc{} || p1 != line.data() + dashPos || ec2 != std::errc{} || p2 != line.data() + spacePos) {
            continue;
        }
        if (targetAddress < startAddr || targetAddress >= endAddr) {
            continue;
        }

        std::string_view const perms(line.data() + spacePos + 1, 4);
        int                    prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        return prot;
    }

    return PROT_READ;
}

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1U << 0)
#endif

bool renameNoReplaceImpl(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
#ifdef SYS_renameat2
    if (::syscall(SYS_renameat2, AT_FDCWD, src.c_str(), AT_FDCWD, dst.c_str(), RENAME_NOREPLACE) == 0) {
        ec.clear();
        return true;
    }
    int const err = errno;
    if (err == EEXIST) {
        ec = std::make_error_code(std::errc::file_exists);
    } else if (err == ENOSYS || err == EINVAL || err == EOPNOTSUPP) {
        ec = std::make_error_code(std::errc::function_not_supported);
    } else {
        ec = std::error_code(err, std::generic_category());
    }
    return false;
#else
    (void)src;
    (void)dst;
    ec = std::make_error_code(std::errc::function_not_supported);
    return false;
#endif
}

std::FILE* openExclusiveBinaryFileImpl(std::filesystem::path const& path, std::error_code& ec) noexcept {
    int const fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        ec = std::error_code(errno, std::generic_category());
        return nullptr;
    }
    std::FILE* const file = ::fdopen(fd, "w+b");
    if (!file) {
        int const err = errno;
        ::close(fd);
        ec = err != 0 ? std::error_code(err, std::generic_category()) : std::make_error_code(std::errc::io_error);
        return nullptr;
    }
    ec.clear();
    return file;
}

std::size_t gActiveAndroidHosts{0};

std::mutex& filesystemHookMutex() {
    static auto& hookMutex = *new std::mutex();
    return hookMutex;
}

void registerFilesystemHooks() noexcept {
    std::lock_guard lock(filesystemHookMutex());
    ++gActiveAndroidHosts;
    ports::setRenameNoReplaceHook(&renameNoReplaceImpl);
    ports::setOpenExclusiveFileHook(&openExclusiveBinaryFileImpl);
}

void unregisterFilesystemHooks() noexcept {
    std::lock_guard lock(filesystemHookMutex());
    if (--gActiveAndroidHosts != 0) return;
    ports::setRenameNoReplaceHook(nullptr);
    ports::setOpenExclusiveFileHook(nullptr);
}
#endif

} // namespace

AndroidPlatformHost::AndroidPlatformHost(std::filesystem::path modDir, pl::log::Logger* logger)
: mModDir(std::move(modDir)),
  mDataDir(mModDir / "data"),
  mConfigDir(mModDir / "config"),
  mLogger(logger),
  mJniBridge(std::make_unique<AndroidJniBridge>()),
  mFilePicker(std::make_unique<AndroidFilePickerOverlay>()) {
    ensureDirectories();
    if (!loadConfig()) {
        (void)saveConfig();
    }
#if defined(__ANDROID__) || defined(__unix__)
    registerFilesystemHooks();
#endif
}

AndroidPlatformHost::~AndroidPlatformHost() {
#if defined(__ANDROID__) || defined(__unix__)
    unregisterFilesystemHooks();
#endif
}

void AndroidPlatformHost::setJavaVm(void* javaVm) noexcept { mJniBridge->setJavaVm(javaVm); }

void AndroidPlatformHost::ensureDirectories() const { configuration::ensureWorkspaceDirectories(mDataDir, mConfigDir); }

bool AndroidPlatformHost::loadConfig() {
    std::lock_guard lock(mConfigFileMutex);
    auto            loaded = configSnapshot();
    if (!configuration::loadConfigFile(mConfigDir / "config.json", loaded)) return false;
    withConfigLock([&loaded](configuration::Config& config) { config = std::move(loaded); });
    return true;
}

bool AndroidPlatformHost::saveConfig() const {
    auto const      snapshot = configSnapshot();
    std::lock_guard lock(mConfigFileMutex);
    return configuration::saveConfigFile(mConfigDir / "config.json", snapshot);
}

std::filesystem::path AndroidPlatformHost::modDir() const { return mModDir; }

std::filesystem::path AndroidPlatformHost::dataDir() const { return mDataDir; }

std::filesystem::path AndroidPlatformHost::configDir() const { return mConfigDir; }

std::filesystem::path AndroidPlatformHost::exportRootDir() const { return mDataDir / "exports"; }

configuration::Config& AndroidPlatformHost::config() { return mConfig; }

void AndroidPlatformHost::log(ports::LogLevel level, std::string_view message) const {
    if (mLogger != nullptr) {
        switch (level) {
        case ports::LogLevel::Trace:
        case ports::LogLevel::Debug:
            mLogger->debug("{}", message);
            return;
        case ports::LogLevel::Info:
            mLogger->info("{}", message);
            return;
        case ports::LogLevel::Warn:
            mLogger->warn("{}", message);
            return;
        case ports::LogLevel::Error:
        case ports::LogLevel::Fatal:
            mLogger->error("{}", message);
            return;
        }
    }

#if defined(__ANDROID__)
    int priority = ANDROID_LOG_INFO;
    switch (level) {
    case ports::LogLevel::Trace:
    case ports::LogLevel::Debug:
        priority = ANDROID_LOG_DEBUG;
        break;
    case ports::LogLevel::Info:
        priority = ANDROID_LOG_INFO;
        break;
    case ports::LogLevel::Warn:
        priority = ANDROID_LOG_WARN;
        break;
    case ports::LogLevel::Error:
        priority = ANDROID_LOG_ERROR;
        break;
    case ports::LogLevel::Fatal:
        priority = ANDROID_LOG_FATAL;
        break;
    }
    int const len = message.size() > static_cast<size_t>(std::numeric_limits<int>::max())
                      ? std::numeric_limits<int>::max()
                      : static_cast<int>(message.size());
    __android_log_print(priority, "Playback", "%.*s", len, message.data() ? message.data() : "");
#endif
}

void AndroidPlatformHost::setGameAudioCaptureSupported(bool supported) noexcept {
    mGameAudioCaptureSupported.store(supported, std::memory_order_release);
}

ports::PlatformTraits AndroidPlatformHost::traits() const noexcept {
    return ports::PlatformTraits{
        .defaultInputMode           = ports::InputMode::Touch,
        .hasDesktopWindow           = false,
        .supportsExternalProcess    = false,
        .caseSensitiveFs            = true,
        .supportsFilePicker         = true,
        .supportsRevealPath         = true,
        .supportsVideoEncoding      = exporting::FfmpegVideoWriter::isAvailable(),
        .supportsGameAudioCapture   = audio::exportcap::isAvailable(),
        .supportsExternalAudio      = true,
        .usesOverlayViewport        = true,
        .exportsAtNativeSurfaceSize = false,
        .supportsCameraRoll         = false,
        .supportsHideParticles      = false,
    };
}

bool AndroidPlatformHost::patchVtableSlot(void** slot, void* newFn, void** oldFnOut) {
#if defined(__ANDROID__) || defined(__unix__)
    if (!slot || !newFn) return false;
    auto const addr = reinterpret_cast<uintptr_t>(slot);
    if (addr % alignof(void*) != 0) return false;

    long const rawPageSize = ::sysconf(_SC_PAGESIZE);
    if (rawPageSize <= 0) return false;

    auto const pageSize  = static_cast<uintptr_t>(rawPageSize);
    auto const pageStart = addr & ~(pageSize - 1);
    auto const pageEnd   = (addr + sizeof(void*) + pageSize - 1) & ~(pageSize - 1);
    auto const length    = static_cast<size_t>(pageEnd - pageStart);

    static std::mutex mutex;
    std::lock_guard   lock(mutex);
    int const         previousProt = queryPageProtection(addr);
    if (::mprotect(reinterpret_cast<void*>(pageStart), length, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }

    void* previous = __atomic_exchange_n(slot, newFn, __ATOMIC_ACQ_REL);
    if (oldFnOut) {
        *oldFnOut = previous;
    }

    if (previousProt != (PROT_READ | PROT_WRITE)) {
        (void)::mprotect(reinterpret_cast<void*>(pageStart), length, previousProt);
    }
    return true;
#else
    (void)slot;
    (void)newFn;
    (void)oldFnOut;
    return false;
#endif
}

void AndroidPlatformHost::drawPlatformOverlays(int surfaceW, int surfaceH, float dpiScale) {
    mFilePicker->draw(surfaceW, surfaceH, dpiScale);
}

bool AndroidPlatformHost::isFilePickerOpen() const noexcept { return mFilePicker && mFilePicker->isOpen(); }

void AndroidPlatformHost::cancelActiveFilePick() { mFilePicker->cancelActive(); }

void AndroidPlatformHost::requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) {
    auto roots = mJniBridge->queryStorageRoots(modDir(), dataDir(), exportRootDir());
    mFilePicker->openPicker(std::move(request), std::move(roots), std::move(callback));
}

bool AndroidPlatformHost::revealPath(std::filesystem::path const& path) {
    auto const result = mJniBridge->revealPath(path);
    if (result.outcome == RevealOutcome::OpenedSystemIntent) return true;
    if (result.outcome == RevealOutcome::CopiedPathFallback) {
        auto roots = mJniBridge->queryStorageRoots(modDir(), dataDir(), exportRootDir());
        mFilePicker->openRevealBrowser(path, std::move(roots), "Path copied to clipboard: " + result.detail);
        return true;
    }
    log(ports::LogLevel::Warn, "Failed to reveal path: " + result.detail);
    return false;
}

ports::UiFontPaths AndroidPlatformHost::uiFontPaths() const {
    ports::UiFontPaths paths;

    auto const appendIfExists = [](std::vector<std::filesystem::path>& dest, std::filesystem::path candidate) {
        std::error_code ec;
        if (!candidate.empty() && std::filesystem::exists(candidate, ec) && !ec) {
            dest.push_back(std::move(candidate));
        }
    };

    constexpr std::array<char const*, 3> kSystemPrimarySansFonts{
        "/system/fonts/RobotoStatic-Regular.ttf",
        "/system/fonts/Roboto-Regular.ttf",
        "/system/fonts/DroidSans.ttf",
    };

    for (char const* rawPath : kSystemPrimarySansFonts) {
        appendIfExists(paths.primarySansFonts, std::filesystem::path(rawPath));
    }

    auto const baseModDir  = modDir();
    auto const modFontsDir = baseModDir / "fonts";
    if (!baseModDir.empty()) {
        appendIfExists(paths.cjkFonts, modFontsDir / "ui_cjk.ttf");
        appendIfExists(paths.cjkFonts, modFontsDir / "ui_cjk.otf");
    }

    constexpr std::array<char const*, 10> kSystemCjkFonts{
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

    for (char const* rawPath : kSystemCjkFonts) {
        appendIfExists(paths.cjkFonts, std::filesystem::path(rawPath));
    }

    paths.iconFont = modFontsDir / "lucide.ttf";
    return paths;
}

bool AndroidPlatformHost::requestDeferredWindowClose(void* nativeWindow) {
    (void)nativeWindow;
    return false;
}

void AndroidPlatformHost::setRuntimeVersionInfo(std::string gameVersion, int protocolVersion) {
    std::lock_guard lock(mVersionMutex);
    mRuntimeGameVersion     = std::move(gameVersion);
    mRuntimeProtocolVersion = protocolVersion;
}

std::string AndroidPlatformHost::currentGameVersion() const {
    std::lock_guard lock(mVersionMutex);
    if (!mRuntimeGameVersion.empty()) {
        return mRuntimeGameVersion;
    }
    return std::string(profiles::activeTargetProfile().mcVersion);
}

int AndroidPlatformHost::currentProtocolVersion() const {
    std::lock_guard lock(mVersionMutex);
    if (mRuntimeProtocolVersion > 0) {
        return mRuntimeProtocolVersion;
    }
    auto const&            profile = profiles::activeTargetProfile();
    std::string_view const gameVersion =
        mRuntimeGameVersion.empty() ? profile.mcVersion : std::string_view(mRuntimeGameVersion);
    return profiles::resolveNetworkProtocolVersionForGameVersion(gameVersion, profile.networkProtocolVersion);
}

void AndroidPlatformHost::setLifecycleCallbacks(std::function<void()> onPause, std::function<void()> onResume) {
    std::lock_guard lock(mLifecycleMutex);
    mOnPauseCallback  = std::move(onPause);
    mOnResumeCallback = std::move(onResume);
    mActivityPaused   = false;
}

void AndroidPlatformHost::onActivityPause() {
    std::function<void()> callback;
    {
        std::lock_guard lock(mLifecycleMutex);
        if (mActivityPaused) return;
        mActivityPaused = true;
        callback        = mOnPauseCallback;
    }
    log(ports::LogLevel::Debug, "Android activity paused");
    (void)saveConfig();
    if (callback) callback();
}

void AndroidPlatformHost::onActivityResume() {
    std::function<void()> callback;
    {
        std::lock_guard lock(mLifecycleMutex);
        if (!mActivityPaused) return;
        mActivityPaused = false;
        callback        = mOnResumeCallback;
    }
    log(ports::LogLevel::Debug, "Android activity resumed");
    if (callback) callback();
}

} // namespace playback::platform::android
