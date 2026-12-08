#pragma once

#include "playback/profiles/ProfileBase.h"

namespace playback::profiles::detail {

constexpr TargetProfile makeProfile() noexcept {
    auto profile                                 = makeWindowsX64ProfileBase("win-x64-26.50", "26.50", 2650, 2193);
    profile.fingerprint.expectedBuildLabel       = "Minecraft 1.26.51.1";
    profile.quirks.bgfxFrameLayoutTrusted        = true;
    profile.quirks.inBlockOverlayInlined         = true;
    profile.quirks.useRenderClockAdvanceTimeHook = false;
    profile.quirks.useVtablePacketReadCapture    = false;
    profile.quirks.weatherShouldSnowExported     = true;
    profile.quirks.useDimensionChunkLoadedHook   = true;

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
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
