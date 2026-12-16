#pragma once

#include "playback/platform/android/runtime/AndroidPacketAnchors.h"
#include "playback/ports/PacketModels.h"

#include <cstdint>

namespace playback::platform::android {

using McFreeFn = void (*)(void*) noexcept;

[[nodiscard]] bool clearMcLibcxxString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept;
[[nodiscard]] bool remapCoreNativePacketInPlace(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    ports::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept;
[[nodiscard]] bool
setPlayerSkinTrustedInPlace(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;

namespace detail {
[[nodiscard]] bool hasCoreRemapLayout(uint16_t packetId, AndroidPacketAnchors const& anchors) noexcept;
} // namespace detail

} // namespace playback::platform::android
