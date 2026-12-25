#pragma once

#include <cstdint>

namespace playback::platform::android {

struct AndroidGameAnchors;

namespace anchors_detail {

struct RuntimeImage;

[[nodiscard]] uint32_t overwrittenGpRegMask(uint32_t w) noexcept;

void resolveAllPacketAnchors(RuntimeImage const& img, AndroidGameAnchors& out);

} // namespace anchors_detail

} // namespace playback::platform::android
