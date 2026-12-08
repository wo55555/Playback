#pragma once

#include "playback/profiles/TargetProfile.h"

namespace playback::profiles {

[[nodiscard]] constexpr TargetProfile makeWindowsX64ProfileBase(
    std::string_view targetId,
    std::string_view mcVersion,
    int              mcCode,
    int              networkProtocolVersion = 0
) noexcept {
    TargetProfile profile{};
    profile.targetId               = targetId;
    profile.osName                 = "windows";
    profile.archName               = "x64";
    profile.mcVersion              = mcVersion;
    profile.mcCode                 = mcCode;
    profile.networkProtocolVersion = networkProtocolVersion;
    profile.fmodLibraryName        = "fmod.dll";
    return profile;
}

[[nodiscard]] constexpr TargetProfile makeAndroidArm64ProfileBase(
    std::string_view targetId,
    std::string_view mcVersion,
    int              mcCode,
    int              networkProtocolVersion = 0
) noexcept {
    TargetProfile profile{};
    profile.targetId               = targetId;
    profile.osName                 = "android";
    profile.archName               = "arm64";
    profile.mcVersion              = mcVersion;
    profile.mcCode                 = mcCode;
    profile.networkProtocolVersion = networkProtocolVersion;
    profile.fmodLibraryName        = "libfmod.so";
    return profile;
}

} // namespace playback::profiles
