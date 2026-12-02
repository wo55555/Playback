#pragma once

#include "mc/network/packet/SubChunkPacket.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#if PLAYBACK_MC_CODE != 2620
#include "mc/world/level/BlockSourceListener.h"
#endif
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#if PLAYBACK_MC_CODE == 2610
#include "mc/world/level/chunk/SubChunkStorage.h"
#endif

#if PLAYBACK_MC_CODE == 2660
#include "ll/api/memory/Signature.h"
#include "mc/world/level/block/actor/BlockActor.h"

#include <memory>
#include <mutex>
#include <vector>
#endif

#include <cstddef>

namespace playback::game::compat {

template <class EntryT>
[[nodiscard]] inline bool isSerializedSubChunkEmpty(EntryT const& entry) {
    auto const& serialized = *entry.mSerializedSubChunk;
    if constexpr (requires { serialized.has_value(); }) {
        return !serialized.has_value() || serialized->empty();
    } else {
        return serialized.empty();
    }
}

inline void clearBlockEntitiesInSubChunk(::LevelChunk& chunk, short absY, ::BlockSource& region) {
#if PLAYBACK_MC_CODE == 2660
    int const                                  minY = static_cast<int>(absY) * 16;
    int const                                  maxY = minY + 15;
    std::vector<std::shared_ptr<::BlockActor>> removedBlockEntities;
    {
        std::lock_guard lock(*chunk.mBlockEntityAccessLock);
        auto const&     blockEntities = chunk.mBlockEntities->mMap.get();
        if (!blockEntities.empty()) {
            ::BlockPos const        chunkMin = *chunk.mMin;
            std::vector<::BlockPos> positions;
            for (auto const& [localPos, actor] : blockEntities) {
                ::BlockPos const worldPos = actor ? actor->getPosition()
                                                  : ::BlockPos{
                                                        chunkMin.x + static_cast<int>(localPos.x),
                                                        chunkMin.y + static_cast<int>(localPos.y.mVal),
                                                        chunkMin.z + static_cast<int>(localPos.z),
                                                    };
                if (worldPos.y >= minY && worldPos.y <= maxY) {
                    positions.emplace_back(worldPos);
                }
            }
            removedBlockEntities.reserve(positions.size());
            for (auto const& pos : positions) {
                if (auto removed = chunk.removeBlockEntity(pos)) {
                    removedBlockEntities.emplace_back(std::move(removed));
                }
            }
        }
    }
    for (auto const& removed : removedBlockEntities) {
        if (removed) {
            removed->onRemoved(region);
        }
    }
#else
    chunk.clearBlockEntitiesInSubChunk(static_cast<schar>(absY), nullptr, &region);
#endif
}

[[nodiscard]] inline bool subChunkNeedsAirReset(::SubChunk const& sc, ::Block const& airBlock) {
#if PLAYBACK_MC_CODE == 2610
    auto const* extraLayer = sc.mBlocksReadPtr[static_cast<std::size_t>(::SubChunk::BlockLayer::Extra)];
    return !sc.isUniform(airBlock) || (extraLayer && !extraLayer->isUniform(airBlock));
#elif PLAYBACK_MC_CODE == 2620
    return !sc.isUniform(airBlock) || !sc.isReadPtrEmpty(::SubChunk::BlockLayer::Extra);
#elif PLAYBACK_MC_CODE == 2640
    return !sc.isUniform(airBlock);
#else
    return sc.mBlocksReadPtr[0] == nullptr || !sc.isUniform(airBlock) || sc.mBlocksReadPtr[1] != nullptr;
#endif
}

inline void resetSubChunkToAir(::SubChunk* sc, ::Block const* airBlock) {
    if (!sc || !airBlock) return;
#if PLAYBACK_MC_CODE == 2660
    using ll::memory_literals::operator""_sig;
    using SubChunkResetFn                = void (*)(::SubChunk*, ::Block const*, bool, bool);
    static SubChunkResetFn const resetFn = reinterpret_cast<SubChunkResetFn>(
        "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 44 89 CB 44 89 C7"_sig
            .resolve(true)
    );
    if (resetFn != nullptr) {
        resetFn(sc, airBlock, true, false);
    } else {
        sc->setBlocksToUniform(*airBlock, true, false);
    }
    sc->mHashDirty = true;
#else
    sc->reset(airBlock, true, false);
#endif
}

inline void touchSubChunkDirtyTicks(::SubChunk& sc) {
#if PLAYBACK_MC_CODE == 2620
    sc.mDirtyTicksCounter->touch();
#else
    auto& dt = *sc.mDirtyTicksCounter;
    if (dt.totalTime < 0) dt.totalTime = 0;
    dt.lastChange = dt.totalTime;
#endif
}

inline void fireBlockSourceAreaChanged(::BlockSource& region, ::BlockPos const& minPos, ::BlockPos const& maxPos) {
#if PLAYBACK_MC_CODE == 2620
    region.fireAreaChanged(minPos, maxPos);
#else
    for (auto* listener : *region.mListeners) {
        if (listener) {
            listener->onAreaChanged(region, minPos, maxPos);
        }
    }
#endif
}

} // namespace playback::game::compat
