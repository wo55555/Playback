#pragma once

#include "playback/profiles/ProfileBase.h"

namespace playback::profiles::detail {

// Itanium ABI symbol / signature / field bindings for libminecraftpe.so, libLeviLamina.so, and libfmod.so on Android
// ARM64 26.70.
// TODO(android-26.70): populate verified Itanium mangled export names and fallback ELF RVAs.

constexpr TargetProfile makeProfile() noexcept {
    auto profile = makeAndroidArm64ProfileBase("android-arm64-26.70", "26.70", 2670, 0);

    profile.fingerprint.expectedBuildLabel = "android-arm64-26.70";
    profile.fingerprint.elfBuildIdHex      = {}; // TODO(android-26.70): fill NT_GNU_BUILD_ID from libminecraftpe.so

    profile.quirks.bgfxFrameLayoutTrusted        = true;
    profile.quirks.inBlockOverlayInlined         = true;
    profile.quirks.useRenderClockAdvanceTimeHook = true;
    profile.quirks.useVtablePacketReadCapture    = true;
    profile.quirks.weatherShouldSnowExported     = false;
    profile.quirks.actorRenderEffectsExported    = false;
    profile.quirks.useDimensionChunkLoadedHook   = true;
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
