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
#include <fcntl.h>
#include <io.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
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

HRESULT showOpenDialog(IFileOpenDialog& dialog, std::stop_token const& stop) {
    // Show pumps messages on the picker STA. Close the dialog there, never through a raw COM
    // pointer on the thread joining the worker. Only one dialog can run on this worker.
    struct Modal {
        IFileOpenDialog&       dialog;
        std::stop_token const& stop;
    } modal{dialog, stop};
    static thread_local Modal* current = nullptr;
    auto const                 timer   = SetTimer(nullptr, 0, 200, [](HWND, UINT, UINT_PTR, DWORD) {
        if (current && current->stop.stop_requested()) {
            auto* closing = std::exchange(current, nullptr);
            closing->dialog.Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
        }
    });
    if (!timer) return E_FAIL;
    current          = &modal;
    HRESULT const hr = stop.stop_requested() ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : dialog.Show(nullptr);
    current          = nullptr;
    KillTimer(nullptr, timer);
    return hr;
}

std::optional<std::filesystem::path> runOpenDialog(ports::FilePickRequest const& request, std::stop_token const& stop) {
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

        if (SUCCEEDED(showOpenDialog(*dialog, stop))) {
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

bool renameNoReplaceImpl(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept {
    if (MoveFileExW(src.c_str(), dst.c_str(), 0) != 0) {
        ec.clear();
        return true;
    }
    DWORD const err = GetLastError();
    if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
        ec = std::make_error_code(std::errc::file_exists);
    } else {
        ec = std::error_code(static_cast<int>(err), std::system_category());
    }
    return false;
}

std::FILE* openExclusiveBinaryFileImpl(std::filesystem::path const& path, std::error_code& ec) noexcept {
    HANDLE const handle = CreateFileW(
        path.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr
    );
    if (handle == INVALID_HANDLE_VALUE) {
        DWORD const err = GetLastError();
        if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
            ec = std::make_error_code(std::errc::file_exists);
        } else {
            ec = std::error_code(static_cast<int>(err), std::system_category());
        }
        return nullptr;
    }

    int const fd = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_RDWR | _O_BINARY);
    if (fd == -1) {
        int const crtErr = errno;
        CloseHandle(handle);
        ec = crtErr != 0 ? std::error_code(crtErr, std::generic_category()) : std::make_error_code(std::errc::io_error);
        return nullptr;
    }

    std::FILE* const file = _fdopen(fd, "w+b");
    if (!file) {
        int const crtErr = errno;
        _close(fd);
        ec = crtErr != 0 ? std::error_code(crtErr, std::generic_category()) : std::make_error_code(std::errc::io_error);
        return nullptr;
    }

    ec.clear();
    return file;
}

std::size_t gActiveWindowsHosts{0};

std::mutex& filesystemHookMutex() {
    static auto& hookMutex = *new std::mutex();
    return hookMutex;
}

bool isProcessShuttingDown() noexcept {
    HMODULE const ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll == nullptr) return false;
    using RtlDllShutdownInProgressFn = BOOLEAN(WINAPI*)();
    auto const fn = reinterpret_cast<RtlDllShutdownInProgressFn>(GetProcAddress(ntdll, "RtlDllShutdownInProgress"));
    return fn != nullptr && fn() != 0;
}

} // namespace

struct WindowsPlatformHost::PickerGuard {
    struct Job {
        ports::FilePickRequest  request;
        ports::FilePickCallback callback;
    };

    std::mutex              lifecycle;
    std::mutex              mutex;
    std::condition_variable cv;
    std::optional<Job>      pending;
    bool                    busy{false};
    bool                    acceptingRequests{true};
    std::atomic<bool>       abandoned{false};
    std::size_t             inFlightCallbacks{0};
    std::jthread            worker;

    bool accepting() {
        std::lock_guard lock(mutex);
        return acceptingRequests;
    }

    // Closing admission must not discard a result already obtained by the STA.
    void deliver(
        std::unique_lock<std::mutex>         lock,
        ports::FilePickCallback&             callback,
        std::optional<std::filesystem::path> picked
    ) {
        if (!callback || abandoned.load()) return;
        ++inFlightCallbacks;
        lock.unlock();
        try {
            callback(std::move(picked));
        } catch (...) {
            // A client exception must neither escape the worker nor strand the shutdown wait.
        }
        lock.lock();
        --inFlightCallbacks;
        cv.notify_all();
    }

    void run(std::stop_token const& stop) {
        for (;;) {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return pending || stop.stop_requested(); });
            if (!pending) return;
            // Even on stop, take the queued job and complete it with cancellation below.
            auto job = std::move(*pending);
            pending.reset();
            lock.unlock();

            std::optional<std::filesystem::path> picked;
            try {
                if (!stop.stop_requested()) picked = runOpenDialog(job.request, stop);
            } catch (...) {
                // Treat a failed dialog as cancellation.
            }

            lock.lock();
            // Release the slot before invoking the callback so it can queue another request.
            busy = false;
            deliver(std::move(lock), job.callback, std::move(picked));
        }
    }
};

WindowsPlatformHost::WindowsPlatformHost(Playback& owner) noexcept
: mOwner(owner),
  mPickerGuard(new PickerGuard(), [](PickerGuard* guard) noexcept {
      // Even the last shared_ptr must not implicitly join a worker under the loader lock.
      if (!isProcessShuttingDown()) delete guard;
  }) {
    registerFilesystemHooks();
}

void WindowsPlatformHost::registerFilesystemHooks() noexcept {
    std::lock_guard lock(filesystemHookMutex());
    if (!mRegisteredHooks) {
        ++gActiveWindowsHosts;
        mRegisteredHooks = true;
    }
    ports::setRenameNoReplaceHook(&renameNoReplaceImpl);
    ports::setOpenExclusiveFileHook(&openExclusiveBinaryFileImpl);
}

WindowsPlatformHost::~WindowsPlatformHost() {
    // Process termination may have killed a thread holding either mutex.
    if (isProcessShuttingDown()) return;
    {
        std::lock_guard lock(filesystemHookMutex());
        if (mRegisteredHooks && --gActiveWindowsHosts == 0) {
            ports::setRenameNoReplaceHook(nullptr);
            ports::setOpenExclusiveFileHook(nullptr);
        }
    }
    // The worker captures its guard, never the host.
    auto const& guard = mPickerGuard;
    if (!guard->worker.joinable()) return;
    guard->abandoned.store(true);
    guard->worker.request_stop();
    guard->worker.detach();
    guard->cv.notify_all();
}

void WindowsPlatformHost::startup() {
    registerFilesystemHooks();
    auto const      guard = mPickerGuard;
    std::lock_guard lifecycle(guard->lifecycle);
    std::lock_guard lock(guard->mutex);
    guard->acceptingRequests = true;
}

void WindowsPlatformHost::shutdown() {
    auto const      guard = mPickerGuard;
    std::lock_guard lifecycle(guard->lifecycle);
    {
        std::lock_guard lock(guard->mutex);
        guard->acceptingRequests = false;
        // The modal timer closes Show on its own STA; the worker drains any queued job.
        guard->worker.request_stop();
    }
    guard->cv.notify_all();
    if (guard->worker.joinable()) guard->worker.join();

    // Busy and failed-start completions can also be running on requesting threads.
    std::unique_lock lock(guard->mutex);
    guard->cv.wait(lock, [&] { return guard->inFlightCallbacks == 0; });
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
    bool const canPick   = desktop && mPickerGuard->accepting();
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
    auto const       guard = mPickerGuard;
    std::unique_lock lock(guard->mutex);
    if (!guard->acceptingRequests || guard->busy) {
        guard->deliver(std::move(lock), callback, std::nullopt);
        return;
    }

    // Start before claiming ownership, so a failed launch leaves the slot and callback intact.
    if (!guard->worker.joinable()) {
        try {
            guard->worker = std::jthread([guard](std::stop_token stop) { guard->run(stop); });
        } catch (...) {
            guard->deliver(std::move(lock), callback, std::nullopt);
            return;
        }
    }
    guard->pending.emplace(PickerGuard::Job{std::move(request), std::move(callback)});
    guard->busy = true;
    guard->cv.notify_one();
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
