#include "playback/platform/windows/game/sym/GameSymbols.h"

#include "playback/utils/Log.h"
#include "playback/profiles/TargetProfile.h"

#if defined(_WIN32)
#include <Windows.h>
#elif defined(__ANDROID__) || defined(__linux__)
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>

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
#elif defined(__ANDROID__) || defined(__linux__)
[[nodiscard]] bool isMinecraftGameSharedObject(char const* dlpiName) noexcept {
    if (!dlpiName) return false;
    std::string_view const name(dlpiName);
    return name == "libminecraftpe.so" || name.ends_with("/libminecraftpe.so");
}

[[nodiscard]] bool equalsIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        auto const ca = static_cast<unsigned char>(a[i]);
        auto const cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return true;
}

[[nodiscard]] std::string extractGnuBuildIdHex(uintptr_t base, ElfW(Phdr) const& phdr) {
#ifndef NT_GNU_BUILD_ID
    constexpr uint32_t kNtGnuBuildId = 3;
#else
    constexpr uint32_t kNtGnuBuildId = NT_GNU_BUILD_ID;
#endif
    static constexpr char kHexDigits[] = "0123456789abcdef";

    auto const*  noteBytes = reinterpret_cast<uint8_t const*>(base + static_cast<uintptr_t>(phdr.p_vaddr));
    size_t const noteSize  = static_cast<size_t>(phdr.p_memsz);
    size_t       offset    = 0;

    while (offset + sizeof(ElfW(Nhdr)) <= noteSize) {
        ElfW(Nhdr) nhdr{};
        std::memcpy(&nhdr, noteBytes + offset, sizeof(nhdr));
        offset += sizeof(ElfW(Nhdr));

        size_t const nameSize    = static_cast<size_t>(nhdr.n_namesz);
        size_t const descSize    = static_cast<size_t>(nhdr.n_descsz);
        size_t const nameAligned = (nameSize + 3u) & ~size_t{3};
        size_t const descAligned = (descSize + 3u) & ~size_t{3};

        if (nameSize > noteSize - offset) break;
        uint8_t const* const namePtr = noteBytes + offset;
        if (nameAligned > noteSize - offset) break;
        offset += nameAligned;

        if (descSize > noteSize - offset) break;
        uint8_t const* const descPtr  = noteBytes + offset;
        offset                       += std::min(descAligned, noteSize - offset);

        if (nhdr.n_type == kNtGnuBuildId && nameSize == 4 && std::memcmp(namePtr, "GNU\0", 4) == 0 && descSize > 0) {
            std::string hex;
            hex.reserve(descSize * 2u);
            for (size_t i = 0; i < descSize; ++i) {
                uint8_t const byte = descPtr[i];
                hex.push_back(kHexDigits[byte >> 4]);
                hex.push_back(kHexDigits[byte & 0x0Fu]);
            }
            return hex;
        }
    }
    return {};
}

struct AndroidGameImageProbe {
    uintptr_t   base{0};
    size_t      size{0};
    std::string buildIdHex{};
    bool        needBuildId{false};
    bool        found{false};
};

int iterateGamePhdr(struct dl_phdr_info* info, size_t, void* data) {
    if (!info || !data || !isMinecraftGameSharedObject(info->dlpi_name)) return 0;
    if (!info->dlpi_phdr || info->dlpi_phnum == 0) return 0;

    auto*       probe     = static_cast<AndroidGameImageProbe*>(data);
    uintptr_t   base      = static_cast<uintptr_t>(info->dlpi_addr);
    size_t      imageSize = 0;
    std::string buildIdHex;

    for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
        auto const& phdr = info->dlpi_phdr[i];
        if (phdr.p_type == PT_LOAD) {
            size_t const segEnd = static_cast<size_t>(phdr.p_vaddr + phdr.p_memsz);
            if (segEnd > imageSize) imageSize = segEnd;
        } else if (probe->needBuildId && phdr.p_type == PT_NOTE && buildIdHex.empty() && phdr.p_memsz > 0) {
            buildIdHex = extractGnuBuildIdHex(base, phdr);
        }
    }

    if (base != 0 && imageSize != 0) {
        probe->base       = base;
        probe->size       = imageSize;
        probe->buildIdHex = std::move(buildIdHex);
        probe->found      = true;
        return 1;
    }
    return 0;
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
            playback::log::error(
                playback::game::activeContext(),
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
#elif defined(__ANDROID__) || defined(__linux__)
    auto const&           profile = profiles::activeTargetProfile();
    auto const&           fp      = profile.fingerprint;
    AndroidGameImageProbe probe{};
    probe.needBuildId = !fp.elfBuildIdHex.empty();
    dl_iterate_phdr(&iterateGamePhdr, &probe);
    if (!probe.found) return {};

    if (!fp.elfBuildIdHex.empty() && !equalsIgnoreCase(probe.buildIdHex, fp.elfBuildIdHex)) {
        auto const expected = fp.expectedBuildLabel.empty() ? profile.targetId : fp.expectedBuildLabel;
        playback::log::error(
            playback::game::activeContext(),
            "This Playback build requires {} (expected build-id={}, actual build-id={})",
            expected,
            fp.elfBuildIdHex,
            probe.buildIdHex.empty() ? std::string_view{"<missing>"} : std::string_view{probe.buildIdHex}
        );
        return {};
    }
    return {probe.base, probe.size};
#else
    return {};
#endif
}

} // namespace

VerifiedGameImage verifiedGameImage() noexcept {
    static std::atomic<uintptr_t> cachedBase{0};
    static std::atomic<size_t>    cachedSize{0};

    if (auto const base = cachedBase.load(std::memory_order_acquire); base != 0) {
        return {base, cachedSize.load(std::memory_order_relaxed)};
    }

    static std::mutex mutex;
    std::lock_guard   lock(mutex);
    if (auto const base = cachedBase.load(std::memory_order_relaxed); base != 0) {
        return {base, cachedSize.load(std::memory_order_relaxed)};
    }

    auto const resolved = resolveVerifiedGameImage();
    if (resolved.base != 0 && resolved.size != 0) {
        cachedSize.store(resolved.size, std::memory_order_relaxed);
        cachedBase.store(resolved.base, std::memory_order_release);
    }
    return resolved;
}

uintptr_t verifiedGameImageBase() noexcept { return verifiedGameImage().base; }

uintptr_t resolveAddress(std::string_view key) noexcept {
    auto const* binding = profiles::activeTargetProfile().findSymbol(key);
    if (!binding) return 0;

    if (binding->module == profiles::ModuleId::Game) {
        auto const image = verifiedGameImage();
        if (!image.base) return 0;
        if (binding->rva != 0) {
            if (binding->rva >= image.size) return 0;
            return image.base + binding->rva;
        }
        if (binding->exportName.empty()) return 0;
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
            libName = "libminecraftpe.so";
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
