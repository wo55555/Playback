#pragma once

#define PLAYBACK_PROFILE_ANDROID_ARM64_2650_INCLUDED 1

#include "playback/profiles/ProfileBase.h"

namespace playback::profiles::detail {

// Offline static-analysis assertions only. The live runtime resolves offsets dynamically via AndroidGameAnchors.
namespace offline_baseline {

// Verified Android ARM64 field offsets and vtable slots for libminecraftpe.so 26.5x (1.26.50.4 / 1.26.52.3).
inline constexpr FieldBinding kOfflineBaselineFields[] = {
    {"android.ci.m_minecraft_game",          0x188u},
    {"android.ci.m_minecraft",               0x190u},
    {"android.ci.m_level_renderer",          0x1a0u},
    {"android.ci.m_camera_entity",           0x2f0u},
    {"android.ci.m_camera_target_entity",    0x318u},
    {"android.ci.m_options",                 0xd08u},
    {"android.mc.m_sim_timer",               0xd8u },
    {"android.mc.timer_inlined",             0u    },
    {"android.actor.m_state_vector",         0x208u},
    {"android.actor.m_rotation",             0x218u},
    {"android.lr.m_level_renderer_player",   0x420u},
    {"android.lrc.m_camera_pos",             0x61cu},
    {"android.lrc.m_camera_forward",         0x628u},
    {"android.slot.ci_update",               25u   },
    {"android.slot.ci_get_local_player",     32u   },
    {"android.slot.ci_get_level",            169u  },
    {"android.slot.ci_get_options",          175u  },
    {"android.slot.ci_get_level_renderer",   188u  },
    {"android.slot.level_tick",              120u  },
    {"android.slot.options_set_perspective", 120u  },
    {"android.slot.options_get_perspective", 121u  },
    {"android.slot.nec_move_player",         47u   },
    {"android.slot.nec_level_chunk",         91u   },
    {"android.slot.scenestack_top_screen",   45u   },
};
} // namespace offline_baseline

constexpr TargetProfile makeProfile() noexcept {
    auto profile = makeAndroidArm64ProfileBase("android-arm64-26.50", "26.50", 2650, 2193);

    profile.fingerprint.expectedBuildLabel = "android-arm64-26.5x";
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
