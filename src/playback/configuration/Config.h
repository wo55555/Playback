#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace playback::configuration {

enum class RecordingIndicatorPosition : uint8_t { TopRight, TopLeft, Hidden };

[[nodiscard]] constexpr char const* recordingIndicatorPositionName(RecordingIndicatorPosition position) noexcept {
    switch (position) {
    case RecordingIndicatorPosition::TopLeft: return "top_left";
    case RecordingIndicatorPosition::Hidden:  return "hidden";
    case RecordingIndicatorPosition::TopRight:
    default:                                  return "top_right";
    }
}

[[nodiscard]] constexpr RecordingIndicatorPosition
recordingIndicatorPositionFromName(std::string_view name) noexcept {
    if (name == "top_left" || name == "topLeft" || name == "left") return RecordingIndicatorPosition::TopLeft;
    if (name == "hidden" || name == "off" || name == "none") return RecordingIndicatorPosition::Hidden;
    return RecordingIndicatorPosition::TopRight;
}

struct CommandConfigStruct {
    bool        enabled;
    std::string command;
};

struct CommandStruct {
    CommandConfigStruct record = {true, "record"};
};

struct RecordConfigStruct {
    // Copies the server's downloaded resource packs into the replay so it plays back anywhere.
    bool embedServerPacks = true;
    // Local view samples per second, 20 to 120 in steps of 20; 20 records only the per-tick view.
    int localPlayerUpdatesPerSecond = 20;
    // Where the HUD recording indicator appears while recording.
    RecordingIndicatorPosition indicatorPosition = RecordingIndicatorPosition::TopRight;
};

// Rounds to the nearest supported rate.
constexpr int clampLocalPlayerUpdatesPerSecond(int rate) {
    int const step = (rate + 10) / 20 * 20;
    return step < 20 ? 20 : step > 120 ? 120 : step;
}

struct ReplayConfigStruct {
    bool                     disableServerResourcePacks = false;
    std::vector<std::string> ignoredCustomPackets;
};

struct AgentControlConfigStruct {
    bool enabled      = false;
    bool debugEnabled = false;
    int  port         = 25695;
};

struct Config {
    int         version = 1;
    std::string locale  = "zh_CN";

    CommandStruct            command;
    RecordConfigStruct       record;
    ReplayConfigStruct       replay;
    AgentControlConfigStruct agentControl{};
};

} // namespace playback::configuration
