#pragma once

#include "playback/profiles/TargetProfile.h"

#ifndef PLAYBACK_ACTIVE_PROFILE_HEADER
#error "PLAYBACK_ACTIVE_PROFILE_HEADER must be defined by xmake.lua"
#endif

#include PLAYBACK_ACTIVE_PROFILE_HEADER

namespace playback::profiles {

inline constexpr TargetProfile const& kActiveProfile = detail::kTargetProfile;

} // namespace playback::profiles
