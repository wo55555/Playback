#pragma once

#include "playback/profiles/GameSymbolKeys.h"
#include "playback/profiles/ProfileBase.h"

#include <array>
#include <string_view>

namespace playback::profiles::detail {

// Static coverage metadata for direct SDK calls; never used for runtime lookup.
inline constexpr std::array<std::string_view, 6> kDirectSdkKeys{
    game::sym::keys::ContainerScreenIsStillValid,
    game::sym::keys::DataDrivenModelSetupAttachableNoChecks,
    game::sym::keys::BgfxContextShutdownBegin,
    game::sym::keys::GameRulesSetGameRule,
    game::sig::keys::RenderChunkGetInstancedAtShared,
    game::sig::keys::SubChunkReset,
};

// The 26.40 SDK headers share the same m_blitKeys/m_blitItem/m_frameCache alignment gap as 26.20.
inline constexpr size_t kBgfxFrameCounterOffsetFromRenderItem = 8388608u  // m_renderItem
                                                              + 88080384u // m_renderItemBind
                                                              + 524288u   // m_rangedRenderItemBind
                                                              + 4160u     // m_blitKeys
                                                              + 65600u    // m_blitItem
                                                              + 4718624u  // m_frameCache
                                                              + 8u;       // m_uniformBuffer

inline constexpr std::array<FieldBinding, 1> kFields{
    {
     {"bgfx.frame.num_render_items_from_render_item", kBgfxFrameCounterOffsetFromRenderItem},
     }
};

// Unexported byte signatures on Minecraft.Windows.exe 1.26.40.5.
inline constexpr std::array<SignatureBinding, 4> kSignatures{
    {
     {game::sig::keys::SceneClearPass,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC 18 03 00 00 48 8D AC 24 80 00 00 00 0F 29 B5 80 02 00 00 48 C7 "
         "85 78 02 00 00 FE FF FF FF 4C 89 CF 4D 89 C6 48 89 D3 48 89 CE"},
     {game::sig::keys::LevelRendererCameraRenderClouds,
         "55 41 57 41 56 41 55 41 54 56 57 53 48 81 EC A8 05 00 00 48 8D AC 24 80 00 00 00 48 C7 85 20 05 00 00 FE FF "
         "FF FF 4C 89 8D"},
     {game::sig::keys::RenderChunkClearMeshData,
         "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 0E 48 8B 48 28 48 85 C9"},
     {game::sig::keys::RenderChunkPromoteSortedGeometry,
         "56 57 53 48 83 EC ?? 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 ?? 0F B6 41 09 3C 01"},
     }
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.40", "26.40", 2640, 2168);
    profile.fingerprint.expectedBuildLabel       = "Minecraft 1.26.40.5";
    profile.quirks.bgfxFrameLayoutTrusted        = false;
    profile.quirks.inBlockOverlayInlined         = false;
    profile.quirks.useRenderClockAdvanceTimeHook = false;
    profile.quirks.useVtablePacketReadCapture    = false;
    profile.quirks.weatherShouldSnowExported     = true;
    profile.quirks.useDimensionChunkLoadedHook   = true;
    profile.quirks.sceneClearPassFiveArg         = true;

    // SoundSystemFMOD on 1.26.40.05.
    profile.audioHooks.soundSystemFmodVtableRva = 0xE942770;
    profile.audioHooks.updateFloatSlot          = 56;
    profile.audioHooks.updateFloatRva           = 0x562CF80;
    profile.audioHooks.setOutputDeviceSlot      = 4;
    profile.audioHooks.setOutputDeviceRva       = 0x56229D0;
    profile.audioHooks.enableSlot               = 6;
    profile.audioHooks.enableRva                = 0x56248F0;
    profile.audioHooks.streamPauseLookup        = StreamPauseLookup::VtableSlot;
    profile.audioHooks.streamPauseSlot          = 66;
    profile.audioHooks.streamPauseRva           = 0x562ECC0;

    profile.fields     = kFields;
    profile.signatures = kSignatures;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
