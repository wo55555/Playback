#include "playback/core/replay/DeferredSeekMoveCoalescer.h"

#include <utility>

namespace playback::core::replay {

void DeferredSeekMoveCoalescer::recordMove(core::format::EntityMoveSample const& sample) {
    auto [it, inserted] = mLatestByActor.try_emplace(sample.actorUniqueId, sample);
    if (inserted) {
        mOrder.push_back(sample.actorUniqueId);
    } else {
        it->second = sample;
    }
}

void DeferredSeekMoveCoalescer::recordMoves(std::span<core::format::EntityMoveSample const> samples) {
    for (auto const& sample : samples) {
        recordMove(sample);
    }
}

std::vector<core::format::EntityMoveSample> DeferredSeekMoveCoalescer::takeLatestMoves() {
    std::vector<core::format::EntityMoveSample> result;
    result.reserve(mOrder.size());
    for (int64_t const actorId : mOrder) {
        auto const it = mLatestByActor.find(actorId);
        if (it != mLatestByActor.end()) {
            result.push_back(std::move(it->second));
        }
    }
    clear();
    return result;
}

bool DeferredSeekMoveCoalescer::empty() const noexcept { return mLatestByActor.empty(); }

std::size_t DeferredSeekMoveCoalescer::size() const noexcept { return mLatestByActor.size(); }

void DeferredSeekMoveCoalescer::clear() noexcept {
    mLatestByActor.clear();
    mOrder.clear();
}

} // namespace playback::core::replay
