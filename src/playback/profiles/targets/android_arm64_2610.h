#pragma once

#define PLAYBACK_PROFILE_ANDROID_ARM64_2610_INCLUDED 1

#include "playback/profiles/ProfileBase.h"

namespace playback::profiles::detail {

// Offline static-analysis assertions only. The live runtime resolves offsets dynamically via AndroidGameAnchors.
namespace offline_baseline {

// Verified Android ARM64 field offsets and vtable slots for libminecraftpe.so 26.1x (1.26.10.4 / 1.26.13.1).
inline constexpr FieldBinding kOfflineBaselineFields[] = {
    {"android.ci.m_minecraft_game",          0x178u},
    {"android.ci.m_minecraft",               0x180u},
    {"android.ci.m_level_renderer",          0x190u},
    {"android.ci.m_camera_entity",           0x2e0u},
    {"android.ci.m_camera_target_entity",    0x308u},
    {"android.ci.m_options",                 0xb38u},
    {"android.mc.m_sim_timer",               0xc8u },
    {"android.mc.timer_inlined",             1u    },
    {"android.actor.m_state_vector",         0x208u},
    {"android.actor.m_rotation",             0x218u},
    {"android.lr.m_level_renderer_player",   0x400u},
    {"android.lrc.m_camera_pos",             0x6ccu},
    {"android.lrc.m_camera_forward",         0x6d8u},
    {"android.slot.ci_update",               25u   },
    {"android.slot.ci_get_local_player",     32u   },
    {"android.slot.ci_get_level",            171u  },
    {"android.slot.ci_get_options",          176u  },
    {"android.slot.ci_get_level_renderer",   188u  },
    {"android.slot.level_tick",              117u  },
    {"android.slot.options_set_perspective", 124u  },
    {"android.slot.options_get_perspective", 125u  },
    {"android.slot.nec_move_player",         45u   },
    {"android.slot.nec_level_chunk",         89u   },
    {"android.slot.scenestack_top_screen",   40u   },
};
} // namespace offline_baseline

constexpr TargetProfile makeProfile() noexcept {
    auto profile = makeAndroidArm64ProfileBase("android-arm64-26.10", "26.10", 2610, 944);

    profile.fingerprint.expectedBuildLabel = "android-arm64-26.1x";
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
