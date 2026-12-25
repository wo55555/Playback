#pragma once

#include "playback/state/editing/models/EditorStateExt.h"

#include <memory>

namespace playback::audio::external {

class ExternalAudioPreview {
public:
    ExternalAudioPreview();
    ~ExternalAudioPreview();

    static ExternalAudioPreview& instance();
    void                         startup();
    void                         shutdown();
    void                         stop();
    void                         update(
                                state::editing::model::EditorStateExt const& project,
                                long double                                  replayTick,
                                bool                                         playing,
                                bool                                         seeking,
                                bool                                         exporting,
                                float                                        masterVolume,
                                bool                                         masterMuted
                            );

private:
    class Impl;
    std::unique_ptr<Impl> mImpl;
};

void updatePreview(
    state::editing::model::EditorStateExt const& project,
    long double                                  replayTick,
    bool                                         playing,
    bool                                         seeking,
    bool                                         exporting,
    float                                        masterVolume,
    bool                                         masterMuted
);

void stopPreview();

void startupPreview();

void shutdownPreview();

} // namespace playback::audio::external
