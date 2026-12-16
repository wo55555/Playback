#pragma once

#include "playback/platform/android/runtime/AndroidPacketAnchors.h"
#include "playback/ports/PacketModels.h"

#include <cstdint>

namespace playback::platform::android {

using McFreeFn = void (*)(void*) noexcept;

[[nodiscard]] bool clearMcLibcxxString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept;
[[nodiscard]] bool hasRemapLayout(uint16_t packetId, AndroidPacketAnchors const& anchors) noexcept;
[[nodiscard]] bool remapNativePacketInPlace(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    ports::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept;
[[nodiscard]] ports::LocalPlayerRemapStatus remapNativePacketInPlaceStatus(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    ports::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept;
[[nodiscard]] ports::PacketTransformStatus
setPlayerSkinTrustedInPlaceStatus(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;
[[nodiscard]] ports::PacketTransformStatus
setPlayerListSkinsTrustedInPlaceStatus(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;
[[nodiscard]] bool
setPlayerSkinTrustedInPlace(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;
[[nodiscard]] bool
setPlayerListSkinsTrustedInPlace(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;

} // namespace playback::platform::android
