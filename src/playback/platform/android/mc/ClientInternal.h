#pragma once

// RuntimeInternal owns the shared helper and detour declarations, including
// installDetour, the dispatch leases and the container trampoline table.
#include "playback/platform/android/mc/RuntimeInternal.h"

namespace playback::platform::android::detail {

void storePacketRead(void const* pkt, ReadPacketCapture read);

} // namespace playback::platform::android::detail
