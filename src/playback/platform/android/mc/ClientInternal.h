#pragma once

// RuntimeInternal owns the shared helper and detour declarations, including
// installDetour, the dispatch leases and the container trampoline table.
#include "playback/platform/android/mc/RuntimeInternal.h"

namespace playback::platform::android::detail {

void storePacketRead(void const* pkt, ReadPacketCapture read);

} // namespace playback::platform::android::detail

namespace playback::game {
struct CapabilityBits;
struct CapabilitySnapshot;
} // namespace playback::game

namespace playback::platform::android::mc {
std::shared_ptr<game::CapabilitySnapshot const> cachedCapabilities(game::Context&, game::CapabilityBits* bits = nullptr);
} // namespace playback::platform::android::mc
