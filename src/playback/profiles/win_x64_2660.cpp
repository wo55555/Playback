#include "playback/game/sym/GameSymbols.h"
#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles {

namespace {

namespace sym = playback::game::sym::keys;

// Unexported game functions on Minecraft.Windows.exe 1.26.60.5.
constexpr std::array<SymbolBinding, 4> kSymbols{{
    {sym::NetworkItemStackDescriptorGetItemStack, ModuleId::Game, 0x1AECE70},
    {sym::ContainerScreenIsStillValid,            ModuleId::Game, 0x50098C0},
    {sym::BgfxContextShutdownBegin,               ModuleId::Game, 0xBC654A0},
    {sym::GameRulesSetGameRule,                   ModuleId::Game, 0x70F1A0 },
}};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.60", "26.60", 2660);
    profile.fingerprint.peTimeDateStamp       = 0x6AD79EE4;
    profile.fingerprint.peSizeOfCode          = 0x0EEC5A00;
    profile.fingerprint.peMinSizeOfImage      = 0x1383B000;
    profile.fingerprint.expectedBuildLabel    = "Minecraft 1.26.60.5";
    profile.quirks.bgfxFrameLayoutTrusted     = true;
    profile.quirks.requiresGuiScaleSync       = true;
    profile.quirks.usesGameAddressTable       = true;
    profile.quirks.inBlockOverlayInlined      = true;
    profile.quirks.offlineClock               = OfflineClockStrategy::RenderClockOverride;
    profile.quirks.packetHook                 = PacketHookStrategy::VtableSlotPatch;

    // 26.60.10 exports SoundSystemFMOD symbols directly, so no audioHooks RVA bindings are needed.
    profile.symbols = kSymbols;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
