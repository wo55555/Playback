#include "playback/profiles/ProfileBase.h"

namespace playback::profiles {

namespace {

constexpr TargetProfile makeProfile() noexcept {
    auto profile                              = makeWindowsX64ProfileBase("win-x64-26.40", "26.40", 2640);
    profile.quirks.bgfxFrameLayoutTrusted     = true;
    profile.quirks.requiresGuiScaleSync       = false;
    profile.quirks.usesGameAddressTable       = false;
    return profile;
}

constexpr TargetProfile kProfile = makeProfile();

} // namespace

TargetProfile const& activeTargetProfile() noexcept { return kProfile; }

} // namespace playback::profiles
