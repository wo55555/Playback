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

    [[nodiscard]] ports::ReplayPreferences loadReplayPreferences() override {
        ++loadReplayPreferencesCalls;
        return replayPreferences;
    }

    void saveReplayPreferences(ports::ReplayPreferences const& prefs) override {
        ++saveReplayPreferencesCalls;
        replayPreferences = prefs;
    }

    ports::EditorLayoutPreferences            editorLayout;
    configuration::RecordingIndicatorPosition recordingIndicator{configuration::RecordingIndicatorPosition::TopRight};
    ports::ReplayPreferences                  replayPreferences;
    int                                       loadEditorLayoutCalls{0};
    int                                       saveEditorLayoutCalls{0};
    int                                       loadRecordingIndicatorCalls{0};
    int                                       saveRecordingIndicatorCalls{0};
    int                                       loadReplayPreferencesCalls{0};
    int                                       saveReplayPreferencesCalls{0};
};

} // namespace playback::testing::fakes
