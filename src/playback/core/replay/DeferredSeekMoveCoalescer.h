#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace playback::core::replay {

// Coalesces EntityMoveSample entries during bulk seek catch-up so each
// actorUniqueId retains only its latest pose while preserving first-seen order.
class DeferredSeekMoveCoalescer {
public:
    void recordMove(core::format::EntityMoveSample const& sample);
    void recordMoves(std::span<core::format::EntityMoveSample const> samples);
    void removeActor(int64_t actorUniqueId) noexcept { erase(actorUniqueId); }

    [[nodiscard]] std::vector<core::format::EntityMoveSample>   takeLatestMoves();
    [[nodiscard]] std::optional<core::format::EntityMoveSample> takeEntityMove(int64_t actorUniqueId);
    bool                                                        erase(int64_t actorUniqueId) noexcept;
    [[nodiscard]] bool                                          empty() const noexcept;
    [[nodiscard]] std::size_t                                 size() const noexcept;
    void                                                      clear() noexcept;

private:
    std::unordered_map<int64_t, core::format::EntityMoveSample> mLatestByActor;
    std::vector<int64_t>                                        mOrder;
};

} // namespace playback::core::replay
