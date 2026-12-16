#include "playback/platform/windows/WindowsPlatformHost.h"

#include "playback/audio/ExportAudioCapture.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/platform/windows/Playback.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/ports/AudioFileDecoder.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include "ll/api/Versions.h"

#include <Windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace playback::platform::windows {

namespace {

std::wstring utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    int const len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    return wide;
}

std::wstring formatFilterPattern(std::vector<std::string> const& extensions) {
    std::wstring pattern;
    for (auto const& raw : extensions) {
        std::string_view sv = raw;
        while (!sv.empty() && (sv.front() == '*' || sv.front() == '.')) {
            sv.remove_prefix(1);
        }
        if (!pattern.empty()) pattern.push_back(L';');
        if (sv.empty()) {
            pattern += L"*.*";
        } else {
            pattern += L"*.";
            pattern += utf8ToWide(sv);
        }
    }
    return pattern.empty() ? L"*.*" : pattern;
}

bool shellOpen(wchar_t const* parameters, std::wstring const& directory) {
    auto const result = reinterpret_cast<intptr_t>(
        ShellExecuteW(nullptr, L"open", L"explorer.exe", parameters, directory.c_str(), SW_SHOWNORMAL)
    );
    return result > 32;
}

bool openFolderWithShell(std::filesystem::path const& folder) {
    auto const result =
        reinterpret_cast<intptr_t>(ShellExecuteW(nullptr, L"open", folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    return result > 32;
}

bool selectFileInExplorerStaOnce(std::filesystem::path const& file, HRESULT& hrInitOut) {
    hrInitOut = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(hrInitOut)) return false;

    bool ok = false;
    if (auto* pidl = ILCreateFromPathW(file.c_str())) {
        ok = SUCCEEDED(SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0));
        ILFree(pidl);
    }
    CoUninitialize();
    return ok;
}

bool selectFileInExplorer(std::filesystem::path const& file) {
    HRESULT hrInit = E_FAIL;
    if (selectFileInExplorerStaOnce(file, hrInit)) return true;
    if (hrInit == RPC_E_CHANGED_MODE) {
        bool ok = false;
        std::thread([&] {
            HRESULT threadHr = E_FAIL;
            ok               = selectFileInExplorerStaOnce(file, threadHr);
        }).join();
        return ok;
    }
    return false;
}

std::optional<std::filesystem::path> runOpenDialog(ports::FilePickRequest const& request) {
    HRESULT const init     = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool const    ownsInit = SUCCEEDED(init);
    // RPC_E_CHANGED_MODE means COM is already up on this thread in another mode, which is fine for a dialog.
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return std::nullopt;

    std::optional<std::filesystem::path> picked;
    IFileOpenDialog*                     dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        DWORD options = 0;
        if (SUCCEEDED(dialog->GetOptions(&options))) {
            options |= FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
            if (request.mode == ports::FilePickMode::OpenFolder) {
                options |= FOS_PICKFOLDERS;
            } else {
                options |= FOS_FILEMUSTEXIST;
            }
            dialog->SetOptions(options);
        }

        if (!request.title.empty()) {
            auto const titleWide = utf8ToWide(request.title);
            if (!titleWide.empty()) {
                dialog->SetTitle(titleWide.c_str());
            }
        }

        std::vector<std::pair<std::wstring, std::wstring>> filterStorage;
        std::vector<COMDLG_FILTERSPEC>                     filterSpecs;
        if (request.mode == ports::FilePickMode::OpenFile && !request.filters.empty()) {
            filterStorage.reserve(request.filters.size());
            filterSpecs.reserve(request.filters.size());
            for (auto const& filter : request.filters) {
                std::wstring spec  = formatFilterPattern(filter.extensions);
                std::wstring label = filter.label.empty() ? spec : utf8ToWide(filter.label);
                filterStorage.emplace_back(std::move(label), std::move(spec));
                auto const& stored = filterStorage.back();
                filterSpecs.push_back(COMDLG_FILTERSPEC{stored.first.c_str(), stored.second.c_str()});
            }
            dialog->SetFileTypes(static_cast<UINT>(filterSpecs.size()), filterSpecs.data());
            dialog->SetFileTypeIndex(1);
        }

        if (!request.initialDir.empty()) {
            std::error_code       ec;
            auto const            start = std::filesystem::absolute(request.initialDir, ec);
            std::filesystem::path folder;
            if (!ec) {
                if (std::filesystem::is_directory(start, ec)) {
                    folder = start;
                } else if (request.mode == ports::FilePickMode::OpenFile) {
                    auto const parent = start.parent_path();
                    if (!parent.empty() && std::filesystem::is_directory(parent, ec)) {
                        folder = parent;
                    }
                }
            }
            if (!folder.empty()) {
                IShellItem* folderItem = nullptr;
                if (SUCCEEDED(
                        SHCreateItemFromParsingName(folder.wstring().c_str(), nullptr, IID_PPV_ARGS(&folderItem))
                    )) {
                    dialog->SetFolder(folderItem);
                    folderItem->Release();
                }
            }
        }

        if (SUCCEEDED(dialog->Show(nullptr))) {
            IShellItem* result = nullptr;
            if (SUCCEEDED(dialog->GetResult(&result))) {
                PWSTR name = nullptr;
                if (SUCCEEDED(result->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
                    picked = std::filesystem::path(name);
                    CoTaskMemFree(name);
                }
                result->Release();
            }
        }
        dialog->Release();
    }

    if (ownsInit) CoUninitialize();
    return picked;
}

} // namespace

WindowsPlatformHost::WindowsPlatformHost(Playback& owner) noexcept
: mOwner(owner),
  mPickerGuard(std::make_shared<PickerGuard>()) {}

WindowsPlatformHost::~WindowsPlatformHost() {
    if (mPickerGuard) {
        mPickerGuard->shutdown.store(true, std::memory_order_release);
    }
}

std::filesystem::path WindowsPlatformHost::modDir() const { return mOwner.getSelf().getModDir(); }

std::filesystem::path WindowsPlatformHost::dataDir() const { return mOwner.getSelf().getDataDir(); }

std::filesystem::path WindowsPlatformHost::configDir() const { return mOwner.getSelf().getConfigDir(); }

configuration::Config& WindowsPlatformHost::config() { return mOwner.getConfig(); }

void WindowsPlatformHost::log(ports::LogLevel level, std::string_view message) const {
    auto& logger = mOwner.getSelf().getLogger();
    switch (level) {
    case ports::LogLevel::Trace:
        logger.trace("{}", message);
        break;
    case ports::LogLevel::Debug:
        logger.debug("{}", message);
        break;
    case ports::LogLevel::Info:
        logger.info("{}", message);
        break;
    case ports::LogLevel::Warn:
        logger.warn("{}", message);
        break;
    case ports::LogLevel::Error:
        logger.error("{}", message);
        break;
    case ports::LogLevel::Fatal:
        logger.fatal("{}", message);
        break;
    }
}

ports::PlatformTraits WindowsPlatformHost::traits() const noexcept {
    bool const                              desktop = GetDesktopWindow() != nullptr;
    PROCESS_MITIGATION_CHILD_PROCESS_POLICY policy{};
    bool const                              canSpawn =
        GetProcessMitigationPolicy(GetCurrentProcess(), ProcessChildProcessPolicy, &policy, sizeof(policy))
        && !policy.NoChildProcessCreation;
    bool const canPick   = desktop && mPickerGuard && !mPickerGuard->shutdown.load(std::memory_order_acquire);
    bool const canEncode = exporting::FfmpegVideoWriter::isAvailable() && exporting::isOfflineRenderClockAvailable();
    return ports::PlatformTraits{
        .defaultInputMode           = ports::InputMode::MouseKeyboard,
        .hasDesktopWindow           = desktop,
        .supportsExternalProcess    = canSpawn,
        .caseSensitiveFs            = false,
        .supportsFilePicker         = canPick,
        .supportsRevealPath         = desktop && GetShellWindow() != nullptr,
        .supportsVideoEncoding      = canEncode,
        .supportsGameAudioCapture   = audio::exportcap::isAvailable(),
        .supportsExternalAudio      = ports::hasAudioFileDecoder(),
        .usesOverlayViewport        = false,
        .exportsAtNativeSurfaceSize = false,
        .supportsCameraRoll         = playback::editor::graphics::isCameraRenderHooked(),
        .supportsHideParticles      = visuals::isReplayParticleHideHooked(),
    };
}

bool WindowsPlatformHost::patchVtableSlot(void** slot, void* newFn, void** oldFnOut) {
    if (!slot || !newFn) return false;
    static std::mutex mutex;
    std::lock_guard   lock(mutex);
    DWORD             oldProtect = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtect)) {
        return false;
    }
    void* previous = std::atomic_ref<void*>(*slot).exchange(newFn, std::memory_order_acq_rel);
    if (oldFnOut) {
        *oldFnOut = previous;
    }
    DWORD ignoredProtect = 0;
    (void)VirtualProtect(slot, sizeof(void*), oldProtect, &ignoredProtect);
    return true;
}

void WindowsPlatformHost::requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) {
    if (!mPickerGuard || mPickerGuard->shutdown.load(std::memory_order_acquire)) {
        if (callback) callback(std::nullopt);
        return;
    }

    bool expected = false;
    if (!mPickerGuard->active.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        if (callback) callback(std::nullopt);
        return;
    }

    std::thread([guard = mPickerGuard, req = std::move(request), cb = std::move(callback)]() mutable {
        struct ActiveReset {
            std::shared_ptr<PickerGuard> guard;
            ~ActiveReset() {
                if (guard) guard->active.store(false, std::memory_order_release);
            }
        } activeReset{guard};

        auto picked = guard->shutdown.load(std::memory_order_acquire) ? std::nullopt : runOpenDialog(req);
        guard->active.store(false, std::memory_order_release);
        if (!guard->shutdown.load(std::memory_order_acquire) && cb) {
            cb(std::move(picked));
        }
    }).detach();
}

bool WindowsPlatformHost::revealPath(std::filesystem::path const& path) {
    std::error_code ec;
    auto            absolute = std::filesystem::absolute(path, ec);
    if (ec) return false;
    absolute = absolute.lexically_normal().make_preferred();

    if (std::filesystem::is_directory(absolute, ec)) {
        return openFolderWithShell(absolute);
    }
    auto const parent = absolute.parent_path();
    if (std::filesystem::exists(absolute, ec)) {
        if (selectFileInExplorer(absolute)) return true;
        if (shellOpen((L"/select,\"" + absolute.wstring() + L"\"").c_str(), parent.wstring())) return true;
    }
    // The file is gone or Explorer refused the selection; the folder is still the best place to land.
    return std::filesystem::exists(parent, ec) && openFolderWithShell(parent);
}

ports::UiFontPaths WindowsPlatformHost::uiFontPaths() const {
    ports::UiFontPaths paths;

    std::array<wchar_t, MAX_PATH> windowsDirectory{};
    auto const                    windowsDirectoryLength =
        GetWindowsDirectoryW(windowsDirectory.data(), static_cast<UINT>(windowsDirectory.size()));
    if (windowsDirectoryLength > 0 && windowsDirectoryLength < static_cast<UINT>(windowsDirectory.size())) {
        auto const fontsDir = std::filesystem::path(windowsDirectory.data()) / "Fonts";
        paths.cjkFonts      = {
            fontsDir / "msyh.ttc",
            fontsDir / "msyh.ttf",
            fontsDir / "segoeui.ttf",
        };
    }
    paths.iconFont = modDir() / "fonts" / "lucide.ttf";
    return paths;
}

bool WindowsPlatformHost::requestDeferredWindowClose(void* nativeWindow) {
    if (!nativeWindow) return false;
    auto* hwnd = static_cast<HWND>(nativeWindow);
    return IsWindow(hwnd) && PostMessageW(hwnd, WM_CLOSE, 0, 0) != 0;
}

std::filesystem::path WindowsPlatformHost::exportRootDir() const { return {}; }

std::string WindowsPlatformHost::currentGameVersion() const { return game::compat::currentGameVersionString(); }

int WindowsPlatformHost::currentProtocolVersion() const { return static_cast<int>(ll::getNetworkProtocolVersion()); }

} // namespace playback::platform::windows
