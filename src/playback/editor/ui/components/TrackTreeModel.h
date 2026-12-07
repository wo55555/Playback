#pragma once

#include "playback/state/editing/models/CameraEntity.h"

#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace playback::state::editing::model {
struct EditorStateExt;
}

namespace playback::editor::ui {

enum class TrackRowKind : uint8_t { Camera, Speed, Freeze, Timelapse, TimeOfDay, Weather, Audio };

struct TrackTreeRow {
    TrackRowKind kind{TrackRowKind::Camera};
    std::string  id;
    std::string  name;
    std::string  cameraId;
    int          cameraIndex{-1};
    float        height{};
    bool         locked{};
    bool         enabled{true};
    bool         muted{false};
};

class TrackTreeModel {
public:
    void                                           setSearch(std::string_view query);
    void                                           rebuild(state::editing::model::EditorStateExt const& state, float rowHeightOverride = 0.0f);
    [[nodiscard]] std::vector<TrackTreeRow> const& rows() const;

private:
    std::string               mSearch;
    std::vector<TrackTreeRow> mRows;
};

} // namespace playback::editor::ui
