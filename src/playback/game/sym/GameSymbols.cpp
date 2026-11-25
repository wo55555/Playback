#include "playback/game/sym/GameSymbols.h"

#include "playback/ports/PlatformHost.h"
#include "playback/profiles/TargetProfile.h"

#if defined(_WIN32)
#include <Windows.h>
#endif

#include <string>

namespace playback::game::sym {

namespace {

uintptr_t computeVerifiedGameImageBase() noexcept {
    auto const& profile = profiles::activeTargetProfile();
#if defined(_WIN32)
    auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (base == 0) return 0;

    auto const& fp = profile.fingerprint;
    if (fp.peTimeDateStamp != 0 || fp.peSizeOfImage != 0) {
        auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        if ((fp.peTimeDateStamp != 0 && nt->FileHeader.TimeDateStamp != fp.peTimeDateStamp)
            || (fp.peSizeOfImage != 0 && nt->OptionalHeader.SizeOfImage != fp.peSizeOfImage)) {
            std::string msg = "This Playback build requires ";
            msg += fp.expectedBuildLabel.empty() ? std::string(profile.targetId) : std::string(fp.expectedBuildLabel);
            ports::platformHost().log(ports::LogLevel::Error, msg);
            return 0;
        }
    }
    return base;
#else
    (void)profile;
    return 0;
#endif
}

} // namespace

uintptr_t verifiedGameImageBase() noexcept {
    static uintptr_t const base = computeVerifiedGameImageBase();
    return base;
}

uintptr_t resolveAddress(std::string_view key) noexcept {
    auto const* binding = profiles::activeTargetProfile().findSymbol(key);
    if (!binding) return 0;

    if (binding->module == profiles::ModuleId::Game) {
        auto const base = verifiedGameImageBase();
        if (base == 0) return 0;
        if (binding->rva != 0) {
            return base + binding->rva;
        }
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
        case profiles::ModuleId::Fmod:
            mod = GetModuleHandleW(L"fmod.dll");
            break;
        }
        if (mod) {
            std::string name(binding->exportName);
            return reinterpret_cast<uintptr_t>(GetProcAddress(mod, name.c_str()));
        }
    }
#endif
    return 0;
}

} // namespace playback::game::sym
