#include "playback/game/sym/GameSymbols.h"

#include "playback/ports/PlatformHost.h"
#include "playback/profiles/TargetProfile.h"

#if defined(_WIN32)
#include <Windows.h>
#elif defined(__ANDROID__) || defined(__linux__)
#include <dlfcn.h>
#endif

#include <string>

namespace playback::game::sym {

namespace {

#if defined(_WIN32)
std::wstring utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    int const len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len) <= 0) {
        return {};
    }
    return wide;
}
#endif

VerifiedGameImage resolveVerifiedGameImage() noexcept {
#if defined(_WIN32)
    auto const& profile = profiles::activeTargetProfile();
    auto const  base    = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return {};

    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return {};
    auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return {};

    auto const& fp = profile.fingerprint;
    if (fp.peTimeDateStamp != 0 || fp.peSizeOfCode != 0 || fp.peMinSizeOfImage != 0) {
        bool const match = (fp.peTimeDateStamp == 0 || nt->FileHeader.TimeDateStamp == fp.peTimeDateStamp)
                        && (fp.peSizeOfCode == 0 || nt->OptionalHeader.SizeOfCode == fp.peSizeOfCode)
                        && (fp.peMinSizeOfImage == 0 || nt->OptionalHeader.SizeOfImage >= fp.peMinSizeOfImage);
        if (!match) {
            auto const expected = fp.expectedBuildLabel.empty() ? profile.targetId : fp.expectedBuildLabel;
            ports::logError(
                "This Playback build requires {} (stamp={:#x}, code={:#x}, size={:#x})",
                expected,
                nt->FileHeader.TimeDateStamp,
                nt->OptionalHeader.SizeOfCode,
                nt->OptionalHeader.SizeOfImage
            );
            return {};
        }
    }
    return {base, static_cast<size_t>(nt->OptionalHeader.SizeOfImage)};
#else
    return {};
#endif
}

} // namespace

VerifiedGameImage verifiedGameImage() noexcept {
    static VerifiedGameImage const image = resolveVerifiedGameImage();
    return image;
}

uintptr_t verifiedGameImageBase() noexcept { return verifiedGameImage().base; }

uintptr_t resolveAddress(std::string_view key) noexcept {
    auto const* binding = profiles::activeTargetProfile().findSymbol(key);
    if (!binding) return 0;

    if (binding->module == profiles::ModuleId::Game) {
        auto const image = verifiedGameImage();
        if (!image.base || binding->rva == 0 || binding->rva >= image.size) return 0;
        return image.base + binding->rva;
    }

#if defined(_WIN32)
    if (!binding->exportName.empty()) {
        HMODULE mod = nullptr;
        switch (binding->module) {
        case profiles::ModuleId::Game:
            mod = GetModuleHandleW(nullptr);
            break;
        case profiles::ModuleId::Loader:
            mod = GetModuleHandleW(L"LeviLamina.dll");
            break;
        case profiles::ModuleId::Fmod: {
            auto const wideFmod = utf8ToWide(profiles::activeTargetProfile().fmodLibraryName);
            mod                 = GetModuleHandleW(wideFmod.empty() ? L"fmod.dll" : wideFmod.c_str());
            break;
        }
        }
        if (mod) {
            std::string name(binding->exportName);
            return reinterpret_cast<uintptr_t>(GetProcAddress(mod, name.c_str()));
        }
    }
#elif defined(__ANDROID__) || defined(__linux__)
    if (!binding->exportName.empty()) {
        std::string libName;
        switch (binding->module) {
        case profiles::ModuleId::Game:
            break;
        case profiles::ModuleId::Loader:
            libName = "libLeviLamina.so";
            break;
        case profiles::ModuleId::Fmod: {
            auto const fmodName = profiles::activeTargetProfile().fmodLibraryName;
            libName             = fmodName.empty() ? "libfmod.so" : std::string(fmodName);
            break;
        }
        }
        if (!libName.empty()) {
            void* handle = dlopen(libName.c_str(), RTLD_NOLOAD | RTLD_LAZY);
            if (handle) {
                std::string const name(binding->exportName);
                void* const       sym = dlsym(handle, name.c_str());
                dlclose(handle);
                return reinterpret_cast<uintptr_t>(sym);
            }
        }
    }
#endif
    return 0;
}

} // namespace playback::game::sym

namespace playback::game::sig {

std::string_view signaturePattern(std::string_view key) noexcept {
    auto const* binding = profiles::activeTargetProfile().findSignature(key);
    return binding ? binding->pattern : std::string_view{};
}

} // namespace playback::game::sig
