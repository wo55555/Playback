#pragma once

// The 26.20 SDK's IOptionRegistry is a stub. Select the complete interface before including client headers.
#if __has_include("mc/client/options/IOptions.h")
#include "mc/client/options/IOptions.h"
#elif __has_include("mc/world/effect/MobEffectIds.h")
#include "mc/client/options/IOptionRegistry.h"
#else
#include "mc-external/IOptionRegistry.h"
#endif
