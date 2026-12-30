#pragma once

#include "playback/profiles/GameSymbolKeys.h"
#include "playback/profiles/ProfileBase.h"

#include <array>
#include <string_view>

namespace playback::profiles::detail {

// Static coverage metadata for direct SDK calls; never used for runtime lookup.
inline constexpr std::array<std::string_view, 5> kDirectSdkKeys{
    game::sym::keys::ContainerScreenIsStillValid,
    game::sym::keys::BgfxContextShutdownBegin,
    game::sym::keys::GameRulesSetGameRule,
    game::sig::keys::RenderChunkGetInstancedAtShared,
    game::sig::keys::SubChunkReset,
};

// Unexported game functions on Minecraft.Windows.exe 1.26.10.4.
inline constexpr std::array<SymbolBinding, 1> kSymbols{
    {
     {game::sym::keys::DataDrivenModelSetupAttachableNoChecks, ModuleId::Game, 0x209F1E0},
     }
};

// Unexported byte signatures on Minecraft.Windows.exe 1.26.10.4.
inline constexpr std::array<SignatureBinding, 3> kSignatures{
    {
     {game::sig::keys::SceneClearPass,
         "48 89 5C 24 10 55 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 D0 FD FF FF 48 81 EC 30 03 00 00 0F 29 B4 24 20 "
         "03 00 00 49 8B D9 48 8B FA 4C 8B E9"},
     {game::sig::keys::RenderChunkResetIndices,
         "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 60 48 8B F1 48 85 C9 74 ? 80 79 10 02"},
     {game::sig::keys::RenderChunkPromoteSortedGeometry,
         "48 89 5C 24 10 48 89 6C 24 18 56 57 41 56 48 83 EC 30 48 8B D9 0F B6 41 09 90 3C 01"},
     }
};

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.10", "26.10", 2610, 944);
    profile.fingerprint.expectedBuildLabel       = "Minecraft 1.26.10.4";
    profile.quirks.bgfxFrameLayoutTrusted        = true;
    profile.quirks.inBlockOverlayInlined         = false;
    profile.quirks.useRenderClockAdvanceTimeHook = false;
    profile.quirks.useVtablePacketReadCapture    = false;
    profile.quirks.weatherShouldSnowExported     = false;
    profile.quirks.useDimensionChunkLoadedHook   = false;
    profile.quirks.sceneClearColorInTaskContext = true;

    // SoundSystemFMOD on 1.26.10.04.
    profile.audioHooks.soundSystemFmodVtableRva           = 0x922A918;
    profile.audioHooks.updateFloatSlot                    = 53;
    profile.audioHooks.updateFloatRva                     = 0x6E8A310;
    profile.audioHooks.setOutputDeviceSlot                = 4;
    profile.audioHooks.setOutputDeviceRva                 = 0x6E852E0;
    profile.audioHooks.enableSlot                         = 6;
    profile.audioHooks.enableRva                          = 0x6E86040;
    profile.audioHooks.streamPauseLookup                  = StreamPauseLookup::DirectCallSite;
    profile.audioHooks.streamPauseSiteRva                 = 0x1057682;
    profile.audioHooks.streamPauseRva                     = 0x6E8B410;
    profile.audioHooks.memorySound.memorySoundLookup      = MemorySoundLookup::PlayFromMemory4Arg;
    profile.audioHooks.memorySound.playFromMemoryRva      = 0x26BFCD0;
    profile.audioHooks.memorySound.playFromMemoryPrologue = {
        0x40,
        0x53,
        0x55,
        0x56,
        0x57,
        0x48,
        0x81,
        0xEC,
        0xA8,
        0x00,
        0x00,
        0x00,
        0x48,
        0x8B,
        0xDA,
        0x80,
    };
    profile.audioHooks.memorySound.playFromMemoryPrologueSize = 16;
    profile.audioHooks.memorySound.loadFromMemorySlot         = 20;
    profile.audioHooks.memorySound.loadFromMemoryRva          = 0x6E874C0;
    profile.audioHooks.memorySound.playAtSlot                 = 34;
    profile.audioHooks.memorySound.playAtRva                  = 0x6E893A0;
    profile.audioHooks.memorySound.nextSoundHandleSlot        = 60;
    profile.audioHooks.memorySound.nextSoundHandleRva         = 0x6E82400;
    profile.audioHooks.memorySound.soundEngineMutedOffset     = 0xF80;
    profile.audioHooks.memorySound.soundEngineSystemOffset    = 0x18;

    profile.symbols    = kSymbols;
    profile.signatures = kSignatures;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
