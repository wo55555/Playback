#include "EntityVisibilitySync.h"

#include "playback/replay/ReplaySession.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include <string>
#include <string_view>
#include <utility>

namespace playback::replay {

void EntityVisibilitySync::apply(
    ReplaySession const&                          session,
    state::editing::model::SceneVisibility const& visibility,
    size_t                                        subjectGeneration
) {
    auto update = mDiff.computeUpdate(visibility, subjectGeneration, [&session](std::string_view key) {
        return session.resolveReplaySubjectRawId(std::string(key));
    });
    if (!update) return;

    visuals::setEntityVisibility(std::move(*update));
}

void EntityVisibilitySync::invalidate() noexcept { mDiff.invalidate(); }

void EntityVisibilitySync::clear() {
    invalidate();
    visuals::clearEntityVisibility();
}

} // namespace playback::replay
