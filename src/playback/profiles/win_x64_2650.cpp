#include "playback/profiles/ProfileBase.h"

namespace playback::profiles {

namespace {

constexpr TargetProfile makeProfile() noexcept {
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.50", "26.50", 2650);
    profile.quirks.bgfxFrameLayoutTrusted     = false;
    profile.quirks.requiresGuiScaleSync       = true;
    profile.quirks.usesGameAddressTable       = false;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
