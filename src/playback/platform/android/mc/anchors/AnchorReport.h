#pragma once

#include <string>

namespace playback::platform::android {

struct AndroidGameAnchors;

namespace anchors_detail {

[[nodiscard]] std::string detectMajorLine(AndroidGameAnchors const& anchors);
void                      logAnchorStats(AndroidGameAnchors const& anchors);

} // namespace anchors_detail

} // namespace playback::platform::android
