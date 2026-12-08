#include "ReplayActionHandlers.h"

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
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace playback::replay {
using namespace detail;

class ReplaySessionActionAccess::PersistentChunkCachedActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::PersistentChunkCached; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        int const index = data.getVarInt().value();
        if (!session.isCrossVersionMode()) return;

        if (index < 0 || static_cast<size_t>(index) >= session.mChunkPackets.size()) {
            session.recordDroppedFrames();
            return;
        }

        try {
            auto col = core::format::decodePersistentChunkColumn(session.mChunkPackets[static_cast<size_t>(index)]);
            if (!col) {
                session.recordDroppedFrames();
                return;
            }

            auto levelBase = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
            if (!levelBase || levelBase->getId() != MinecraftPacketIds::FullChunkData) {
                session.recordDroppedFrames();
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
                session.cacheInlineChunkPacket(MinecraftPacketIds::FullChunkData, std::move(levelStream.mBuffer));
            session.enqueueCachedChunkPacket(levelIndex, true);

            if (!col->subChunks.empty()) {
                auto subBase = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
                if (!subBase || subBase->getId() != MinecraftPacketIds::SubChunkPacket) {
                    session.recordDroppedFrames();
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
                int const subIndex = session.cacheInlineChunkPacket(
                    MinecraftPacketIds::SubChunkPacket,
                    std::move(subChunkStream.mBuffer)
                );
                session.enqueueCachedChunkPacket(subIndex, false);
            }
        } catch (std::exception const& exception) {
            getLogger().warn("Dropping persistent chunk {} in cross-version mode: {}", index, exception.what());
            session.recordDroppedFrames();
        } catch (...) {
            getLogger().warn("Dropping persistent chunk {} in cross-version mode", index);
            session.recordDroppedFrames();
        }
    }
};

class ReplaySessionActionAccess::PersistentBlockUpdateActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::PersistentBlockUpdate; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        if (!session.isCrossVersionMode()) {
            data.mReadPointer = data.getWritePointer();
            return;
        }

        auto const updates   = core::format::readPersistentBlockUpdates(data);
        bool const fullyRead = (data.mReadPointer == data.getWritePointer());
        data.mReadPointer    = data.getWritePointer();
        if (!updates || !fullyRead) {
            session.recordDroppedFrames();
            return;
        }

        if (updates->entries.empty()) return;

        auto const* replayDimension = session.mReplayDimension.load(std::memory_order_acquire);
        if (!replayDimension) {
            session.recordDroppedBlocks(static_cast<uint32_t>(updates->entries.size()));
            return;
        }
        if (game::compat::dimensionIdValue(replayDimension->getDimensionId()) != updates->dimensionId) {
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

        for (auto const& entry : updates->entries) {
            try {
                auto tag = CompoundTag::fromBinaryNbt(entry.blockNbt, true);
                if (!tag) {
                    session.recordDroppedBlocks();
                    continue;
                }
                auto const [state, block] = BlockSerializationUtils::tryGetBlockFromNBT(*tag, nullptr);
                if (state != BlockSerializationUtils::NBTState::Success || !block) {
                    session.recordDroppedBlocks();
                    continue;
                }
                BlockPos const pos{entry.x, entry.y, entry.z};
                bool const     applied = entry.layer == 0 ? blockSource.setBlock(pos, *block, 3, nullptr, changeContext)
                                                          : blockSource.setExtraBlock(pos, *block, 3);
                if (!applied) {
                    session.recordDroppedBlocks();
                    continue;
                }
                session.mDirtySnapshotColumns.emplace(ChunkPos{pos});
            } catch (std::exception const& exception) {
                getLogger().warn("Dropping persistent block update after error: {}", exception.what());
                session.recordDroppedBlocks();
            } catch (...) {
                getLogger().warn("Dropping persistent block update after unknown error");
                session.recordDroppedBlocks();
            }
        }
    }
};

class ReplaySessionActionAccess::PersistentItemUpdateActionHandler final : public ReplaySessionActionHandler {
public:
    [[nodiscard]] std::string_view name() const noexcept override { return action::ActionNames::PersistentItemUpdate; }

    void handleSession(ReplaySession& session, core::format::ByteBuffer& data) override {
        if (!session.isCrossVersionMode()) {
            data.mReadPointer = data.getWritePointer();
            return;
        }

        auto const updates   = core::format::readPersistentItemUpdates(data);
        bool const fullyRead = (data.mReadPointer == data.getWritePointer());
        data.mReadPointer    = data.getWritePointer();
        if (!updates || !fullyRead) {
            session.recordDroppedFrames();
            return;
        }

        if (updates->entries.empty()) return;

        if (!session.mReplayPlayer) {
            session.recordDroppedItems(static_cast<uint32_t>(updates->entries.size()));
            return;
        }

        auto& level        = session.mReplayPlayer->getLevel();
        auto  resolveActor = [&](core::format::PersistentItemUpdateEntry const& entry) -> Actor* {
            bool const isRecordedLocal =
                entry.actorUniqueId == record::RecordedPlayerUniqueIdValue
                || entry.actorRuntimeId == record::RecordedPlayerRuntimeIdValue
                || (session.mRecordedLocalPlayerId && entry.actorUniqueId == session.mRecordedLocalPlayerId->rawID);
            if (isRecordedLocal) {
                if (session.mRecordedLocalPlayerId) {
                    if (auto* actor = level.fetchEntity(*session.mRecordedLocalPlayerId, false)) return actor;
                }
                return session.mReplayPlayer;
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
            if (session.mFollowedHudMirror && session.mFollowedHudMirror->active && &actor == session.mReplayPlayer) {
                switch (slot) {
                case core::format::PersistentItemSlotKind::Offhand:
                    session.mFollowedHudMirror->savedOffhand = item;
                    break;
                case core::format::PersistentItemSlotKind::ArmorHead:
                    session.mFollowedHudMirror->savedArmor[0] = item;
                    break;
                case core::format::PersistentItemSlotKind::ArmorChest:
                    session.mFollowedHudMirror->savedArmor[1] = item;
                    break;
                case core::format::PersistentItemSlotKind::ArmorLegs:
                    session.mFollowedHudMirror->savedArmor[2] = item;
                    break;
                case core::format::PersistentItemSlotKind::ArmorFeet:
                    session.mFollowedHudMirror->savedArmor[3] = item;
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

        for (auto const& entry : updates->entries) {
            try {
                Actor* actor = resolveActor(entry);
                if (!actor) {
                    session.recordDroppedItems();
                    continue;
                }
                if (!entry.wasNonEmpty) {
                    applySlot(*actor, entry.slot, ItemStack::EMPTY_ITEM());
                    continue;
                }
                auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
                if (!tag) {
                    session.recordDroppedItems();
                    continue;
                }
                ItemStack item = ItemStack::fromTag(*tag, level);
                if (item.isNull()) {
                    session.recordDroppedItems();
                    continue;
                }
                applySlot(*actor, entry.slot, item);
            } catch (std::exception const& exception) {
                getLogger().warn("Dropping persistent item update after error: {}", exception.what());
                session.recordDroppedItems();
            } catch (...) {
                getLogger().warn("Dropping persistent item update after unknown error");
                session.recordDroppedItems();
            }
        }
    }
};

void registerPersistentWorldActionHandlers(action::ActionHandlerRegistry& registry) {
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::PersistentChunkCachedActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::PersistentBlockUpdateActionHandler>());
    (void)registry.registerHandler(std::make_unique<ReplaySessionActionAccess::PersistentItemUpdateActionHandler>());
}

} // namespace playback::replay
