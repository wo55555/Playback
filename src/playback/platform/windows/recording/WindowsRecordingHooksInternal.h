#pragma once

namespace playback::platform::windows::recording::detail {

template <class Hook>
[[nodiscard]] bool installHookFlag(bool& installed) {
    if (!installed) installed = Hook::hook() == 0;
    return installed;
}

template <class Hook>
void removeHookFlag(bool& installed) {
    if (installed && Hook::unhook()) installed = false;
}

[[nodiscard]] bool hookClientWorld(bool enable);
[[nodiscard]] bool hookClientView(bool enable);
[[nodiscard]] bool isNetworkHooksInstalled() noexcept;

} // namespace playback::platform::windows::recording::detail
