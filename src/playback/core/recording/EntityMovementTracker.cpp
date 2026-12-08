#include "playback/core/recording/EntityMovementTracker.h"

#include <cstring>
#include <utility>

namespace playback::core::recording {

namespace {

[[nodiscard]] bool bitwiseEqual(float a, float b) noexcept { return std::memcmp(&a, &b, sizeof(float)) == 0; }

[[nodiscard]] bool
sameMovementState(core::format::EntityMoveSample const& lhs, core::format::EntityMoveSample const& rhs) noexcept {
    return bitwiseEqual(lhs.x, rhs.x) && bitwiseEqual(lhs.y, rhs.y) && bitwiseEqual(lhs.z, rhs.z)
        && bitwiseEqual(lhs.pitch, rhs.pitch) && bitwiseEqual(lhs.yaw, rhs.yaw)
        && bitwiseEqual(lhs.headYaw, rhs.headYaw) && bitwiseEqual(lhs.bodyYaw, rhs.bodyYaw)
        && lhs.onGround == rhs.onGround;
}

} // namespace

std::vector<core::format::EntityMoveSample>
EntityMovementTracker::filterChanged(std::span<core::format::EntityMoveSample const> samples) {
    std::vector<core::format::EntityMoveSample>                 changed;
    std::unordered_map<int64_t, core::format::EntityMoveSample> nextSamples;
    nextSamples.reserve(samples.size());

    for (auto const& sample : samples) {
        if (auto const currentIt = nextSamples.find(sample.actorUniqueId); currentIt != nextSamples.end()) {
            if (!sameMovementState(currentIt->second, sample)) {
                changed.push_back(sample);
                currentIt->second = sample;
            }
            continue;
        }

        auto const lastIt = mLastSamples.find(sample.actorUniqueId);
        if (lastIt == mLastSamples.end() || !sameMovementState(lastIt->second, sample)) {
            changed.push_back(sample);
        }
        nextSamples.emplace(sample.actorUniqueId, sample);
    }

    mLastSamples = std::move(nextSamples);
    return changed;
}

void EntityMovementTracker::clear() { mLastSamples.clear(); }

} // namespace playback::core::recording
