#pragma once
namespace playback::platform::windows {
[[nodiscard]] bool tryUnhookReplayHud();
[[nodiscard]] bool tryUnhookReplayFirstPersonHands();
[[nodiscard]] bool tryUnhookReplayAttachables();
[[nodiscard]] bool tryUnhookReplayHudVisibility();
[[nodiscard]] bool tryUnhookWindowsAudioHooks();
[[nodiscard]] bool tryUnhookOfflineRenderTime();
[[nodiscard]] bool tryUnhookRecordControls();
} // namespace playback::platform::windows
