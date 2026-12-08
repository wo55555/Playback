#pragma once

#include "playback/ports/IRecordingSession.h"

#include <string>
#include <string_view>
#include <vector>

namespace playback::testing::fakes {

class FakeRecordingSession final : public ports::IRecordingSession {
public:
    [[nodiscard]] bool        isReplayMode() const override { return replayMode; }
    [[nodiscard]] bool        isActive() const override { return active; }
    [[nodiscard]] bool        hasPendingRecording() const override { return pendingRecording; }
    [[nodiscard]] std::string pendingRecordingName() const override { return pendingName; }

    bool savePendingRecording(std::string_view name) override {
        savedNames.emplace_back(name);
        return saveResult;
    }

    void discard() override { ++discardCalls; }

    void discardPendingRecording() override { ++discardPendingCalls; }

    bool                     replayMode{false};
    bool                     active{false};
    bool                     pendingRecording{false};
    std::string              pendingName;
    bool                     saveResult{true};
    std::vector<std::string> savedNames;
    int                      discardCalls{0};
    int                      discardPendingCalls{0};
};

} // namespace playback::testing::fakes
