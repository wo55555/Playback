#pragma once

#include "playback/state/editing/models/SceneVisibility.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include <cstddef>
#include <optional>

namespace playback::replay {

class ReplaySession;

// Resolves a scene's visibility settings to actor ids and pushes them to the renderer only when they change.
class EntityVisibilitySync {
public:
    // `subjectGeneration` changes whenever the replay's player list does. Keys that do not resolve yet are skipped
    // and retried when it changes.
    void apply(
        ReplaySession const&                          session,
        state::editing::model::SceneVisibility const& visibility,
        size_t                                        subjectGeneration
    );

    // Forgets the last push so the next apply resolves and pushes again.
    void invalidate() noexcept;

    void clear();

private:
    std::optional<state::editing::model::SceneVisibility> mVisibility;
    std::optional<visuals::EntityVisibilitySnapshot>      mPushed;
    size_t                                                mSubjectGeneration{};
};

} // namespace playback::replay
