#pragma once

#include <cstdint>
#include <string>

namespace playback::state::feedback {

enum class ToastSeverity : uint8_t { Info, Success, Warning, Error };

struct ToastState {
    bool          visible{false};
    std::string   message;
    float         elapsedSec{0.0f};
    float         durationSec{0.0f};
    ToastSeverity severity{ToastSeverity::Info};
};

struct ErrorDialogState {
    bool        open{false};
    std::string title;
    std::string message;
};

struct FeedbackState {
    ToastState       toast{};
    ErrorDialogState error{};
};

} // namespace playback::state::feedback
