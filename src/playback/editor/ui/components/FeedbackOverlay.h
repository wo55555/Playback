#pragma once

#include "playback/state/feedback/FeedbackState.h"

#include "imgui.h"

#include <functional>

namespace playback::editor::ui {

void drawFeedbackToast(
    state::feedback::ToastState const& toast,
    ImVec2                             viewportPos  = {},
    ImVec2                             viewportSize = {}
);

void drawFeedbackErrorDialog(
    state::feedback::ErrorDialogState const& error,
    std::function<void()> const&             onDismiss
);

} // namespace playback::editor::ui
