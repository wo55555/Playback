#include "playback/platform/windows/replay/WindowsNativeChunkInjection.h"

#include "playback/platform/windows/game/compat/SubChunkCompat.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/ports/PortLogger.h"

#include "mc/client/game/IClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/util/VarIntDataInput.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/SubChunkPos.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <exception>
#include <unordered_set>
#include <utility>

namespace playback::platform::windows::replay {

WindowsNativeChunkInjection::ApplyResult
WindowsNativeChunkInjection::applyRequestModeLevelChunkDirect(std::string_view payload) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    if (!packet) return ApplyResult::Failed;

    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return ApplyResult::Failed;
    return applyRequestModeLevelChunkData(static_cast<LevelChunkPacket const&>(*packet));
}

WindowsNativeChunkInjection::ApplyResult WindowsNativeChunkInjection::applySubChunkDirect(std::string_view payload) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!packet) return ApplyResult::Failed;

    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return ApplyResult::Failed;
    return applySubChunkData(static_cast<SubChunkPacket const&>(*packet));
}

WindowsNativeChunkInjection::ApplyResult
WindowsNativeChunkInjection::applyRequestModeLevelChunkData(LevelChunkPacket const& levelChunk) {
    auto const* replayDimension = mContext.replayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return ApplyResult::Failed;

    auto const needsSubchunks = [](auto const& packet) {
        if constexpr (requires { packet.mClientNeedsToRequestSubchunks; }) {
            return static_cast<bool>(packet.mClientNeedsToRequestSubchunks);
        } else {
            return packet.mClientRequestSubChunkLimit->has_value();
        }
    };
    if (static_cast<bool>(levelChunk.mCacheEnabled) || !needsSubchunks(levelChunk)
        || static_cast<DimensionType const&>(levelChunk.mDimensionId) != replayDimension->getDimensionId()) {
        return ApplyResult::Failed;
    }

    auto const  key   = columnKey(levelChunk);
    auto const& pos   = key.pos;
    auto        chunk = replayDimension->mChunkSource->getExistingChunk(pos);
    if (!chunk || chunk->mIsEmptyClientChunk
        || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return ApplyResult::Failed;
    }

    try {
        ReadOnlyBinaryStream levelStream(*levelChunk.mSerializedChunk, false);
        VarIntDataInput      levelInput(levelStream);
        chunk->deserializeBiomes(levelInput, true);
        chunk->deserializeBorderBlocks(levelInput);
        if (!levelStream.ensureReadCompleted()) return ApplyResult::Failed;
    } catch (std::exception const& exception) {
        ports::portLogger()
            .error("Unable to apply replay LevelChunk data directly at ({}, {}): {}", pos.x, pos.z, exception.what());
        return ApplyResult::Failed;
    } catch (...) {
        ports::portLogger().error("Unable to apply replay LevelChunk data directly at ({}, {})", pos.x, pos.z);
        return ApplyResult::Failed;
    }

    // Publish completion with the exact chunk we updated. The displaced handle dies after unlocking.
    {
        std::scoped_lock lock(mMutex);
        mRetainedChunks[key].swap(chunk);
        mCompletionReceipts.push_back(
            CompletionReceipt{
                key.dimensionId,
                {pos.x, pos.z},
                true
        }
        );
    }
    return ApplyResult::Applied;
}

WindowsNativeChunkInjection::ApplyResult
WindowsNativeChunkInjection::applySubChunkData(SubChunkPacket const& subChunk) {
    LegacyClientNetworkHandler* networkHandler;
    {
        std::scoped_lock lock(mContext.stateMutex);
        networkHandler = mContext.networkHandler;
    }
    if (!networkHandler) return ApplyResult::Failed;
    auto*       localPlayer     = static_cast<LocalPlayer*>(mContext.refreshReplayPlayerAndDimension());
    auto const* replayDimension = mContext.replayDimension.load(std::memory_order_acquire);
    if (!localPlayer || !replayDimension) return ApplyResult::Failed;
    if (static_cast<bool>(subChunk.mCacheEnabled)
        || static_cast<DimensionType const&>(subChunk.mDimensionType) != replayDimension->getDimensionId()) {
        return ApplyResult::Failed;
    }

    using Result           = SubChunkPacket::SubChunkRequestResult;
    auto const  successful = [](Result result) { return result == Result::Success || result == Result::SuccessAllAir; };
    auto&       chunkSource = *replayDimension->mChunkSource;
    auto const& center      = *subChunk.mCenterPos;
    auto const  subChunkPos = [&center](SubChunkPacket::SubChunkPacketData const& entry) {
        auto const& offset = *entry.mSubChunkPosOffset;
        return SubChunkPos{
            center.x + static_cast<int>(offset.mX),
            center.y + static_cast<int>(offset.mY),
            center.z + static_cast<int>(offset.mZ),
        };
    };
    auto const loadedSubChunk = [](std::shared_ptr<LevelChunk> const& chunk, short absY) -> SubChunk* {
        return chunk && !chunk->mIsEmptyClientChunk
                    && chunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded
                 ? chunk->getSubChunk(absY)
                 : nullptr;
    };

    // Preflight the whole packet: overwriting an in-flight response would leave the SDK waiting for a retry.
    for (auto const& entry : *subChunk.mSubChunkData) {
        if (!successful(static_cast<Result const&>(entry.mResult))) continue;
        auto const      scPos = subChunkPos(entry);
        auto const      chunk = chunkSource.getExistingChunk(ChunkPos{scPos.x, scPos.z});
        SubChunk const* sc    = loadedSubChunk(chunk, static_cast<short>(scPos.y));
        if (!sc) continue;
        switch (static_cast<SubChunk::SubChunkState>(sc->mSubChunkState)) {
        case SubChunk::SubChunkState::ReceivedResponseFromServer:
        case SubChunk::SubChunkState::ProcessingSubChunk:
        case SubChunk::SubChunkState::WaitingForCacheResponse:
        case SubChunk::SubChunkState::ProcessedSubChunk:
            return ApplyResult::TargetBusy;
        default:
            break;
        }
    }

    try {
        auto&                     region = replayDimension->getBlockSourceFromMainChunkSource();
        static HashedString const airName{"minecraft:air"};
        auto const                airRef   = Block::tryGetFromRegistry(airName);
        Block const*              airBlock = airRef ? &*airRef : nullptr;
        std::vector<std::pair<std::shared_ptr<LevelChunk>, SubChunkPos>> dirtyAirSubChunks;
        std::unordered_set<ChunkPos>                                     dirtyChunkPos;
        std::vector<std::shared_ptr<LevelChunk>>                         dirtyChunks;
        dirtyAirSubChunks.reserve(subChunk.mSubChunkData->size());

        localPlayer->getLevel().notifySubChunkRequestManager(subChunk);
        for (auto const& entry : *subChunk.mSubChunkData) {
            auto const result = static_cast<Result const&>(entry.mResult);
            if (!successful(result)) continue;

            SubChunkPos const scPos = subChunkPos(entry);
            ChunkPos const    chunkPos{scPos.x, scPos.z};
            short const       absY  = static_cast<short>(scPos.y);
            auto              chunk = chunkSource.getExistingChunk(chunkPos);
            SubChunk*         sc    = loadedSubChunk(chunk, absY);
            if (chunk && sc && result == Result::SuccessAllAir && game::compat::isSerializedSubChunkEmpty(entry)
                && airBlock) {
                game::compat::clearBlockEntitiesInSubChunk(*chunk, absY, region);
                if (game::compat::subChunkNeedsAirReset(*sc, *airBlock)) {
                    game::compat::resetSubChunkToAir(sc, airBlock);
                    sc->mSubChunkState = SubChunk::SubChunkState::RequestFinished;
                    game::compat::touchSubChunkDirtyTicks(*sc);
                    sc->mRenderChunkTrackingVersionNumber =
                        static_cast<uchar>(static_cast<uchar>(sc->mRenderChunkTrackingVersionNumber) + 1);
                    if (dirtyChunkPos.emplace(chunkPos).second) {
                        dirtyChunks.emplace_back(chunk);
                    }
                    dirtyAirSubChunks.emplace_back(std::move(chunk), scPos);
                }
                continue;
            }

            if (chunk && sc) {
                game::compat::clearBlockEntitiesInSubChunk(*chunk, absY, region);
                if (result == Result::SuccessAllAir && airBlock) {
                    game::compat::resetSubChunkToAir(sc, airBlock);
                }
                auto const state = static_cast<SubChunk::SubChunkState>(sc->mSubChunkState);
                if (state == SubChunk::SubChunkState::Normal || state == SubChunk::SubChunkState::RequestFinished) {
                    sc->mSubChunkState = SubChunk::SubChunkState::NeedsRequest;
                }
                if (dirtyChunkPos.emplace(chunkPos).second) {
                    dirtyChunks.emplace_back(std::move(chunk));
                }
            }

            networkHandler->_handleSubChunkData(networkHandler->mServerGuid.get(), subChunk, entry, localPlayer, true);
        }

        for (auto const& chunk : dirtyChunks) {
            chunk->recomputeHeightMap(false);
        }
        auto&                                  level = localPlayer->getLevel();
        StackRefResult<RenderChunkCoordinator> coordinator{};
        if (!dirtyAirSubChunks.empty()) {
            if (auto* client = mContext.clientInstance()) {
                if (auto* renderer = client->getLevelRenderer()) {
                    coordinator = renderer->getRenderChunkCoordinator(replayDimension->getDimensionId());
                }
            }
        }
        for (auto const& [chunk, scPos] : dirtyAirSubChunks) {
            level.onSubChunkLoaded(chunkSource, *chunk, static_cast<short>(scPos.y), true);
            BlockPos const minPos{scPos.x * 16, scPos.y * 16, scPos.z * 16};
            BlockPos const maxPos{minPos.x + 15, minPos.y + 15, minPos.z + 15};
            game::compat::fireBlockSourceAreaChanged(region, minPos, maxPos);
            if (coordinator) {
                coordinator->_setDirty(minPos, maxPos, true, true, false);
            }
        }
    } catch (std::exception const& exception) {
        ports::portLogger().error("Unable to apply replay SubChunk data directly: {}", exception.what());
        return ApplyResult::Failed;
    } catch (...) {
        ports::portLogger().error("Unable to apply replay SubChunk data directly");
        return ApplyResult::Failed;
    }
    return ApplyResult::Applied;
}

} // namespace playback::platform::windows::replay
