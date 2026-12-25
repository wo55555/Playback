#pragma once

namespace playback::platform::android::abi {
#if defined(PLAYBACK_MC_VERSION)
inline constexpr char Version[] = PLAYBACK_MC_VERSION;
#else
inline constexpr char Version[] = "unknown";
#endif
} // namespace playback::platform::android::abi
