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

    visuals::EntityVisibilitySnapshot snapshot;
    snapshot.hiddenUniqueIds   = std::move(update->hiddenUniqueIds);
    snapshot.hidePlayers       = update->hidePlayers;
    snapshot.hideSpectators    = update->hideSpectators;
    snapshot.hideHostileMobs   = update->hideHostileMobs;
    snapshot.hidePassiveMobs   = update->hidePassiveMobs;
    snapshot.hideItemDrops     = update->hideItemDrops;
    snapshot.hideXpOrbs        = update->hideXpOrbs;
    snapshot.hideProjectiles   = update->hideProjectiles;
    snapshot.hideOtherEntities = update->hideOtherEntities;
    snapshot.hideParticles     = update->hideParticles;
    visuals::setEntityVisibility(std::move(snapshot));
}

void EntityVisibilitySync::invalidate() noexcept { mDiff.invalidate(); }

void EntityVisibilitySync::clear() {
    invalidate();
    visuals::clearEntityVisibility();
}

} // namespace playback::replay
