#pragma once

#include "playback/configuration/Config.h"
#include "playback/ports/IPreferencesStore.h"

namespace playback::state {

void loadIgnoredCustomPacketsPreference();

void loadRecordingIndicatorPreference();

void saveRecordingIndicatorPreference(configuration::RecordingIndicatorPosition position);

[[nodiscard]] ports::EditorLayoutPreferences loadEditorLayoutPreferences();

void saveEditorLayoutPreferences(ports::EditorLayoutPreferences const& prefs);

void saveEditorLayoutPreferences();

class FilePreferencesStore final : public ports::IPreferencesStore {
public:
    [[nodiscard]] ports::EditorLayoutPreferences loadEditorLayout() override;
    void saveEditorLayout(ports::EditorLayoutPreferences const& prefs) override;
    [[nodiscard]] configuration::RecordingIndicatorPosition loadRecordingIndicator() override;
    void saveRecordingIndicator(configuration::RecordingIndicatorPosition position) override;
    void loadIgnoredCustomPackets() override;
};

} // namespace playback::state
