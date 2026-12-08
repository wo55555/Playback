#pragma once

#include "playback/core/util/StateStore.h"
#include "playback/state/feedback/FeedbackState.h"

#include <cmath>
#include <string>
#include <string_view>
#include <utility>

namespace playback::state::feedback {

class FeedbackQueue {
public:
    [[nodiscard]] FeedbackState const& state() const noexcept { return mStore.value(); }

    [[nodiscard]] core::util::StateStore<FeedbackState> const& store() const noexcept { return mStore; }

    void showToast(std::string message, float durationSeconds = 1.8f, ToastSeverity severity = ToastSeverity::Info) {
        float const safeDuration = (std::isfinite(durationSeconds) && durationSeconds > 0.0f) ? durationSeconds : 0.0f;
        mStore.update([&](FeedbackState& s) {
            s.toast = ToastState{
                .visible     = true,
                .message     = std::move(message),
                .elapsedSec  = 0.0f,
                .durationSec = safeDuration,
                .severity    = severity,
            };
        });
    }

    void clearToast() {
        mStore.update([](FeedbackState& s) {
            if (!s.toast.visible && s.toast.message.empty()) return false;
            s.toast = ToastState{};
            return true;
        });
    }

    void tick(float dtSeconds) {
        if (!std::isfinite(dtSeconds) || dtSeconds <= 0.0f) return;
        mStore.update([dtSeconds](FeedbackState& s) {
            if (!s.toast.visible) return false;
            s.toast.elapsedSec += dtSeconds;
            if (s.toast.elapsedSec >= s.toast.durationSec) {
                s.toast = ToastState{};
            }
            return true;
        });
    }

    void showError(std::string_view title, std::string_view message) {
        mStore.update([title, message](FeedbackState& s) {
            s.error = ErrorDialogState{
                .open    = true,
                .title   = std::string(title),
                .message = std::string(message),
            };
        });
    }

    void dismissError() {
        mStore.update([](FeedbackState& s) {
            if (!s.error.open && s.error.title.empty() && s.error.message.empty()) return false;
            s.error = ErrorDialogState{};
            return true;
        });
    }

private:
    core::util::StateStore<FeedbackState> mStore{};
};

} // namespace playback::state::feedback
