#include "playback/screen/RecordControlsHooks.h"

#include "playback/ports/PlatformHost.h"

#include <atomic>
#include <cstdint>

namespace playback::screen {

namespace {

std::atomic<uint8_t> gIndicatorPosition{static_cast<uint8_t>(configuration::RecordingIndicatorPosition::TopRight)};
std::atomic<uint8_t> gLastVisibleIndicatorPosition{
    static_cast<uint8_t>(configuration::RecordingIndicatorPosition::TopRight)
};

} // namespace

void setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition position) {
    auto const raw = static_cast<uint8_t>(position);
    gIndicatorPosition.store(raw, std::memory_order_relaxed);
    if (position != configuration::RecordingIndicatorPosition::Hidden) {
        gLastVisibleIndicatorPosition.store(raw, std::memory_order_relaxed);
    }
    if (auto* host = ports::tryPlatformHost()) {
        host->withConfigLock([position](auto& config) { config.record.indicatorPosition = position; });
    }
}

configuration::RecordingIndicatorPosition recordingIndicatorPosition() {
    return static_cast<configuration::RecordingIndicatorPosition>(gIndicatorPosition.load(std::memory_order_relaxed));
}

void setRecordingIndicatorEnabled(bool enabled) {
    if (enabled) {
        auto const fallback = static_cast<configuration::RecordingIndicatorPosition>(
            gLastVisibleIndicatorPosition.load(std::memory_order_relaxed)
        );
        setRecordingIndicatorPosition(
            fallback == configuration::RecordingIndicatorPosition::Hidden
                ? configuration::RecordingIndicatorPosition::TopRight
                : fallback
        );
        return;
    }
    setRecordingIndicatorPosition(configuration::RecordingIndicatorPosition::Hidden);
}

bool isRecordingIndicatorEnabled() {
    return recordingIndicatorPosition() != configuration::RecordingIndicatorPosition::Hidden;
}

} // namespace playback::screen
