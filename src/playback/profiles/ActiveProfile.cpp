#include "playback/profiles/ActiveProfile.h"

namespace playback::profiles {

TargetProfile const& activeTargetProfile() noexcept { return kActiveProfile; }

} // namespace playback::profiles
