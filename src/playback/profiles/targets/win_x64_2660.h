#pragma once

#include "playback/game/sym/GameSymbols.h"
#include "playback/profiles/ProfileBase.h"

#include <array>

namespace playback::profiles::detail {

// Unexported game functions on Minecraft.Windows.exe 1.26.60.5.
inline constexpr std::array<SymbolBinding, 4> kSymbols{
    {
     {game::sym::keys::NetworkItemStackDescriptorGetItemStack, ModuleId::Game, 0x1AECE70},
     {game::sym::keys::ContainerScreenIsStillValid, ModuleId::Game, 0x50098C0},
     {game::sym::keys::BgfxContextShutdownBegin, ModuleId::Game, 0xBC654A0},
     {game::sym::keys::GameRulesSetGameRule, ModuleId::Game, 0x70F1A0},
     }
};

// Unexported byte signatures on Minecraft.Windows.exe 1.26.60.5.
inline constexpr std::array<SignatureBinding, 3> kSignatures{
    {
     {game::sig::keys::RenderChunkClearMeshData, "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 ? 48 8B 48 28"},
     {game::sig::keys::RenderChunkGetInstancedAtShared,
         "41 57 41 56 41 55 41 54 56 57 55 53 48 89 D0 4C 8B 89 E8 05 00 00"},
     {game::sig::keys::SubChunkReset,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 44 89 CB 44 89 C7"},
     }
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.60", "26.60", 2660);
    profile.fingerprint.peTimeDateStamp          = 0x6AD79EE4;
    profile.fingerprint.peSizeOfCode             = 0x0EEC5A00;
    profile.fingerprint.peMinSizeOfImage         = 0x1383B000;
    profile.fingerprint.expectedBuildLabel       = "Minecraft 1.26.60.5";
    profile.quirks.bgfxFrameLayoutTrusted        = true;
    profile.quirks.inBlockOverlayInlined         = true;
    profile.quirks.useRenderClockAdvanceTimeHook = true;
    profile.quirks.useVtablePacketReadCapture    = true;
    profile.quirks.weatherShouldSnowExported     = false;
    profile.quirks.actorRenderEffectsExported    = false;
    profile.quirks.useDimensionChunkLoadedHook   = true;

    // 26.60.10 exports SoundSystemFMOD symbols directly, so no audioHooks RVA bindings are needed.
    profile.symbols    = kSymbols;
    profile.signatures = kSignatures;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
