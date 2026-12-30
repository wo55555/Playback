#include "playback/ui/HostUi.h"

#include "ll/api/mod/NativeMod.h"
#include "playback/audio/ExportAudioCapture.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/exporting/FfmpegVideoWriter.h"
#include "playback/exporting/OfflineRenderClockHooks.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include <Windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace playback::ui {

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

std::optional<std::filesystem::path> runOpenDialog(core::ui::FilePickRequest const& request) {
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
            if (request.mode == core::ui::FilePickMode::OpenFolder) {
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
        if (request.mode == core::ui::FilePickMode::OpenFile && !request.filters.empty()) {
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
                } else if (request.mode == core::ui::FilePickMode::OpenFile) {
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

std::atomic_flag pickerBusy{};

struct PickJob {
    core::ui::FilePickRequest  request;
    core::ui::FilePickCallback callback;
    HMODULE                    module{};
};

void deliver(core::ui::FilePickCallback& callback, std::optional<std::filesystem::path> result) noexcept {
    try {
        if (callback) callback(std::move(result));
    } catch (...) {
        // A client exception must not escape the picker thread.
    }
}

DWORD WINAPI pickOnSta(void* data) {
    auto const module = static_cast<PickJob*>(data)->module;
    {
        std::unique_ptr<PickJob>             job(static_cast<PickJob*>(data));
        std::optional<std::filesystem::path> result;
        try {
            result = runOpenDialog(job->request);
        } catch (...) {
            // Treat a failed dialog as cancellation.
        }
        // The callback may immediately request another file.
        pickerBusy.clear();
        deliver(job->callback, std::move(result));
    }
    FreeLibraryAndExitThread(module, 0);
}

} // namespace

core::ui::PlatformTraits traits() noexcept {
    bool const                              desktop = GetDesktopWindow() != nullptr;
    PROCESS_MITIGATION_CHILD_PROCESS_POLICY policy{};
    bool const                              canSpawn =
        GetProcessMitigationPolicy(GetCurrentProcess(), ProcessChildProcessPolicy, &policy, sizeof(policy))
        && !policy.NoChildProcessCreation;
    bool const canEncode = exporting::FfmpegVideoWriter::isAvailable() && exporting::isOfflineRenderClockAvailable();
    return core::ui::PlatformTraits{
        .defaultInputMode           = core::ui::InputMode::MouseKeyboard,
        .hasDesktopWindow           = desktop,
        .supportsExternalProcess    = canSpawn,
        .caseSensitiveFs            = false,
        .supportsFilePicker         = desktop,
        .supportsRevealPath         = desktop && GetShellWindow() != nullptr,
        .supportsVideoEncoding      = canEncode,
        .supportsGameAudioCapture   = audio::exportcap::isAvailable(),
        .supportsExternalAudio      = true,
        .usesOverlayViewport        = false,
        .exportsAtNativeSurfaceSize = false,
        .supportsCameraRoll         = playback::editor::graphics::isCameraRenderHooked(),
        .supportsHideParticles      = visuals::isReplayParticleHideHooked(),
    };
}

void requestFilePick(core::ui::FilePickRequest request, core::ui::FilePickCallback callback) {
    if (pickerBusy.test_and_set()) {
        deliver(callback, std::nullopt);
        return;
    }

    // Keep the DLL mapped through the callback without a static worker joining under loader lock.
    auto* job = new (std::nothrow) PickJob{std::move(request), std::move(callback)};
    if (job) {
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&pickerBusy),
                &job->module
            )) {
            if (auto thread = CreateThread(nullptr, 0, pickOnSta, job, 0, nullptr)) {
                CloseHandle(thread);
                return;
            }
            FreeLibrary(job->module);
        }
        callback = std::move(job->callback);
        delete job;
    }
    pickerBusy.clear();
    deliver(callback, std::nullopt);
}

bool revealPath(std::filesystem::path const& path) {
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

core::ui::UiFontPaths uiFontPaths() {
    core::ui::UiFontPaths paths;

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
    paths.iconFont = ll::mod::NativeMod::current()->getModDir() / "fonts" / "lucide.ttf";
    return paths;
}

bool requestDeferredWindowClose(void* window) {
    if (window != nullptr) {
        auto const target = static_cast<HWND>(window);
        DWORD      pid{};
        return IsWindow(target) && GetWindowThreadProcessId(target, &pid) && pid == GetCurrentProcessId()
            && PostMessageW(target, WM_CLOSE, 0, 0) != 0;
    }
    // The client tick may run on a different thread from the game window.
    HWND       matched{};
    auto const unique = EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            DWORD pid{};
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)
                || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
                return TRUE;
            auto& match = *reinterpret_cast<HWND*>(param);
            if (match) return FALSE; // Never guess between multiple application windows.
            match = hwnd;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&matched)
    );
    DWORD pid{};
    return unique && matched && GetWindowThreadProcessId(matched, &pid) && pid == GetCurrentProcessId()
        && PostMessageW(matched, WM_CLOSE, 0, 0) != 0;
}

bool requestDeferredWindowClose() { return requestDeferredWindowClose(nullptr); }

} // namespace playback::ui
