#include "playback/profiles/ProfileBase.h"

namespace playback::profiles {

namespace {

constexpr TargetProfile makeProfile() noexcept {
    auto profile                           = makeAndroidArm64ProfileBase("android-arm64-26.70", "26.70", 2670);
    profile.quirks.bgfxFrameLayoutTrusted  = true;
    profile.quirks.requiresGuiScaleSync    = true;
    profile.quirks.usesGameAddressTable    = true;
    profile.quirks.offlineClock            = OfflineClockStrategy::RenderClockOverride;
    profile.quirks.packetHook              = PacketHookStrategy::VtableSlotPatch;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
