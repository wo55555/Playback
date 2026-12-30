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

// The 26.20 SDK headers mis-align m_blitKeys/m_blitItem/m_frameCache; walk from m_renderItem[0].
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

// Unexported byte signatures on Minecraft.Windows.exe 1.26.20.4.
inline constexpr std::array<SignatureBinding, 4> kSignatures{
    {
     {game::sig::keys::RenderChunkClearMeshData,
         "56 48 83 EC 20 48 89 CE 48 8B 41 10 48 85 C0 74 0E 48 8B 48 28 48 85 C9"},
     {game::sig::keys::RenderChunkPromoteSortedGeometry,
         "56 57 53 48 83 EC 40 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 38 0F B6 41 09 3C 01"},
     {game::sig::keys::ActorBatchAdd,
         "41 56 56 57 53 48 83 EC 38 48 8B 05 ?? ?? ?? ?? 48 31 E0 48 89 44 24 30 48 8B 01 48 85 C0 0F 84 ?? ?? ?? ?? "
         "49 8B 18 48 85 DB 0F 84"},
     {game::sig::keys::SceneClearPass,
         "55 41 57 41 56 56 57 53 48 81 EC B8 02 00 00 48 8D AC 24 80 00 00 00 48 C7 85 30 02 00 00 FE FF FF FF 4C 89 "
         "CF 48 89 D3"},
     }
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.20", "26.20", 2620, 975);
    profile.fingerprint.expectedBuildLabel       = "Minecraft 1.26.20.4";
    profile.quirks.bgfxFrameLayoutTrusted        = false;
    profile.quirks.inBlockOverlayInlined         = false;
    profile.quirks.useRenderClockAdvanceTimeHook = false;
    profile.quirks.useVtablePacketReadCapture    = false;
    profile.quirks.weatherShouldSnowExported     = true;
    profile.quirks.useDimensionChunkLoadedHook   = false;

    // SoundSystemFMOD on 1.26.20.04.
    profile.audioHooks.soundSystemFmodVtableRva       = 0xAEE7FE0;
    profile.audioHooks.updateFloatSlot                = 53;
    profile.audioHooks.updateFloatRva                 = 0x49AD650;
    profile.audioHooks.setOutputDeviceSlot            = 4;
    profile.audioHooks.setOutputDeviceRva             = 0x49A5DA0;
    profile.audioHooks.enableSlot                     = 6;
    profile.audioHooks.enableRva                      = 0x49A6B10;
    profile.audioHooks.streamPauseLookup              = StreamPauseLookup::JumpThunk;
    profile.audioHooks.streamPauseSiteRva             = 0x606600;
    profile.audioHooks.streamPauseRva                 = 0x49AF080;
    profile.audioHooks.memorySound.memorySoundLookup  = MemorySoundLookup::PlayFromMemory11Arg;
    profile.audioHooks.memorySound.playFromMemoryRva  = 0x6062C0;
    profile.audioHooks.memorySound.loadFromMemorySlot = 20;
    profile.audioHooks.memorySound.loadFromMemoryRva  = 0x49A8D80;

    profile.fields     = kFields;
    profile.signatures = kSignatures;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
