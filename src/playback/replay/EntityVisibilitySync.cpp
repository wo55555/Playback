#include "EntityVisibilitySync.h"

#include "playback/replay/ReplaySession.h"

#include <charconv>
#include <utility>

namespace playback::replay {
namespace {

std::optional<int64_t> resolveKey(ReplaySession const& session, std::string const& key) {
    // Bare decimal ids are accepted alongside the "entity:" choice form.
    if (!key.empty() && (key.front() == '-' || (key.front() >= '0' && key.front() <= '9'))) {
        int64_t value{};
        auto const [end, error] = std::from_chars(key.data(), key.data() + key.size(), value);
        if (error == std::errc{} && end == key.data() + key.size()) return value;
    }
    return session.resolveReplaySubjectRawId(key);
}

bool sameSnapshot(visuals::EntityVisibilitySnapshot const& a, visuals::EntityVisibilitySnapshot const& b) {
    return a.hiddenUniqueIds == b.hiddenUniqueIds && a.hidePlayers == b.hidePlayers
        && a.hideSpectators == b.hideSpectators && a.hideHostileMobs == b.hideHostileMobs
        && a.hidePassiveMobs == b.hidePassiveMobs && a.hideItemDrops == b.hideItemDrops && a.hideXpOrbs == b.hideXpOrbs
        && a.hideProjectiles == b.hideProjectiles && a.hideOtherEntities == b.hideOtherEntities
        && a.hideParticles == b.hideParticles;
}

} // namespace

void EntityVisibilitySync::apply(
    ReplaySession const&                          session,
    state::editing::model::SceneVisibility const& visibility,
    size_t                                        subjectGeneration
) {
    if (mPushed && mVisibility && *mVisibility == visibility && mSubjectGeneration == subjectGeneration) return;

    visuals::EntityVisibilitySnapshot snapshot;
    snapshot.hidePlayers       = visibility.hidePlayers;
    snapshot.hideSpectators    = visibility.hideSpectators;
    snapshot.hideHostileMobs   = visibility.hideHostileMobs;
    snapshot.hidePassiveMobs   = visibility.hidePassiveMobs;
    snapshot.hideItemDrops     = visibility.hideItemDrops;
    snapshot.hideXpOrbs        = visibility.hideXpOrbs;
    snapshot.hideProjectiles   = visibility.hideProjectiles;
    snapshot.hideOtherEntities = visibility.hideOtherEntities;
    snapshot.hideParticles     = visibility.hideParticles;
    for (auto const& key : visibility.hiddenEntities) {
        if (auto const raw = resolveKey(session, key)) snapshot.hiddenUniqueIds.insert(*raw);
    }

    mVisibility        = visibility;
    mSubjectGeneration = subjectGeneration;
    if (mPushed && sameSnapshot(*mPushed, snapshot)) return;

    mPushed = snapshot;
    visuals::setEntityVisibility(std::move(snapshot));
}

void EntityVisibilitySync::invalidate() noexcept {
    mVisibility.reset();
    mPushed.reset();
}

void EntityVisibilitySync::clear() {
    invalidate();
    visuals::clearEntityVisibility();
}

} // namespace playback::replay
