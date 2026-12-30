#pragma once

#include "playback/platform/android/runtime/AndroidPacketAnchors.h"
#include "playback/core/protocol/PacketModels.h"

#include <cstdint>

namespace playback::platform::android {

using McFreeFn = void (*)(void*) noexcept;

[[nodiscard]] bool clearMcLibcxxString(uint8_t* base, int32_t off, McFreeFn freeFn) noexcept;
[[nodiscard]] bool hasRemapLayout(uint16_t packetId, AndroidPacketAnchors const& anchors) noexcept;
[[nodiscard]] bool remapNativePacketInPlace(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    core::protocol::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept;
[[nodiscard]] core::protocol::LocalPlayerRemapStatus remapNativePacketInPlaceStatus(
    uint16_t                           packetId,
    uint8_t*                           packetBase,
    AndroidPacketAnchors const&        anchors,
    core::protocol::LocalPlayerRemapSpec const& spec,
    McFreeFn                           freeFn
) noexcept;
[[nodiscard]] bool
validatePlayerListLayoutInPlace(uint8_t const* packetBase, AndroidPacketAnchors const& anchors) noexcept;
[[nodiscard]] core::protocol::PacketTransformStatus
setPlayerSkinTrustedInPlaceStatus(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;
[[nodiscard]] core::protocol::PacketTransformStatus
setPlayerListSkinsTrustedInPlaceStatus(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;
[[nodiscard]] bool
setPlayerSkinTrustedInPlace(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;
[[nodiscard]] bool
setPlayerListSkinsTrustedInPlace(uint8_t* packetBase, AndroidPacketAnchors const& anchors, bool trusted) noexcept;

} // namespace playback::platform::android
