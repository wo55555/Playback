#pragma once

#include "playback/core/model/BlockOverride.h"
#include "CameraEntity.h"
#include "SceneVisibility.h"
#include "Track.h"

#include <string>
#include <vector>

namespace playback::state::editing::model {

using playback::core::model::BlockOverrideEntry;
using playback::core::model::BlockOverrideSet;

struct Scene {
    std::string id;
    std::string name;

    std::vector<CameraEntity> cameras;
    std::vector<Marker>       markers;
    SpeedTrack                speedTrack;
    FreezeTrack               freezeTrack;
    TimelapseTrack            timelapseTrack;
    TimeOfDayTrack            timeOfDayTrack;
    WeatherTrack              weatherTrack;
    bool                      daytimeOverrideEnabled{false};
    int                       daytimeOverrideTicks{6000};
    WeatherOverride           weatherOverride{WeatherOverride::Recorded};
    SkyMode                   skyMode{SkyMode::Vanilla};
    int                       skyColor{DefaultSkyColor};
    SceneVisibility           visibility;
    BlockOverrideSet          blockOverrides;
    std::vector<AudioTrack>   audioTracks;

    int exportInTick{-1};
    int exportOutTick{-1};
};

struct EditorStateExt {
    std::string projectName;
    std::string projectPath;

    int   currentTick{};
    int   totalTicks{};
    bool  playing{};
    float playbackSpeed{1.0f};

    std::vector<Scene> scenes;
    std::string        activeSceneId;

    // Live working copy of the active scene.
    std::vector<CameraEntity> cameras;
    std::vector<Marker>       markers;
    SpeedTrack                speedTrack;
    FreezeTrack               freezeTrack;
    TimelapseTrack            timelapseTrack;
    TimeOfDayTrack            timeOfDayTrack;
    WeatherTrack              weatherTrack;
    bool                      daytimeOverrideEnabled{false};
    int                       daytimeOverrideTicks{6000};
    WeatherOverride           weatherOverride{WeatherOverride::Recorded};
    SkyMode                   skyMode{SkyMode::Vanilla};
    int                       skyColor{DefaultSkyColor};
    SceneVisibility           visibility;
    BlockOverrideSet          blockOverrides;
    std::vector<AudioTrack>   audioTracks;
    int                       exportInTick{-1};
    int                       exportOutTick{-1};

    std::vector<Transition> transitions;

    float  fps{60.0f};
    size_t memoryUsageBytes{};
};

} // namespace playback::state::editing::model
