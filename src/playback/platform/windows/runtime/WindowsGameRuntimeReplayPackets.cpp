#include "WindowsGameRuntime.h"

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/platform/windows/audio/MemorySoundHooks.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/recording/WindowsRecordingHooksInternal.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/platform/windows/runtime/ClientTickHooks.h"
#include "playback/platform/windows/screen/MainMenuHooks.h"
#include "playback/platform/windows/visuals/ReplaySubjectHideHooks.h"
#include "playback/ports/PacketCodec.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "ll/api/thread/ServerThreadExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/resources/CompositePackSource.h"
#include "mc/resources/RepositorySources.h"
#include "mc/resources/ResourcePackRepository.h"
#include "mc/server/NetworkChunkPublisher.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"
#include "mc/world/level/block/block_serialization_utils/BlockSerializationUtils.h"
#include "mc/world/level/block/block_serialization_utils/NBTState.h"
#include "mc/world/level/dimension/Dimension.h"

#include <memory>
#include <variant>

namespace playback::visuals::containerKeepOpen {
[[nodiscard]] bool prepareForPreview() noexcept;
}

namespace playback::platform::windows {
namespace {

bool usableSkin(SerializedSkinRef const& skin) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    return image.mWidth > 0 && image.mHeight > 0 && image.mWidth <= 4096 && image.mHeight <= 4096
        && image.mImageBytes.size() == static_cast<size_t>(image.mWidth) * static_cast<size_t>(image.mHeight) * 4u;
}

void trustSkin(SerializedSkinRef& skin) {
    if (!skin.mSkinImpl) return;
    skin.mSkinImpl->mObject.mIsPrimaryUser = false;
    skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
}

template <class List>
void preparePlayerList(List& list) {
    auto prepare = [](auto& entry) {
        if constexpr (requires { entry.mSkin; }) {
            if (!usableSkin(*entry.mSkin)) *entry.mSkin = game::compat::createTrustedDefaultSkin();
            trustSkin(*entry.mSkin);
        }
    };
    if constexpr (requires { list.mAction; }) {
        if (list.mAction == PlayerListPacketType::Add) {
            for (auto& entry : *list.mEntries) prepare(entry);
        }
    } else {
        // 26.40+ uses a variant per entry instead of one action for the whole list.
        for (auto& entry : *list.mEntries) std::visit(prepare, entry);
    }
}

using TeleportStatus = ports::DimensionTeleportStatus;

// The last task copy also completes a request discarded by the executor during shutdown.
struct TeleportCompletion {
    uint64_t                             generation;
    ports::DimensionCancelToken          cancellation;
    ports::IDimensionRuntime::Completion callback;
    std::atomic_flag                     completed{};

    void finish(TeleportStatus status) noexcept {
        if (completed.test_and_set() || !callback) return;
        try {
            callback({generation, cancellation.isCancelled() ? TeleportStatus::Cancelled : status});
        } catch (...) {
            // Keep consumer exceptions out of the executor and the shutdown path.
        }
    }

    ~TeleportCompletion() { finish(TeleportStatus::Failed); }
};

} // namespace

ports::RuntimeCapabilities WindowsGameRuntime::capabilities() const noexcept {
    ports::RuntimeCapabilities caps{};
    caps.packetCapture      = recording::detail::isNetworkHooksInstalled();
    caps.packetCodec        = ports::tryPacketCodec() != nullptr;
    caps.clientTick         = runtime::isClientTickHookInstalled();
    caps.memoryAudio        = audio::isMemorySoundHooked();
    caps.nativeSpatialAudio = caps.memoryAudio;
    caps.seekFreeze         = editor::graphics::isSeekFreezeHooked();
    caps.cameraRoll         = editor::graphics::isCameraRenderHooked();
    caps.hideParticles      = visuals::isReplayParticleHideHooked();
    caps.solidSky           = visuals::isPcSolidSkyRendererSupported();
    caps.subjectHiding      = visuals::isSubjectHideHooksInstalled();

    auto const client = game::clientInstance();
    if (!client) return caps;
    caps.nativeUi = screen::isMainMenuHooksReady();
    try {
        auto* repository   = std::addressof(client->getResourcePackRepository());
        caps.resourcePacks = repository != nullptr;
        caps.packEmbedding = repository && static_cast<ResourcePackRepository*>(repository)->mSources->mCachePackSource;
    } catch (...) {
        // The repository may not be published yet during client startup.
    }

    auto* const context = mReplayContext;
    if (!context || context->cleanupPending.load(std::memory_order_acquire)) return caps;
    // The backend snapshots this capability before it can track the first opener. Install the
    // passive hook now; only a completed container open may enable the validity override.
    caps.screenPreview = caps.clientTick && caps.packetCapture && visuals::containerKeepOpen::prepareForPreview();
    bool const  joined = context->joined.load(std::memory_order_acquire);
    auto* const local  = joined ? client->getLocalPlayer() : nullptr;
    bool        hasReplayPlayer;
    bool        hasReplayDimension;
    {
        // Snapshot borrowed handles without calling the SDK under stateMutex.
        std::scoped_lock lock(context->stateMutex);
        caps.worldLaunch   = caps.nativeUi && !context->screenModel.expired();
        caps.packetReplay  = caps.packetCapture && (!joined || context->networkHandler != nullptr);
        hasReplayPlayer    = local && context->replayPlayer == local;
        hasReplayDimension = context->replayDimension.load(std::memory_order_acquire) != nullptr;
    }
    caps.persistentItems  = hasReplayPlayer;
    caps.persistentBlocks = joined && hasReplayDimension;
    caps.blockRaycast =
        hasReplayPlayer && hasReplayDimension && !context->dimensionTransitionPending.load(std::memory_order_acquire);
    caps.dimensionChange = caps.packetReplay && hasReplayPlayer && game::serverLevel();
    auto* renderer       = joined ? client->getLevelRenderer() : nullptr;
    caps.particleAging   = renderer && renderer->mParticleSystemEngine.get();
    return caps;
}

void WindowsGameRuntime::setReplayIsolation(bool enabled, bool worldJoined, bool suppressServerSubTick) {
    if (!mReplayContext) return;
    mReplayContext->joined.store(enabled && worldJoined, std::memory_order_release);
    mReplayContext->dimensionTransitionPending.store(
        enabled && worldJoined && !suppressServerSubTick,
        std::memory_order_release
    );
    mReplayContext->isolatingReplayWorld.store(enabled, std::memory_order_release);
}

bool WindowsGameRuntime::injectPacketOnGameThread(uint16_t packetId, std::string_view payload) try {
    auto* context = mReplayContext;
    if (!context) return false;
    LegacyClientNetworkHandler* handler;
    {
        std::scoped_lock lock(context->stateMutex);
        handler = context->networkHandler;
    }
    if (!handler) return false;
    auto const id     = static_cast<MinecraftPacketIds>(packetId);
    auto       packet = MinecraftPackets::createPacket(id);
    if (!packet || !packet->mHandler) return false;

    if (id == MinecraftPacketIds::MobArmorEquipment) {
        [](auto& pkt) {
            if constexpr (requires { pkt.setSerializationMode(SerializationMode::SemanticSideBySideLogOnMismatch); }) {
                pkt.setSerializationMode(SerializationMode::SemanticSideBySideLogOnMismatch);
            }
        }(*packet);
    }
    std::string trustedSkin;
    if (id == MinecraftPacketIds::PlayerSkin) {
        if (auto adapted = ports::packetCodec().setPlayerSkinTrusted(payload, true); adapted.changed()) {
            trustedSkin = std::move(adapted.payload);
            payload     = trustedSkin;
        }
    }
    ReadOnlyBinaryStream stream(payload, false);
    if (!static_cast<bool>(packet->read(stream)) || !static_cast<bool>(stream.ensureReadCompleted())) return false;
    if (id == MinecraftPacketIds::PlayerList) {
        preparePlayerList(static_cast<PlayerListPacket&>(*packet));
    } else if (id == MinecraftPacketIds::PlayerSkin) {
        auto& skin = *static_cast<PlayerSkinPacket&>(*packet).mSkin;
        if (!usableSkin(skin)) return true;
        trustSkin(skin);
    }

    decltype(context->rollbackInjectLevelChunk) rollback;
    if (id == MinecraftPacketIds::FullChunkData) {
        decltype(context->beforeInjectLevelChunk) before;
        {
            std::scoped_lock lock(context->stateMutex);
            before   = context->beforeInjectLevelChunk;
            rollback = context->rollbackInjectLevelChunk;
        }
        if (before && !before(*packet)) return false;
    }

    try {
        replay::WindowsReplayContext::InjectionGuard guard(*context, packet.get());
        packet->mHandler->handle(handler->mServerGuid.get(), *handler, packet);
    } catch (...) {
        if (rollback) rollback(*packet);
        return false;
    }
    return true;
} catch (...) {
    return false;
}

void WindowsGameRuntime::requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion onComplete) {
    auto completion          = std::make_shared<TeleportCompletion>();
    completion->generation   = request.generation;
    completion->cancellation = request.cancellation;
    completion->callback     = std::move(onComplete);
    if (!mReplayContext || !request.targetPose || request.cancellation.isCancelled()) return;

    try {
        auto* local = mReplayContext->refreshReplayPlayerAndDimension();
        if (!local) return;
        auto const levelId = mReplayContext->replayLevelId();
        if (levelId.empty()) return;
        auto const  profile = mReplayContext->dimensionProfile.load(std::memory_order_acquire);
        auto const  id      = request.targetDimensionId;
        std::string name;
        if (profile && profile->replayLevelId == levelId) {
            if (auto it = profile->customDimensions.find(id); it != profile->customDimensions.end()) {
                name = it->second.name;
            } else if (auto found = profile->names.find(id); found != profile->names.end()) {
                name = found->second;
            }
        }
        auto teleport = [levelId, uuid = local->getUuid(), id, name = std::move(name), request] {
            if (request.cancellation.isCancelled()) return TeleportStatus::Cancelled;
            auto level = game::serverLevel();
            if (!level || level->getLevelId() != levelId) return TeleportStatus::Failed;
            auto target = level->getOrCreateDimension(game::compat::makeDimensionType(id)).lock();
            if (!target && !name.empty()) target = level->getDimensionManager().getOrCreateDimension(name).lock();
            auto* player = level->getPlayer(uuid);
            if (!player || !target) return TeleportStatus::Failed;
            if (request.cancellation.isCancelled()) return TeleportStatus::Cancelled;
            auto const& publisher = player->mChunkPublisherView.get();
            if (publisher) publisher->clearRegion();
            constexpr float serverEyeHeight = 1.62f;
            auto const&     pose            = *request.targetPose;
            player->teleport(
                Vec3{pose.x, pose.y - serverEyeHeight, pose.z},
                target->getDimensionId(),
                Vec2{pose.pitch, pose.yaw}
            );
            return TeleportStatus::Succeeded;
        };
        ll::thread::ServerThreadExecutor::getDefault().execute([completion, teleport = std::move(teleport)] {
            try {
                completion->finish(teleport());
            } catch (...) {
                completion->finish(TeleportStatus::Failed);
            }
        });
    } catch (...) {
        completion->finish(TeleportStatus::Failed);
    }
}

bool WindowsGameRuntime::sendDimensionChangeAck() {
    if (!mReplayContext) return false;
    auto* player = mReplayContext->refreshReplayPlayerAndDimension();
    auto* client = mReplayContext->clientInstance();
    if (!player || !client) return false;
    PlayerActionPacket acknowledgment{};
    acknowledgment.mAction    = PlayerActionType::ChangeDimensionAck;
    acknowledgment.mRuntimeId = player->getRuntimeID();
    client->getPacketSender().sendToServer(acknowledgment);
    return true;
}

ports::PersistentBlockApplyResult
WindowsGameRuntime::applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) {
    auto const count = static_cast<uint32_t>(batch.entries.size());
    if (!mReplayContext) return {.dropped = count};
    auto const* dimension = mReplayContext->replayDimension.load(std::memory_order_acquire);
    if (!dimension) return {.dropped = count};
    if (game::compat::dimensionIdValue(dimension->getDimensionId()) != batch.dimensionId) return {.filtered = count};

    auto&      source = dimension->getBlockSourceFromMainChunkSource();
    auto const change = []<typename Ctx = BlockChangeContext>() -> Ctx {
        if constexpr (requires { Ctx::structureChange(); }) {
            return Ctx::structureChange();
        } else {
            Ctx ctx{};
            ctx.mContextSource = StatelessBlockChangeContext::Structure;
            return ctx;
        }
    }();
    ports::PersistentBlockApplyResult result{};
    for (auto const& entry : batch.entries) {
        try {
            auto tag = CompoundTag::fromBinaryNbt(entry.blockNbt, true);
            if (!tag) continue;
            auto const [state, block] = BlockSerializationUtils::tryGetBlockFromNBT(*tag, nullptr);
            if (state != BlockSerializationUtils::NBTState::Success || !block) continue;
            BlockPos const pos{entry.x, entry.y, entry.z};
            bool const     applied = entry.layer == 0 ? source.setBlock(pos, *block, 3, nullptr, change)
                                                      : source.setExtraBlock(pos, *block, 3);
            if (!applied) continue;
            ++result.applied;
            ChunkPos const   column{pos};
            std::scoped_lock lock(mReplayContext->stateMutex);
            mReplayContext->dirtySnapshotColumns.emplace(column);
        } catch (...) {
            // One malformed update must not prevent later entries from being applied.
        }
    }
    result.dropped = count - result.applied;
    return result;
}

bool WindowsGameRuntime::applyPersistentItemUpdateOnGameThread(
    core::format::PersistentItemUpdateEntry const& entry
) try {
    if (!mReplayContext) return false;
    Player*                                         player;
    std::optional<ActorUniqueID>                    recorded;
    decltype(mReplayContext->divertFollowedHudItem) divert;
    {
        std::scoped_lock lock(mReplayContext->stateMutex);
        player   = mReplayContext->replayPlayer;
        recorded = mReplayContext->recordedLocalPlayerId;
        divert   = mReplayContext->divertFollowedHudItem;
    }
    if (!player) return false;
    auto&  level = player->getLevel();
    Actor* actor = nullptr;
    if (entry.actorUniqueId == core::protocol::kRecordedPlayerUniqueId
        || entry.actorRuntimeId == core::protocol::kRecordedPlayerRuntimeId
        || (recorded && entry.actorUniqueId == recorded->rawID)) {
        if (recorded) actor = level.fetchEntity(*recorded, false);
        if (!actor) actor = player;
    } else {
        if (entry.actorUniqueId) actor = level.fetchEntity(ActorUniqueID{entry.actorUniqueId}, false);
        if (!actor && entry.actorRuntimeId) actor = level.getRuntimeEntity(ActorRuntimeID{entry.actorRuntimeId}, false);
    }
    if (!actor) return false;

    auto apply = [&](ItemStack const& item) {
        using Slot  = core::format::PersistentItemSlotKind;
        using Armor = SharedTypes::Legacy::ArmorSlot;
        if (actor == player && divert) {
            int const index = entry.slot >= Slot::ArmorHead && entry.slot <= Slot::ArmorFeet
                                ? static_cast<int>(entry.slot) - static_cast<int>(Slot::ArmorHead)
                                : -1;
            if (divert(item, index, entry.slot == Slot::Offhand)) return true;
        }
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
    if (!entry.wasNonEmpty) return apply(ItemStack::EMPTY_ITEM());
    auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
    if (!tag) return false;
    ItemStack item = ItemStack::fromTag(*tag, level);
    return !item.isNull() && apply(item);
} catch (...) {
    return false;
}

} // namespace playback::platform::windows
