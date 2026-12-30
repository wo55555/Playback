#pragma once

#include "playback/profiles/GameSymbolKeys.h"
#include "playback/profiles/ProfileBase.h"

#include <array>
#include <string_view>

namespace playback::profiles::detail {

// Static coverage metadata for direct SDK calls; never used for runtime lookup.
inline constexpr std::array<std::string_view, 9> kDirectSdkKeys{
    game::sym::keys::ContainerScreenIsStillValid,
    game::sym::keys::DataDrivenModelSetupAttachableNoChecks,
    game::sym::keys::BgfxContextShutdownBegin,
    game::sym::keys::GameRulesSetGameRule,
    game::sig::keys::RenderChunkResetIndices,
    game::sig::keys::RenderChunkClearMeshData,
    game::sig::keys::RenderChunkPromoteSortedGeometry,
    game::sig::keys::RenderChunkGetInstancedAtShared,
    game::sig::keys::SubChunkReset,
};

// Unexported byte signatures on Minecraft.Windows.exe 1.26.51.1.
inline constexpr std::array<SignatureBinding, 2> kSignatures{
    {
     {game::sig::keys::SceneClearPass,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC E8 02 00 00 48 8D AC 24 80 00 00 00 0F 29 B5 50 02 00 00 48 C7 "
         "85 48 02 00 00 FE FF FF FF 4C 89 CF 4D 89 C6 48 89 D3 48 89 CE 4C 8B BD D0 02 00 00 45 8B 61 08"},
     {game::sig::keys::LevelRendererCameraRenderClouds,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC B8 05 00 00 48 8D AC 24 80 00 00 00 48 C7 85 30 05 00 00 FE FF "
         "FF FF 4C"},
     }
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.50", "26.50", 2650, 2193);
    profile.fingerprint.expectedBuildLabel       = "Minecraft 1.26.51.1";
    profile.quirks.bgfxFrameLayoutTrusted        = true;
    profile.quirks.inBlockOverlayInlined         = true;
    profile.quirks.useRenderClockAdvanceTimeHook = false;
    profile.quirks.useVtablePacketReadCapture    = false;
    profile.quirks.weatherShouldSnowExported     = true;
    profile.quirks.useDimensionChunkLoadedHook   = true;
    profile.quirks.sceneClearPassFiveArg         = true;

    // SoundSystemFMOD on 1.26.51.01.
    profile.audioHooks.soundSystemFmodVtableRva = 0xEAD0DC0;
    profile.audioHooks.updateFloatSlot          = 56;
    profile.audioHooks.updateFloatRva           = 0xB3B7630;
    profile.audioHooks.setOutputDeviceSlot      = 4;
    profile.audioHooks.setOutputDeviceRva       = 0xB3B1520;
    profile.audioHooks.enableSlot               = 6;
    profile.audioHooks.enableRva                = 0xB3B2650;
    profile.audioHooks.streamPauseLookup        = StreamPauseLookup::VtableSlot;
    profile.audioHooks.streamPauseSlot          = 67;
    profile.audioHooks.streamPauseRva           = 0xB3B9EC0;

    profile.signatures = kSignatures;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
