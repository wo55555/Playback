#pragma once

#include "playback/configuration/PreferencesStore.h"

#include <mutex>

namespace playback::state {

class FilePreferencesStore final {
public:
    [[nodiscard]] configuration::EditorLayoutPreferences loadEditorLayout();
    void saveEditorLayout(configuration::EditorLayoutPreferences const& prefs);
    [[nodiscard]] configuration::RecordingIndicatorPosition loadRecordingIndicator();
    void saveRecordingIndicator(configuration::RecordingIndicatorPosition position);
    [[nodiscard]] configuration::ReplayPreferences loadReplayPreferences();
    void                                           saveReplayPreferences(configuration::ReplayPreferences const& prefs);

private:
    std::mutex mMutex;
};

} // namespace playback::state
