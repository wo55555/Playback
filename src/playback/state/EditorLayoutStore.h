#pragma once

#include "playback/configuration/Config.h"
#include "playback/ports/IPreferencesStore.h"

#include <mutex>

namespace playback::state {

class FilePreferencesStore final : public ports::IPreferencesStore {
public:
    [[nodiscard]] ports::EditorLayoutPreferences loadEditorLayout() override;
    void                                         saveEditorLayout(ports::EditorLayoutPreferences const& prefs) override;
    [[nodiscard]] configuration::RecordingIndicatorPosition loadRecordingIndicator() override;
    void saveRecordingIndicator(configuration::RecordingIndicatorPosition position) override;
    [[nodiscard]] ports::ReplayPreferences loadReplayPreferences() override;
    void                                   saveReplayPreferences(ports::ReplayPreferences const& prefs) override;

private:
    std::mutex mMutex;
};

} // namespace playback::state
