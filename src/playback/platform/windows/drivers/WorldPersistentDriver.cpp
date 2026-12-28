#include "WorldInternal.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/dimension/Dimension.h"
#include <optional>
#include <span>
#include <vector>
#include "mc/world/actor/player/Player.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/CompoundTagVariant.h"
#include "mc/deps/nbt/IntTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"
#include "mc/world/level/block/block_serialization_utils/BlockSerializationUtils.h"
#include "mc/world/level/block/block_serialization_utils/NBTState.h"
#include "mc/world/level/BlockPos.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/utils/Log.h"

namespace playback::game::world {
using namespace native;
using namespace internal;

namespace {
std::optional<int32_t> blockVersion(CompoundTag const& tag) {
    auto const it = tag.mTags.find(std::string_view{"version"});
    if (it == tag.mTags.end() || !it->second.hold<IntTag>()) return std::nullopt;
    return static_cast<int32_t>(it->second.get<IntTag>().data);
}

void appendPersistentBlockUpdates(
    ::Packet const&                                        packet,
    Level&                                                 level,
    std::vector<core::format::PersistentBlockUpdateEntry>& entries
) {
    auto const& palette          = level.getBlockPalette();
    auto const& sequentialBlocks = *palette.mBlockFromNetworkId;
    bool const  hashes           = level.blockNetworkIdsAreHashes();
    auto        resolve          = [&](uint runtimeId) -> Block const* {
        if (hashes) {
            auto const& block = palette.getBlock(runtimeId);
            if (block.mSerializationIdHashForNetwork == runtimeId) return &block;
        } else if (runtimeId < sequentialBlocks.size()) {
            return sequentialBlocks[runtimeId];
        }
        // ::Packet normalization may already have replaced a sequential ID with its portable hash.
        for (auto const* block : sequentialBlocks) {
            if (block && block->mSerializationIdHashForNetwork == runtimeId) return block;
        }
        return nullptr;
    };
    auto appendBlock = [&](BlockPos const& pos, uint32_t layer, uint runtimeId) {
        auto const* block = resolve(runtimeId);
        if (!block) return;
        auto nbt = block->mSerializationId->toBinaryNbt(true);
        if (nbt.empty()) return;
        core::format::PersistentBlockUpdateEntry entry;
        entry.x        = pos.x;
        entry.y        = pos.y;
        entry.z        = pos.z;
        entry.layer    = layer;
        entry.blockNbt = std::move(nbt);
        entries.push_back(std::move(entry));
    };
    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock: {
        auto const& update = static_cast<UpdateBlockPacket const&>(packet);
        appendBlock(*update.mPos, static_cast<uint32_t>(update.mLayer), static_cast<uint>(update.mRuntimeId));
        break;
    }
    case MinecraftPacketIds::UpdateBlockSynced: {
        auto const& update = static_cast<UpdateBlockSyncedPacket const&>(packet);
        appendBlock(*update.mPos, static_cast<uint32_t>(update.mLayer), static_cast<uint>(update.mRuntimeId));
        break;
    }
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto const& changed = *static_cast<UpdateSubChunkBlocksPacket const&>(packet).mBlocksChanged;
        for (auto const& info : *changed.mStandards) appendBlock(*info.mPos, 0u, static_cast<uint>(info.mRuntimeId));
        for (auto const& info : *changed.mExtras) appendBlock(*info.mPos, 1u, static_cast<uint>(info.mRuntimeId));
        break;
    }
    default:
        break;
    }
}

void appendPersistentItemUpdates(
    ::Packet const&                                       packet,
    Level&                                                level,
    std::vector<core::format::PersistentItemUpdateEntry>& entries
) {
    using Slot      = core::format::PersistentItemSlotKind;
    using Equipment = SharedTypes::Legacy::EquipmentSlot;
    bool const hand = packet.getId() == MinecraftPacketIds::PlayerEquipment;
    if (!hand && packet.getId() != MinecraftPacketIds::MobArmorEquipment) return;
    auto saveContext = SaveContextFactory::createCloneSaveContext();
    if (!saveContext) return;

    ActorRuntimeID const runtimeId = hand ? *static_cast<MobEquipmentPacket const&>(packet).mRuntimeId
                                          : *static_cast<MobArmorEquipmentPacket const&>(packet).mRuntimeId;
    auto const*          actor     = level.getRuntimeEntity(runtimeId, false);
    auto const           uniqueId  = actor ? actor->getOrCreateUniqueID().rawID : 0;
    auto                 emit      = [&](Slot slot, ItemStack const& item) {
        core::format::PersistentItemUpdateEntry entry{};
        entry.actorUniqueId  = uniqueId;
        entry.actorRuntimeId = runtimeId.rawID;
        entry.slot           = slot;
        if (!item.isNull() && static_cast<bool>(item)) {
            if (auto tag = item.save(*saveContext)) entry.itemNbt = tag->toBinaryNbt(true);
        }
        entry.wasNonEmpty = !entry.itemNbt.empty();
        entries.push_back(std::move(entry));
    };
    if (hand) {
        auto const&       equipment   = static_cast<MobEquipmentPacket const&>(packet);
        ContainerID const containerId = equipment.mContainerId;
        auto const        slot = core::format::mapEquipmentContainerToPersistentSlot(static_cast<uint8_t>(containerId));
        if (!slot) return;
        emit(*slot, game::compat::itemFromDescriptor(*equipment.mItem, level.getBlockPalette()));
        return;
    }

    auto const& armor     = static_cast<MobArmorEquipmentPacket const&>(packet);
    auto        emitArmor = [&](Slot slot, Equipment, NetworkItemStackDescriptor const& descriptor) {
        emit(slot, game::compat::itemFromDescriptor(descriptor, level.getBlockPalette()));
    };
    emitArmor(Slot::ArmorHead, Equipment::Head, *armor.mHead);
    emitArmor(Slot::ArmorChest, Equipment::Torso, *armor.mTorso);
    emitArmor(Slot::ArmorLegs, Equipment::Legs, *armor.mLegs);
    emitArmor(Slot::ArmorFeet, Equipment::Feet, *armor.mFeet);
    emitArmor(Slot::ArmorBody, Equipment::Body, *armor.mBody);
}

bool putItem(Level& level, Actor* actor, core::format::PersistentItemUpdateEntry const& entry) {
    auto apply = [&](ItemStack const& item) {
        using Slot  = core::format::PersistentItemSlotKind;
        using Armor = SharedTypes::Legacy::ArmorSlot;
        switch (entry.slot) {
        case Slot::MainHand:
            actor->setCarriedItem(item);
            break;
        case Slot::Offhand:
            actor->setOffhandSlot(item);
            break;
        case Slot::ArmorHead:
            actor->setArmor(Armor::Head, item);
            break;
        case Slot::ArmorChest:
            actor->setArmor(Armor::Torso, item);
            break;
        case Slot::ArmorLegs:
            actor->setArmor(Armor::Legs, item);
            break;
        case Slot::ArmorFeet:
            actor->setArmor(Armor::Feet, item);
            break;
        case Slot::ArmorBody:
            actor->setArmor(Armor::Body, item);
            break;
        default:
            return false;
        }
        return true;
    };
    using Mode = core::format::PersistentItemDecodeMode;
    switch (core::format::planPersistentItemDecode(entry.wasNonEmpty, !entry.itemNbt.empty())) {
    case Mode::ClearEmpty:
        return apply(ItemStack::EMPTY_ITEM());
    case Mode::InvalidMissingNbt:
        return false;
    case Mode::DecodeNonEmpty:
        break;
    }
    auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
    if (!tag) return false;
    ItemStack item = ItemStack::fromTag(*tag, level);
    return !item.isNull() && apply(item);
}
} // namespace

namespace {
namespace persistent {
Result<PersistentUpdates> readPersistentUpdates(Context& c, WorldGuard g, uint16_t id, std::string_view payload) try {
    WORLD_GUARD();
    using Kind      = core::format::PersistentPacketKind;
    auto const kind = core::format::classifyPersistentPacket(id);
    if (kind == Kind::Ignore) return PersistentUpdates{};
    auto p = decode(static_cast<MinecraftPacketIds>(id), payload);
    if (!p) return invalid(__func__);
    PersistentUpdates out;
    auto&             l = local()->getLevel();
    if (kind == Kind::BlockUpdate) appendPersistentBlockUpdates(*p, l, out.blocks);
    else if (kind == Kind::ItemUpdate) appendPersistentItemUpdates(*p, l, out.items);
    return out;
} catch (...) {
    return failed(__func__);
}
Result<PersistentBlockApplyOutcome> applyPersistentBlockUpdates(
    Context&                                                  c,
    WorldGuard                                                g,
    std::span<core::format::PersistentBlockUpdateEntry const> entries
) try {
    if (auto problem = check(c, g, __func__); problem.code != ErrorCode::None) {
        if (problem.code == ErrorCode::Busy) return unavailable(__func__);
        return problem;
    }
    auto&       source      = local()->getDimensionBlockSource();
    auto&       dimension   = local()->getDimension();
    auto&       chunkSource = dimension.mChunkSource;
    if (!chunkSource) return unavailable(__func__);
    auto        change      = []<typename T = BlockChangeContext>() {
        if constexpr (requires { T::structureChange(); }) return T::structureChange();
        else {
            T ctx{};
            ctx.mContextSource = StatelessBlockChangeContext::Structure;
            return ctx;
        }
    }();
    using Preflight = core::format::PersistentBlockPreflightAction;
    PersistentBlockApplyOutcome              outcome;
    core::format::PersistentBlockBatchCounts counts;
    for (auto const& e : entries) try {
        auto const preflight = [&](bool chunkLoaded, bool matchesExisting) {
            return core::format::preflightPersistentBlockUpdate(
                e.layer, e.y, dimension.mHeightRange->mMin, dimension.mHeightRange->mMax, chunkLoaded, matchesExisting
            );
        };
        // Reject invalid coordinates before looking up the chunk.
        auto const bounds = preflight(false, false);
        if (bounds == Preflight::FailInvalidLayer || bounds == Preflight::FailOutOfHeight) {
            ++counts.failed;
            continue;
        }
        auto const chunk  = chunkSource->getExistingChunk(ChunkPos{e.x >> 4, e.z >> 4});
        bool const loaded = chunk && chunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded;
        if (preflight(loaded, false) == Preflight::DeferMissingChunk) {
            outcome.deferred.push_back(e);
            continue;
        }
        BlockPos    pos{e.x, e.y, e.z};
        auto const& existing       = e.layer ? source.getExtraBlock(pos) : source.getBlock(pos);
        auto        tag            = CompoundTag::fromBinaryNbt(e.blockNbt, true);
        bool const  validCompound  = bool(tag);
        bool const  hasVersionKey  = validCompound && tag->contains("version");
        auto const  encodedVersion = hasVersionKey ? blockVersion(*tag) : std::nullopt;
        auto const  existingVersion =
            validCompound && !hasVersionKey ? blockVersion(*existing.mSerializationId) : std::nullopt;
        auto const plan = core::format::planBlockNbtVersion(
            validCompound, hasVersionKey, encodedVersion, existingVersion, std::nullopt
        );
        using Action = core::format::BlockNbtVersionAction;
        switch (plan.action) {
        case Action::Fail:
            ++counts.failed;
            continue;
        case Action::Defer:
            outcome.deferred.push_back(e);
            continue;
        case Action::Patch:
            tag->mTags.try_emplace("version", IntTag{plan.targetVersion});
            break;
        case Action::Keep:
            break;
        }
        auto [state, block] = BlockSerializationUtils::tryGetBlockFromNBT(*tag, nullptr);
        if (state != BlockSerializationUtils::NBTState::Success || !block) {
            log::warn(
                c,
                "Persistent block update NBT decode failed: state={}, pos=({}, {}, {}), layer={}",
                static_cast<int>(state),
                e.x,
                e.y,
                e.z,
                e.layer
            );
            ++counts.failed;
            continue;
        }
        if (preflight(loaded, existing == *block) == Preflight::SkipIdempotent) {
            ++counts.idempotent;
            continue;
        }
        if (!(e.layer ? source.setExtraBlock(pos, *block, 3) : source.setBlock(pos, *block, 3, nullptr, change))) {
            log::warn(c, "Persistent block update set failed: pos=({}, {}, {}), layer={}", e.x, e.y, e.z, e.layer);
            ++counts.failed;
            continue;
        }
        ++counts.applied;
    } catch (...) {
        ++counts.failed;
    }
    outcome.applied = core::format::effectiveAppliedBlockCount(counts);
    outcome.failed  = counts.failed;
    return outcome;
} catch (...) {
    return unavailable(__func__);
}
Status applyPersistentItemUpdate(Context& c, WorldGuard g, core::format::PersistentItemUpdateEntry const& e) try {
    WORLD_GUARD();
    auto& l = local()->getLevel();
    auto* a = e.actorUniqueId ? l.fetchEntity(ActorUniqueID{e.actorUniqueId}, false)
                              : l.getRuntimeEntity(ActorRuntimeID{e.actorRuntimeId}, false);
    if (!a || a->getDimensionId() != local()->getDimensionId()
        || (e.actorRuntimeId && keyOf(*a).runtimeId != e.actorRuntimeId))
        return stale(__func__);
    if (!putItem(l, a, e)) return failed(__func__);
    return okStatus();
} catch (...) {
    return failed(__func__);
}

} // namespace persistent
} // namespace
#undef WORLD_GUARD
} // namespace playback::game::world

namespace playback::platform::windows::drivers {
class WindowsWorldPersistentDriver final : public game::IPersistentWorldCap {
    game::Context& mContext;

public:
    explicit WindowsWorldPersistentDriver(game::Context& c) : mContext(c) {}

    game::Result<game::PersistentUpdates> readPersistentUpdates(
        game::WorldGuard guard, std::uint16_t id, std::string_view payload
    ) override {
        return game::world::persistent::readPersistentUpdates(mContext, guard, id, payload);
    }
    game::Result<game::PersistentBlockApplyOutcome> applyPersistentBlockUpdates(
        game::WorldGuard guard, std::span<core::format::PersistentBlockUpdateEntry const> updates
    ) override {
        return game::world::persistent::applyPersistentBlockUpdates(mContext, guard, updates);
    }
    game::Status applyPersistentItemUpdate(
        game::WorldGuard guard, core::format::PersistentItemUpdateEntry const& update
    ) override {
        return game::world::persistent::applyPersistentItemUpdate(mContext, guard, update);
    }
};

std::unique_ptr<game::IPersistentWorldCap> makeWorldPersistentDriver(game::Context& c) {
    return std::make_unique<WindowsWorldPersistentDriver>(c);
}
} // namespace playback::platform::windows::drivers
