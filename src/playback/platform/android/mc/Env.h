#pragma once

namespace playback::platform::android::mc {

void setStartMenuEventReady(bool ready) noexcept;
[[nodiscard]] bool isStartMenuNativeUiHooked() noexcept;

} // namespace playback::platform::android::mc
