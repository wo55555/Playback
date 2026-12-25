#pragma once

#define PLAYBACK_PROFILE_ANDROID_ARM64_2660_INCLUDED 1

#include "playback/profiles/ProfileBase.h"

namespace playback::profiles::detail {

// Offline static-analysis assertions only. The live runtime resolves offsets dynamically via AndroidGameAnchors.
namespace offline_baseline {

// Verified Android ARM64 field offsets and vtable slots for libminecraftpe.so 26.6x (1.26.60.4 / 1.26.62.1
// / 1.26.66.1).
inline constexpr FieldBinding kOfflineBaselineFields[] = {
    {"android.ci.m_minecraft_game",          0x1a0u},
    {"android.ci.m_minecraft",               0x1a8u},
    {"android.ci.m_level_renderer",          0x1b8u},
    {"android.ci.m_camera_entity",           0x310u},
    {"android.ci.m_camera_target_entity",    0x338u},
    {"android.ci.m_options",                 0xd08u},
    {"android.mc.m_sim_timer",               0xe0u },
    {"android.mc.timer_inlined",             0u    },
    {"android.actor.m_state_vector",         0x228u},
    {"android.actor.m_rotation",             0x238u},
    {"android.lr.m_level_renderer_player",   0x430u},
    {"android.lrc.m_camera_pos",             0x614u},
    {"android.lrc.m_camera_forward",         0x620u},
    {"android.slot.ci_update",               24u   },
    {"android.slot.ci_get_local_player",     31u   },
    {"android.slot.ci_get_level",            167u  },
    {"android.slot.ci_get_options",          173u  },
    {"android.slot.ci_get_level_renderer",   186u  },
    {"android.slot.level_tick",              120u  },
    {"android.slot.options_set_perspective", 120u  },
    {"android.slot.options_get_perspective", 121u  },
    {"android.slot.nec_move_player",         47u   },
    {"android.slot.nec_level_chunk",         91u   },
    {"android.slot.scenestack_top_screen",   45u   },
};
} // namespace offline_baseline

constexpr TargetProfile makeProfile() noexcept {
    auto profile = makeAndroidArm64ProfileBase("android-arm64-26.60", "26.60", 2660, 2225);

    profile.fingerprint.expectedBuildLabel = "android-arm64-26.6x";
    profile.fingerprint.elfBuildIdHex      = {};

    profile.quirks.bgfxFrameLayoutTrusted        = true;
    profile.quirks.inBlockOverlayInlined         = true;
    profile.quirks.useRenderClockAdvanceTimeHook = true;
    profile.quirks.useVtablePacketReadCapture    = true;
    profile.quirks.weatherShouldSnowExported     = false;
    profile.quirks.actorRenderEffectsExported    = false;
    profile.quirks.useDimensionChunkLoadedHook   = true;

    profile.symbols    = {};
    profile.fields     = {};
    profile.signatures = {};
    return profile;
}

inline constexpr TargetProfile kTargetProfile = makeProfile();

} // namespace playback::profiles::detail
