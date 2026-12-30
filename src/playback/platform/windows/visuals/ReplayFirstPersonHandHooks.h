#pragma once

#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

namespace playback::visuals {

// While the view is first-person on the recorded player (export, follow preview), the observer cannot show hands, so
// the native hand pass runs on the recorded player instead. Stays installed while any owner still needs it.
bool               hookReplayFirstPersonHands(bool enable, SubjectHideReason owner);
[[nodiscard]] bool canHookReplayFirstPersonHands() noexcept;
[[nodiscard]] bool isReplayFirstPersonHandsInstalled() noexcept;

// True inside the swapped hand pass, where the recorded player's own model must not be hidden.
[[nodiscard]] bool isReplayFirstPersonHandPass();

// True while the native nausea distortion is reshaping the view matrix, which then differs from the camera sample.
[[nodiscard]] bool isReplayNauseaDistortionActive();

} // namespace playback::visuals
