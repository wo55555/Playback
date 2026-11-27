#include "playback/game/sym/GameSymbols.h"

#include "playback/ports/PlatformHost.h"
#include "playback/profiles/TargetProfile.h"

#if defined(_WIN32)
#include <Windows.h>
#endif

#include <string>

namespace playback::game::sym {

namespace {

struct VerifiedGameImage {
    uintptr_t base{0};
    uint32_t  sizeOfImage{0};
};

VerifiedGameImage resolveVerifiedGameImage() noexcept {
#if defined(_WIN32)
    auto const& profile = profiles::activeTargetProfile();
    auto const  base    = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return {};

    auto const* dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return {};
    auto const* nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) return {};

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
    return {base, static_cast<uint32_t>(nt->OptionalHeader.SizeOfImage)};
#else
    return {};
#endif
}

VerifiedGameImage const& verifiedGameImage() noexcept {
    static VerifiedGameImage const image = resolveVerifiedGameImage();
    return image;
}

} // namespace

uintptr_t verifiedGameImageBase() noexcept { return verifiedGameImage().base; }

uintptr_t resolveAddress(std::string_view key) noexcept {
    auto const* binding = profiles::activeTargetProfile().findSymbol(key);
    if (!binding) return 0;

    if (binding->module == profiles::ModuleId::Game) {
        auto const image = verifiedGameImage();
        if (!image.base || binding->rva == 0 || binding->rva >= image.sizeOfImage) return 0;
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
