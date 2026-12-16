#include "playback/platform/windows/replay/WindowsNativeObserverCamera.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"

#include "mc/world/actor/player/Player.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/phys/HitResult.h"
#include "mc/world/phys/HitResultType.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace playback::platform::windows::replay {

std::optional<std::array<int, 3>> WindowsNativeObserverCamera::pickBlock(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) const {
    if (!isOnClientThread()) return std::nullopt;
    if (!mContext.joined.load(std::memory_order_acquire)
        || mContext.dimensionTransitionPending.load(std::memory_order_acquire)
        || mContext.cleanupPending.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    if (!std::isfinite(maxDistance) || maxDistance <= 0.0f) return std::nullopt;
    for (float value : origin) {
        if (!std::isfinite(value)) return std::nullopt;
    }
    auto const [dx, dy, dz] = direction;
    float const lenSq       = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(lenSq)) return std::nullopt;
    float const len = std::sqrt(lenSq);
    if (len <= 1e-5f) return std::nullopt;
    ::Vec3 const dir{dx / len, dy / len, dz / len};

    auto* player = mContext.refreshReplayPlayerAndDimension();
    if (!player) return std::nullopt;
    auto& region = player->getDimensionBlockSource();
    // A single long ray can end in unloaded chunks and miss nearby terrain.
    constexpr float Segment = 16.0f;
    for (float from = 0.0f; from < maxDistance;) {
        float const to = std::min(maxDistance, from + Segment);
        if (to <= from) break;
        ::Vec3 const start{origin[0] + dir.x * from, origin[1] + dir.y * from, origin[2] + dir.z * from};
        ::Vec3 const end{origin[0] + dir.x * to, origin[1] + dir.y * to, origin[2] + dir.z * to};
        auto const   hit = region.clip(
            start,
            end,
            false,
            ShapeType::Outline,
            static_cast<int>(Segment) + 1,
            false,
            false,
            nullptr,
            [](BlockSource const&, Block const&, bool) { return true; },
            false
        );
        if (hit.mType == HitResultType::Tile) return std::array<int, 3>{hit.mBlock.x, hit.mBlock.y, hit.mBlock.z};
        from = to;
    }
    return std::nullopt;
}

uint64_t WindowsNativeObserverCamera::requestBlockPick(
    std::array<float, 3> const& origin,
    std::array<float, 3> const& direction,
    float                       maxDistance
) {
    std::scoped_lock lock(mBlockPickMutex);
    uint64_t const   token = mNextBlockPickToken++;
    if (mNextBlockPickToken == 0) ++mNextBlockPickToken;
    mPendingBlockPick = PendingBlockPickRequest{token, origin, direction, maxDistance};
    return token;
}

ports::BlockPickResult WindowsNativeObserverCamera::pollBlockPick(uint64_t token) const {
    if (token == 0) return {};
    std::scoped_lock lock(mBlockPickMutex);
    if (mCompletedBlockPick && mCompletedBlockPick->token == token) {
        if (mCompletedBlockPick->block) return {ports::BlockPickState::Hit, *mCompletedBlockPick->block};
        return {ports::BlockPickState::Miss};
    }
    if (mPendingBlockPick && mPendingBlockPick->token == token) return {ports::BlockPickState::Pending};
    return {}; // The port represents expired tokens as Idle.
}

ports::BlockPickResult WindowsNativeObserverCamera::pollBlockPickPort(uint64_t requestId) const {
    return pollBlockPick(requestId);
}

void WindowsNativeObserverCamera::processPendingBlockPicks() {
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    PendingBlockPickRequest request;
    uint64_t                generation;
    {
        std::scoped_lock lock(mBlockPickMutex);
        if (!mPendingBlockPick) return;
        generation = mBlockPickGeneration;
        // Keep only the token visible to pollers while the client thread casts the ray.
        request = std::exchange(*mPendingBlockPick, PendingBlockPickRequest{mPendingBlockPick->token});
    }
    auto const       block = pickBlock(request.origin, request.direction, request.maxDistance);
    std::scoped_lock lock(mBlockPickMutex);
    if (generation != mBlockPickGeneration) return;
    if (mPendingBlockPick && mPendingBlockPick->token == request.token) mPendingBlockPick.reset();
    mCompletedBlockPick = CompletedBlockPick{request.token, block};
}

} // namespace playback::platform::windows::replay
