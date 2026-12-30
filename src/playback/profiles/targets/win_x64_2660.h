#pragma once

#include "playback/profiles/GameSymbolKeys.h"
#include "playback/profiles/ProfileBase.h"

#include <array>
#include <string_view>

namespace playback::profiles::detail {

// Static coverage metadata for direct SDK calls; never used for runtime lookup.
inline constexpr std::array<std::string_view, 2> kDirectSdkKeys{
    game::sym::keys::DataDrivenModelSetupAttachableNoChecks,
    game::sig::keys::RenderChunkPromoteSortedGeometry,
};

// Unexported game functions on Minecraft.Windows.exe 1.26.60.5.
inline constexpr std::array<SymbolBinding, 3> kSymbols{
    {
     {game::sym::keys::ContainerScreenIsStillValid, ModuleId::Game, 0x50098C0},
     {game::sym::keys::BgfxContextShutdownBegin, ModuleId::Game, 0xBC654A0},
     {game::sym::keys::GameRulesSetGameRule, ModuleId::Game, 0x70F1A0},
     }
};

// Unexported byte signatures on Minecraft.Windows.exe 1.26.60.5.
inline constexpr std::array<SignatureBinding, 7> kSignatures{
    {
     {game::sig::keys::ActorBatchAdd,
         "41 56 56 57 55 53 48 83 EC 40 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 38 4C 8B 51 08 4D 85 D2"},
     {game::sig::keys::ActorRenderEffects,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 18 01 00 00 48 8D AC 24 80 00 00 00 44 0F 29 A5 80 00 00 00 44 "
         "0F 29 5D 70 44 0F 29 55 60 44 0F 29 4D 50 44 0F 29 45 40 0F 29 7D 30 0F 29 75 20 48 C7 45 18 FE FF FF FF 41 "
         "80 B8 89 02 00 00 00"},
     {game::sig::keys::SceneClearPass,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC C8 02 00 00 48 8D AC 24 80 00 00 00 0F 29 B5 30 02 00 00 48 C7 "
         "85 28 02 00 00 FE FF FF FF 4C 89 CF 4D 89 C6"},
     {game::sig::keys::LevelRendererCameraRenderClouds,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 98 05 00 00 48 8D AC 24 80 00 00 00 48 C7 85 10 05 00 00 FE FF "
         "FF FF 4C 89 8D"},
     {game::sig::keys::RenderChunkClearMeshData, "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 ? 48 8B 48 28"},
     {game::sig::keys::RenderChunkGetInstancedAtShared,
         "41 57 41 56 41 55 41 54 56 57 55 53 48 89 D0 4C 8B 89 E8 05 00 00"},
     {game::sig::keys::SubChunkReset,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 44 89 CB 44 89 C7"},
     }
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.60", "26.60", 2660, 2225);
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
    profile.quirks.sceneClearPassFiveArg         = true;

    // 26.60.12+ exports SoundSystemFMOD and ItemStack::fromDescriptor directly, so no audioHooks or item-descriptor RVA
    // bindings are needed.
    profile.symbols    = kSymbols;
    profile.signatures = kSignatures;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
