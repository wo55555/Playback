#include "playback/runtime/GameAddress.h"

#include "playback/Playback.h"

#include "ll/api/io/Logger.h"

#include <Windows.h>

#include <cstddef>
#include <iterator>

namespace playback::runtime {

namespace {

constexpr size_t FunctionCount = static_cast<size_t>(GameFunction::Count);

struct Entry {
    GameFunction function;
    uintptr_t    rva;
};

// Minecraft.Windows.exe 1.26.60.5. PeEditor and LeviLauncher only append trailing sections,
// leaving TimeDateStamp, SizeOfCode, and .text/.rdata/.data RVAs unchanged.
constexpr DWORD ImageTimeDateStamp = 0x6AD79EE4;
constexpr DWORD ImageCodeSize      = 0x0EEC5A00;
constexpr DWORD MinImageSize       = 0x1383B000;

constexpr Entry Entries[] = {
    {GameFunction::NetworkItemStackDescriptorGetItemStack, 0x1AECE70},
    {GameFunction::ContainerScreenIsStillValid,            0x50098C0},
    {GameFunction::BgfxContextShutdownBegin,               0xBC654A0},
    {GameFunction::GameRulesSetGameRule,                   0x70F1A0 },
};

constexpr bool entriesInOrder() {
    if (std::size(Entries) != FunctionCount) return false;
    for (size_t i = 0; i < FunctionCount; ++i) {
        if (static_cast<size_t>(Entries[i].function) != i) return false;
    }
    return true;
}
static_assert(entriesInOrder());

struct SupportedImage {
    uintptr_t base = 0;
    DWORD     size = 0;
};

SupportedImage supportedImage() {
    auto const base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    if (!base) return {};
    auto const dos = reinterpret_cast<IMAGE_DOS_HEADER const*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return {};
    auto const nt = reinterpret_cast<IMAGE_NT_HEADERS64 const*>(base + static_cast<uintptr_t>(dos->e_lfanew));
    if (nt->Signature != IMAGE_NT_SIGNATURE) return {};
    if (nt->FileHeader.TimeDateStamp == ImageTimeDateStamp && nt->OptionalHeader.SizeOfCode == ImageCodeSize
        && nt->OptionalHeader.SizeOfImage >= MinImageSize) {
        return {base, nt->OptionalHeader.SizeOfImage};
    }
    Playback::getInstance().getSelf().getLogger().error(
        "This Playback build needs Minecraft 1.26.60.5 (stamp={:#x}, code={:#x}, size={:#x})",
        nt->FileHeader.TimeDateStamp,
        nt->OptionalHeader.SizeOfCode,
        nt->OptionalHeader.SizeOfImage
    );
    return {};
}

} // namespace

uintptr_t gameAddress(GameFunction function) {
    static SupportedImage const image = supportedImage();
    auto const                  index = static_cast<size_t>(function);
    return image.base && index < FunctionCount && Entries[index].rva < image.size ? image.base + Entries[index].rva : 0;
}

} // namespace playback::runtime
