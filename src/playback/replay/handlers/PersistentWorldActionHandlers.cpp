#include "playback/replay/ReplaySession.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/replay/ReplaySessionInternal.h"

#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"
#include "mc/world/level/block/block_serialization_utils/BlockSerializationUtils.h"
#include "mc/world/level/block/block_serialization_utils/NBTState.h"
#include "mc/world/level/dimension/Dimension.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <optional>
#include <utility>

namespace playback::replay {
using namespace detail;

void ReplaySession::onPersistentChunkCached(int32_t cacheIndex) {
    if (!isCrossVersionMode()) return;

    if (cacheIndex < 0 || static_cast<size_t>(cacheIndex) >= mChunkPackets.size()) {
        recordDroppedFrames();
        return;
    }

    try {
        auto col = core::format::decodePersistentChunkColumn(mChunkPackets[static_cast<size_t>(cacheIndex)]);
        if (!col) {
            recordDroppedFrames();
            return;
        }

        auto levelBase = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
        if (!levelBase || levelBase->getId() != MinecraftPacketIds::FullChunkData) {
            recordDroppedFrames();
            return;
        }
        auto& level           = static_cast<LevelChunkPacket&>(*levelBase);
        level.mPos            = ChunkPos{col->chunkX, col->chunkZ};
        level.mDimensionId    = DimensionType{col->dimensionId};
        level.mCacheEnabled   = false;
        level.mSubChunksCount = 0;
        [](auto& pkt) {
            if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
                pkt.mClientNeedsToRequestSubchunks = true;
            }
        }(level);
        level.mClientRequestSubChunkLimit = -1;
        level.mCacheMetadata->clear();
        level.mSerializedChunk = col->biomesAndBorders;

        BinaryStream levelStream;
        level.write(levelStream);
        int const levelIndex =
            cacheInlineChunkPacket(MinecraftPacketIds::FullChunkData, std::move(levelStream.mBuffer));
        enqueueCachedChunkPacket(levelIndex, true);

        if (!col->subChunks.empty()) {
            auto subBase = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
            if (!subBase || subBase->getId() != MinecraftPacketIds::SubChunkPacket) {
                recordDroppedFrames();
                return;
            }
            auto& subChunkPacket          = static_cast<SubChunkPacket&>(*subBase);
            subChunkPacket.mCacheEnabled  = false;
            subChunkPacket.mDimensionType = DimensionType{col->dimensionId};
            subChunkPacket.mCenterPos     = SubChunkPos{col->chunkX, col->minimumSubChunkY, col->chunkZ};
            subChunkPacket.mSubChunkData->clear();
            subChunkPacket.mSubChunkData->reserve(col->subChunks.size());

            for (auto const& persistentSub : col->subChunks) {
                SubChunkPacket::SubChunkPosOffset offset{};
                offset.mX         = static_cast<schar>(persistentSub.offsetX);
                offset.mY         = static_cast<schar>(persistentSub.offsetY);
                offset.mZ         = static_cast<schar>(persistentSub.offsetZ);
                auto const result = persistentSub.allAir ? SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                                                         : SubChunkPacket::SubChunkRequestResult::Success;
                subChunkPacket.mSubChunkData->emplace_back(offset, result);
                auto& entry               = subChunkPacket.mSubChunkData->back();
                entry.mSerializedSubChunk = persistentSub.serializedSubChunk;
                [](auto& d) {
                    if constexpr (requires { d.mBlobId->reset(); }) {
                        d.mBlobId = std::nullopt;
                    } else {
                        d.mBlobId = 0;
                    }
                }(entry);

                auto& hm                = *entry.mHeightMapData;
                hm.mRenderHeightMapType = SubChunkPacket::HeightMapDataType::NoData;
                if (persistentSub.heightMapType == 1 && persistentSub.heightMapBytes.size() == 256) {
                    hm.mHeightMapType = SubChunkPacket::HeightMapDataType::HasData;
                    std::array<std::array<schar, 16>, 16> hmArray{};
                    std::memcpy(hmArray.data(), persistentSub.heightMapBytes.data(), 256);
                    hm.mSubchunkHeightMap = hmArray;
                } else {
                    hm.mHeightMapType = static_cast<SubChunkPacket::HeightMapDataType>(persistentSub.heightMapType);
                    [](auto& mapField) {
                        if constexpr (requires { mapField->reset(); }) {
                            mapField->reset();
                        }
                    }(hm.mSubchunkHeightMap);
                }
            }

            BinaryStream subChunkStream;
            subChunkPacket.write(subChunkStream);
            int const subIndex =
                cacheInlineChunkPacket(MinecraftPacketIds::SubChunkPacket, std::move(subChunkStream.mBuffer));
            enqueueCachedChunkPacket(subIndex, false);
        }
    } catch (std::exception const& exception) {
        getLogger().warn("Dropping persistent chunk {} in cross-version mode: {}", cacheIndex, exception.what());
        recordDroppedFrames();
    } catch (...) {
        getLogger().warn("Dropping persistent chunk {} in cross-version mode", cacheIndex);
        recordDroppedFrames();
    }
}

void ReplaySession::onPersistentBlockUpdates(core::format::PersistentBlockUpdates const& batch) {
    if (!isCrossVersionMode()) return;

    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) {
        recordDroppedBlocks();
        return;
    }
    if (game::compat::dimensionIdValue(replayDimension->getDimensionId()) != batch.dimensionId) {
        return;
    }

    auto&      blockSource   = replayDimension->getBlockSourceFromMainChunkSource();
    auto const changeContext = []<typename Ctx = BlockChangeContext>() -> Ctx {
        if constexpr (requires { Ctx::structureChange(); }) {
            return Ctx::structureChange();
        } else {
            Ctx ctx{};
            ctx.mContextSource = StatelessBlockChangeContext::Structure;
            return ctx;
        }
    }();

    for (auto const& entry : batch.entries) {
        try {
            auto tag = CompoundTag::fromBinaryNbt(entry.blockNbt, true);
            if (!tag) {
                recordDroppedBlocks();
                continue;
            }
            auto const [state, block] = BlockSerializationUtils::tryGetBlockFromNBT(*tag, nullptr);
            if (state != BlockSerializationUtils::NBTState::Success || !block) {
                recordDroppedBlocks();
                continue;
            }
            BlockPos const pos{entry.x, entry.y, entry.z};
            bool const     applied = entry.layer == 0 ? blockSource.setBlock(pos, *block, 3, nullptr, changeContext)
                                                      : blockSource.setExtraBlock(pos, *block, 3);
            if (!applied) {
                recordDroppedBlocks();
                continue;
            }
            mDirtySnapshotColumns.emplace(ChunkPos{pos});
        } catch (std::exception const& exception) {
            getLogger().warn("Dropping persistent block update after error: {}", exception.what());
            recordDroppedBlocks();
        } catch (...) {
            getLogger().warn("Dropping persistent block update after unknown error");
            recordDroppedBlocks();
        }
    }
}

void ReplaySession::onPersistentItemUpdate(core::format::PersistentItemUpdateEntry const& entry) {
    if (!isCrossVersionMode()) return;

    if (!mReplayPlayer) {
        recordDroppedItems();
        return;
    }

    auto& level        = mReplayPlayer->getLevel();
    auto  resolveActor = [&]() -> Actor* {
        bool const isRecordedLocal = entry.actorUniqueId == record::RecordedPlayerUniqueIdValue
                                  || entry.actorRuntimeId == record::RecordedPlayerRuntimeIdValue
                                  || (mRecordedLocalPlayerId && entry.actorUniqueId == mRecordedLocalPlayerId->rawID);
        if (isRecordedLocal) {
            if (mRecordedLocalPlayerId) {
                if (auto* actor = level.fetchEntity(*mRecordedLocalPlayerId, false)) return actor;
            }
            return mReplayPlayer;
        }
        if (entry.actorUniqueId != 0) {
            if (auto* actor = level.fetchEntity(ActorUniqueID{entry.actorUniqueId}, false)) return actor;
        }
        if (entry.actorRuntimeId != 0) {
            if (auto* actor = level.getRuntimeEntity(ActorRuntimeID{entry.actorRuntimeId}, false)) return actor;
        }
        return nullptr;
    };

    auto applySlot = [&](Actor& actor, core::format::PersistentItemSlotKind slot, ItemStack const& item) {
        if (mFollowedHudMirror && mFollowedHudMirror->active && &actor == mReplayPlayer) {
            switch (slot) {
            case core::format::PersistentItemSlotKind::Offhand:
                mFollowedHudMirror->savedOffhand = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorHead:
                mFollowedHudMirror->savedArmor[0] = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorChest:
                mFollowedHudMirror->savedArmor[1] = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorLegs:
                mFollowedHudMirror->savedArmor[2] = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorFeet:
                mFollowedHudMirror->savedArmor[3] = item;
                break;
            case core::format::PersistentItemSlotKind::MainHand:
            case core::format::PersistentItemSlotKind::ArmorBody:
                break;
            }
            return;
        }
        switch (slot) {
        case core::format::PersistentItemSlotKind::MainHand:
            actor.setCarriedItem(item);
            break;
        case core::format::PersistentItemSlotKind::Offhand:
            actor.setOffhandSlot(item);
            break;
        case core::format::PersistentItemSlotKind::ArmorHead:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Head, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorChest:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Torso, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorLegs:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Legs, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorFeet:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Feet, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorBody:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Body, item);
            break;
        }
    };

    try {
        Actor* actor = resolveActor();
        if (!actor) {
            recordDroppedItems();
            return;
        }
        if (!entry.wasNonEmpty) {
            applySlot(*actor, entry.slot, ItemStack::EMPTY_ITEM());
            return;
        }
        auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
        if (!tag) {
            recordDroppedItems();
            return;
        }
        ItemStack item = ItemStack::fromTag(*tag, level);
        if (item.isNull()) {
            recordDroppedItems();
            return;
        }
        applySlot(*actor, entry.slot, item);
    } catch (std::exception const& exception) {
        getLogger().warn("Dropping persistent item update after error: {}", exception.what());
        recordDroppedItems();
    } catch (...) {
        getLogger().warn("Dropping persistent item update after unknown error");
        recordDroppedItems();
    }
}

} // namespace playback::replay
