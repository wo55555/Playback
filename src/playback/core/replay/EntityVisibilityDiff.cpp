#include "playback/core/replay/EntityVisibilityDiff.h"

#include <charconv>
#include <system_error>
#include <utility>

namespace playback::core::replay {

namespace {

[[nodiscard]] std::optional<int64_t>
resolveKey(std::string_view key, EntityVisibilityDiff::SubjectIdResolver const& resolveSubject) {
    // Bare decimal ids are accepted alongside the "entity:" choice form.
    if (!key.empty() && (key.front() == '-' || (key.front() >= '0' && key.front() <= '9'))) {
        int64_t value{};
        auto const [end, error] = std::from_chars(key.data(), key.data() + key.size(), value);
        if (error == std::errc{} && end == key.data() + key.size()) return value;
    }
    if (!resolveSubject) return std::nullopt;
    return resolveSubject(key);
}

} // namespace

std::optional<EntityVisibilityState> EntityVisibilityDiff::computeUpdate(
    state::editing::model::SceneVisibility const& visibility,
    std::size_t                                   subjectGeneration,
    SubjectIdResolver const&                      resolveSubject
) {
    if (mPushed && mVisibility && *mVisibility == visibility && mSubjectGeneration == subjectGeneration) {
        return std::nullopt;
    }

    EntityVisibilityState next;
    next.hidePlayers       = visibility.hidePlayers;
    next.hideSpectators    = visibility.hideSpectators;
    next.hideHostileMobs   = visibility.hideHostileMobs;
    next.hidePassiveMobs   = visibility.hidePassiveMobs;
    next.hideItemDrops     = visibility.hideItemDrops;
    next.hideXpOrbs        = visibility.hideXpOrbs;
    next.hideProjectiles   = visibility.hideProjectiles;
    next.hideOtherEntities = visibility.hideOtherEntities;
    next.hideParticles     = visibility.hideParticles;

    for (auto const& key : visibility.hiddenEntities) {
        if (auto const raw = resolveKey(key, resolveSubject)) {
            next.hiddenUniqueIds.insert(*raw);
        }
    }

    mVisibility        = visibility;
    mSubjectGeneration = subjectGeneration;
    if (mPushed && *mPushed == next) {
        return std::nullopt;
    }

    mPushed = next;
    return next;
}

void EntityVisibilityDiff::invalidate() noexcept {
    mVisibility.reset();
    mPushed.reset();
    mSubjectGeneration = 0;
}

} // namespace playback::core::replay
