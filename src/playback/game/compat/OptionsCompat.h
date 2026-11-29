#pragma once

#include "playback/generated/SdkExports.h"

#if PLAYBACK_SDK_HAS_MC_OPTION_REGISTRY_FULL
#include "mc/client/options/IOptionRegistry.h"
namespace playback::game::compat {
using OptionsType = IOptionRegistry;
}
#elif __has_include("mc/client/options/IOptionRegistry.h")
#include "mc-external/IOptionRegistry.h"
namespace playback::game::compat {
using OptionsType = IOptionRegistry;
}
#else
#include "mc/client/options/IOptions.h"
namespace playback::game::compat {
using OptionsType = IOptions;
}
#endif
