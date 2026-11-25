#pragma once

#include "playback/generated/SdkExports.h"

#if PLAYBACK_SDK_HAS_MC_RESOURCE_PACKS_INFO_MDATA
struct PacksInfoData;
#else
struct ResourcePacksInfoPacketPayload;
#endif

namespace playback::game::compat {

#if PLAYBACK_SDK_HAS_MC_RESOURCE_PACKS_INFO_MDATA
using PacksInfoPayloadT = PacksInfoData;
#else
using PacksInfoPayloadT = ResourcePacksInfoPacketPayload;
#endif

} // namespace playback::game::compat
