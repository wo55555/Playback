#pragma once

#include "playback/ports/IPreferencesStore.h"

namespace playback::testing::fakes {

class FakePreferencesStore final : public ports::IPreferencesStore {
public:
    [[nodiscard]] ports::EditorLayoutPreferences loadEditorLayout() override {
        ++loadEditorLayoutCalls;
        return editorLayout;
    }

    void saveEditorLayout(ports::EditorLayoutPreferences const& prefs) override {
        ++saveEditorLayoutCalls;
        editorLayout = prefs;
    }

    [[nodiscard]] configuration::RecordingIndicatorPosition loadRecordingIndicator() override {
        ++loadRecordingIndicatorCalls;
        return recordingIndicator;
    }

    void saveRecordingIndicator(configuration::RecordingIndicatorPosition position) override {
        ++saveRecordingIndicatorCalls;
        recordingIndicator = position;
    }

    void loadIgnoredCustomPackets() override { ++loadIgnoredCustomPacketsCalls; }

    ports::EditorLayoutPreferences            editorLayout;
    configuration::RecordingIndicatorPosition recordingIndicator{configuration::RecordingIndicatorPosition::TopRight};
    int                                       loadEditorLayoutCalls{0};
    int                                       saveEditorLayoutCalls{0};
    int                                       loadRecordingIndicatorCalls{0};
    int                                       saveRecordingIndicatorCalls{0};
    int                                       loadIgnoredCustomPacketsCalls{0};
};

} // namespace playback::testing::fakes
