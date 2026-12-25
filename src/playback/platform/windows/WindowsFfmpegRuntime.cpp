#include "playback/platform/windows/WindowsFfmpegRuntime.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

extern "C" {
#include <libavcodec/version.h>
#include <libavformat/version.h>
#include <libavutil/version.h>
#include <libswresample/version.h>
#include <libswscale/version.h>
}

#include "playback/utils/Log.h"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <string_view>

namespace playback::platform::windows {

namespace {

struct FfmpegDllSpec {
    std::wstring_view widePrefix;
    std::string_view  narrowPrefix;
    int               majorVersion;
};

[[nodiscard]] HMODULE
tryLoadFromCandidates(std::filesystem::path const& modDir, std::wstring const& dllName, DWORD& lastError) noexcept {
    std::array<std::filesystem::path, 3> const candidates = {
        modDir / dllName,
        modDir / L"tools" / dllName,
        std::filesystem::path{dllName},
    };
    for (auto const& candidate : candidates) {
        if (HMODULE const handle = ::LoadLibraryW(candidate.c_str()); handle != nullptr) {
            return handle;
        }
        lastError = ::GetLastError();
    }
    return nullptr;
}

} // namespace

void preloadBundledFfmpegDlls(std::filesystem::path const& modDir) noexcept {
    try {
        std::array<FfmpegDllSpec, 5> const specs = {
            {
             {L"avutil", "avutil", LIBAVUTIL_VERSION_MAJOR},
             {L"swresample", "swresample", LIBSWRESAMPLE_VERSION_MAJOR},
             {L"swscale", "swscale", LIBSWSCALE_VERSION_MAJOR},
             {L"avcodec", "avcodec", LIBAVCODEC_VERSION_MAJOR},
             {L"avformat", "avformat", LIBAVFORMAT_VERSION_MAJOR},
             }
        };

        std::array<std::wstring, 5> dllNames;
        for (size_t i = 0; i < specs.size(); ++i) {
            dllNames[i] = std::format(L"{}-{}.dll", specs[i].widePrefix, specs[i].majorVersion);
        }

        bool const allLoaded = std::ranges::all_of(dllNames, [](std::wstring const& name) noexcept {
            return ::GetModuleHandleW(name.c_str()) != nullptr;
        });
        if (allLoaded) {
            return;
        }

        for (size_t i = 0; i < specs.size(); ++i) {
            if (::GetModuleHandleW(dllNames[i].c_str()) != nullptr) {
                continue;
            }
            DWORD lastError = ERROR_SUCCESS;
            if (tryLoadFromCandidates(modDir, dllNames[i], lastError) == nullptr) {
                log::warn(
                    game::activeContext(),
                    "Failed to preload FFmpeg DLL {}-{}.dll (lastError={})",
                    specs[i].narrowPrefix,
                    specs[i].majorVersion,
                    static_cast<unsigned long>(lastError)
                );
            }
        }
    } catch (...) {
        // Keep noexcept contract; preload failure will be surfaced when delay-loaded symbols resolve.
    }
}

} // namespace playback::platform::windows

#else

namespace playback::platform::windows {

void preloadBundledFfmpegDlls(std::filesystem::path const&) noexcept {}

} // namespace playback::platform::windows

#endif
