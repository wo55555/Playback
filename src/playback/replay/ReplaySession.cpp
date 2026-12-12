#include "ReplaySession.h"

#include "playback/CompatApi.h"
#include "playback/Playback.h"
#include "playback/action/Action.h"
#include "playback/audio/MemorySoundAttenuation.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/io/ReplayResourcePacks.h"
#include "playback/keyframe/CameraFollowMath.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/record/Recorder.h"
#include "playback/replay/ReplayReloadState.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/runtime/GameAddress.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"

#include "ll/api/memory/Signature.h"
#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"
#include "ll/api/thread/ServerThreadExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/client/model/GeometryGroup.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/options/IOptionRegistry.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/IntTag.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/deps/vanilla_components/PlayerBobComponent.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/FallFlyTicksComponent.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/ItemInUseTicksDuringMovementComponent.h"
#include "mc/entity/components/LocalPlayerDimensionWaitComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MobWalkAnimationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AddPaintingPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/BlockEventPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ClientboundMapItemDataPacket.h"
#include "mc/network/packet/ContainerClosePacket.h"
#include "mc/network/packet/ContainerOpenPacket.h"
#include "mc/network/packet/ContainerSetDataPacket.h"
#include "mc/network/packet/DimensionDataPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/network/packet/PackInfoData.h"
#include "mc/network/packet/PacksInfoData.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#include "mc/network/packet/PlayerListPacketPayload.h"
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateEquipPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/network/packet/UpdateTradePacket.h"
#include "mc/network/packet/cerealize/core/SerializationMode.h"
#include "mc/resources/IResourcePackRepository.h"
#include "mc/resources/MinEngineVersion.h"
#include "mc/resources/PackInstance.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/server/NetworkChunkPublisher.h"
#include "mc/util/NameIdStore.h"
#include "mc/util/VarIntDataInput.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorCategory.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/player/PlayerInventory.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeInstanceConstRef.h"
#include "mc/world/attribute/AttributeInstanceRef.h"
#include "mc/world/attribute/AttributeModificationContext.h"
#include "mc/world/attribute/AttributeModifier.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/containers/managers/models/ContainerManagerModel.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/registry/ItemRegistryManager.h"
#include "mc/world/item/registry/ItemRegistryRef.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/BlockSourceListener.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/GeneratorType.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockRenderLayer.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/TintMethod.h"
#include "mc/world/level/block/actor/BlockActor.h"
#include "mc/world/level/block/components/BlockComponentDescription.h"
#include "mc/world/level/block/components/BlockComponentStorageFinalizer.h"
#include "mc/world/level/block/components/BlockGeometryDescription.h"
#include "mc/world/level/block/components/BlockMaterialInstancesDescription.h"
#include "mc/world/level/block/components/BlockTypeComponentStorageFinalizer.h"
#include "mc/world/level/block/definition/BlockComponentGroupDescription.h"
#include "mc/world/level/block/definition/BlockDefinition.h"
#include "mc/world/level/block/definition/BlockDefinitionGroup.h"
#include "mc/world/level/block/definition/BlockStateDefinition.h"
#include "mc/world/level/block/definition/ServerBlockProperty.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/ChunkViewSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"
#include "mc/world/level/dimension/DimensionIdType.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/ILevelListCache.h"
#include "mc/world/level/storage/LevelData.h"
#include "mc/world/phys/HitResult.h"
#include "mc/world/phys/HitResultType.h"


#include "snappy.h"
#include "uuid.h"
#include "zip.h"

#include <mc/world/actor/ActorType.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Complete before ReplaySession's destructor so the saved hotbar can be freed.
struct FollowedHudMirror {
    bool                       active{};
    ::ActorUniqueID            subjectId{};
    int                        savedSelected{};
    int                        writtenSelected{-1};
    std::array<::ItemStack, 9> savedHotbar{};
    std::array<::ItemStack, 9> writtenHotbar{};
    std::array<::ItemStack, 4> savedArmor{};
    std::array<::ItemStack, 4> writtenArmor{};
    ::ItemStack                savedOffhand{};
    ::ItemStack                writtenOffhand{};
    // Recorded HUD packets arrive after the mirror has written, so they are kept here instead of applied.
    size_t diverted{};
    // The recorder's health, hunger and experience, put back on the observer when the mirror ends. AttributeData
    // cannot be copied (AttributeModifier's copy constructor is not exported), so only the values are kept.
    struct SavedAttribute {
        ::HashedString name;
        float          current{};
        float          min{};
        float          max{};
        float          defaultValue{};
        float          defaultMin{};
        float          defaultMax{};
    };
    std::vector<SavedAttribute> savedAttributes;
    // Set when the mirror starts or the followed player changes, so every slot is written once.
    bool forceWrite{};
};

namespace playback::replay {
using namespace playback::action;
using namespace playback::packet;
using namespace playback::record;

namespace {

auto& getLogger() { return Playback::getInstance().getSelf().getLogger(); }

constexpr std::string_view ReplayLevelIdPrefix        = "__playback_replay_world__";
constexpr int32_t          kFirstCustomDimensionId    = 1000;

[[nodiscard]] bool isValidRecordedHeightRange(int32_t minimum, int32_t maximum) noexcept {
    auto const height = static_cast<int64_t>(maximum) - static_cast<int64_t>(minimum);
    return minimum >= std::numeric_limits<short>::min() && maximum <= std::numeric_limits<short>::max()
        && minimum % 16 == 0 && maximum > minimum && height % 16 == 0;
}

struct DimensionIdTypeHash {
    size_t operator()(DimensionIdType const& id) const noexcept { return id.mValue; }
};

struct DimensionBidirectionalMapLayout {
    std::unordered_map<std::string, DimensionIdType>                      mRight;
    std::unordered_map<DimensionIdType, std::string, DimensionIdTypeHash> mLeft;

    [[nodiscard]] bool contains(std::string const& name) const { return mRight.contains(name); }
    [[nodiscard]] bool contains(DimensionIdType const& id) const { return mLeft.contains(id); }

    void emplace(std::string const& name, DimensionIdType const& id) {
        mRight.emplace(name, id);
        mLeft.emplace(id, name);
    }
};

struct DimensionNameIdStoreLayout {
    DimensionIdType                 mFirstCustomId;
    DimensionIdType                 mMaxId;
    DimensionIdType                 mNextCustomId;
    DimensionBidirectionalMapLayout mNameIdMap;
    DimensionBidirectionalMapLayout mUnclaimedNameIdMap;
};

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(offsetof(DimensionNameIdStoreLayout, mFirstCustomId) == 0);
static_assert(offsetof(DimensionNameIdStoreLayout, mMaxId) == 2);
static_assert(offsetof(DimensionNameIdStoreLayout, mNextCustomId) == 4);
static_assert(offsetof(DimensionNameIdStoreLayout, mNameIdMap) == 8);
static_assert(offsetof(DimensionNameIdStoreLayout, mUnclaimedNameIdMap) == 136);
#pragma clang diagnostic pop
static_assert(sizeof(DimensionNameIdStoreLayout) == 264);

template <typename Store>
[[nodiscard]] auto* resolveDimensionNameIdStore(Store* rawStore) noexcept {
    if constexpr (requires {
                      rawStore->mNameIdMap.mRight;
                      rawStore->mNameIdMap.mLeft;
                      rawStore->mNextCustomId;
                      rawStore->mMaxId;
                  }) {
        static_assert(sizeof(Store) == sizeof(DimensionNameIdStoreLayout));
        return rawStore;
    } else {
        return reinterpret_cast<DimensionNameIdStoreLayout*>(rawStore);
    }
}

template <typename Def>
[[nodiscard]] std::optional<std::pair<int32_t, int32_t>>
extractDimensionDefinitionHeightRange(Def const& def) noexcept {
    int32_t minHeight   = 0;
    int64_t maxHeight64 = 0;
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        if (def.mHeightRange <= 0) return std::nullopt;
        minHeight   = def.mMinY;
        maxHeight64 = static_cast<int64_t>(def.mMinY) + static_cast<int64_t>(def.mHeightRange);
    } else {
        minHeight   = def.mHeightMinimum;
        maxHeight64 = static_cast<int64_t>(def.mHeightMaximum);
    }
    if (maxHeight64 < std::numeric_limits<int32_t>::min() || maxHeight64 > std::numeric_limits<int32_t>::max()) {
        return std::nullopt;
    }
    auto const maxHeight = static_cast<int32_t>(maxHeight64);
    if (!isValidRecordedHeightRange(minHeight, maxHeight)) return std::nullopt;
    return std::pair{minHeight, maxHeight};
}

template <typename Def>
void copyDimensionDefinition(Def& dst, Def const& src) {
    if constexpr (requires {
                      dst.mMinY;
                      dst.mHeightRange;
                  }) {
        dst.mMinY        = src.mMinY;
        dst.mHeightRange = src.mHeightRange;
    } else {
        dst.mHeightMinimum = src.mHeightMinimum;
        dst.mHeightMaximum = src.mHeightMaximum;
    }
    if constexpr (requires { dst.mCloudHeight; }) {
        dst.mCloudHeight = src.mCloudHeight;
    }
    if constexpr (requires { dst.mRenderClouds; }) {
        dst.mRenderClouds = src.mRenderClouds;
    }
    dst.mGeneratorType = src.mGeneratorType;
    dst.mDimensionType = src.mDimensionType;
    if constexpr (requires { dst.mPackId; }) {
        dst.mPackId = src.mPackId;
    }
    if constexpr (requires { dst.mDefaultBiome; }) {
        dst.mDefaultBiome = src.mDefaultBiome;
    }
}

template <typename Def>
void applyDimensionDefinitionFields(
    Def&          def,
    int32_t       minHeight,
    int32_t       maxHeight,
    DimensionType targetType,
    bool          isFallback = false
) {
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        def.mMinY        = minHeight;
        def.mHeightRange = maxHeight - minHeight;
    } else {
        def.mHeightMinimum = minHeight;
        def.mHeightMaximum = maxHeight;
    }
    if constexpr (requires { def.mCloudHeight; }) {
        if (isFallback) def.mCloudHeight = 128;
    }
    if constexpr (requires { def.mDefaultBiome; }) {
        if (def.mDefaultBiome->empty()) def.mDefaultBiome = std::string{"minecraft:ocean"};
    }
    def.mGeneratorType = GeneratorType::Void;
    def.mDimensionType = targetType;
}
constexpr auto             CenterChunkInjectionBudget = std::chrono::milliseconds(8);
constexpr auto             OuterChunkInjectionBudget  = std::chrono::milliseconds(4);
constexpr auto             SnapshotGamePacketBudget   = std::chrono::milliseconds(2);
// Every client tick a seek spills into is one more frame of visible catch-up, so land it in as few as possible.
constexpr auto SeekCatchUpBudget = std::chrono::milliseconds(2000);
// An interactive seek leaves the rest of each client tick to the editor, so it lands over a few frames instead of one.
constexpr auto SeekFrameBudget = std::chrono::milliseconds(100);
// Snapshot entities a seek waits on drain in one pass of up to this long instead of a few per client tick.
constexpr auto       SeekEntityPacketBudget = std::chrono::milliseconds(50);
constexpr std::array PlaybackSpeeds{0.05f, 0.1f, 0.2f, 0.5f, 1.0f, 2.0f, 5.0f, 10.0f, 20.0f};
// A seek keeps only the particle events from this many ticks before its landing, and ticks the level once per replay
// tick across them. Emitters such as lingering clouds are spawned by actor ticks and live about 27 ticks.
constexpr int SeekParticleWindowTicks = 40;

bool isSuccessfulSubChunkResult(SubChunkPacket::SubChunkRequestResult result) {
    return result == SubChunkPacket::SubChunkRequestResult::Success
        || result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir;
}

std::optional<visuals::EntityRenderKey> replayEntityRenderKey(Level const& level, ActorUniqueID id) {
    auto const context = level.fetchStrictEntity(id, false);
    auto const entity  = *context.mEntity;
    if (entity.isNull()) return std::nullopt;
    return visuals::EntityRenderKey{context.mRegistryId, entity.mRawId};
}

visuals::EntityRenderPosition replayRenderPosition(Vec3 const& position) {
    return {position.x, position.y, position.z};
}

[[nodiscard]] integration::CompatTrackCameraMode toCompatMode(state::editing::model::CameraKeyframeMode mode) noexcept {
    using state::editing::model::CameraKeyframeMode;
    switch (mode) {
    case CameraKeyframeMode::FirstPerson:
        return integration::CompatTrackCameraMode::FirstPerson;
    case CameraKeyframeMode::ThirdPerson:
        return integration::CompatTrackCameraMode::ThirdPerson;
    case CameraKeyframeMode::Interpolated:
    default:
        return integration::CompatTrackCameraMode::Interpolated;
    }
}

// Played ticks a missing entity subject keeps its choice before the view returns to the recorder.
constexpr int EntitySubjectGraceTicks = 20;

// First line of a name tag without its § formatting codes.
std::string plainNameTag(std::string const& tag) {
    std::string out;
    out.reserve(tag.size());
    for (size_t i = 0; i < tag.size(); ++i) {
        char const c = tag[i];
        if (c == '\n' || c == '\r') break;
        // § is C2 A7 in UTF-8; the code that follows it is one ASCII character.
        if (static_cast<unsigned char>(c) == 0xC2 && i + 1 < tag.size()
            && static_cast<unsigned char>(tag[i + 1]) == 0xA7) {
            i += 2;
            continue;
        }
        out.push_back(c);
    }
    auto const first = out.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    return out.substr(first, out.find_last_not_of(' ') - first + 1);
}

std::string entityTypeLabel(Actor const& actor) {
    std::string type = actor.getTypeName();
    if (type.starts_with("minecraft:")) type.erase(0, 10);
    return type;
}

// Feet to eyes. A mob's position is its feet, unlike a player's.
float entityEyeHeight(Actor const& actor) {
    float const eye = actor.getEyePos().y - actor.getPosition().y;
    if (std::isfinite(eye) && eye > 0.05f && eye < 64.0f) return eye;
    auto const& box    = actor.getAABB();
    float const height = box.max.y - box.min.y;
    return std::isfinite(height) && height > 0.0f ? height * 0.85f : 0.0f;
}

visuals::EntityRenderPose replayRenderPose(Actor const& actor) {
    auto const& context  = actor.getEntityContext();
    auto const  rotation = actor.getRotation();

    float headYaw = rotation.y;
    if (auto const headRotation = context.tryGetComponent<ActorHeadRotationComponent>()) {
        headYaw = headRotation->mYHeadRot;
    }

    float bodyYaw = rotation.y;
    if (auto const bodyRotation = context.tryGetComponent<MobBodyRotationComponent>()) {
        bodyYaw = bodyRotation->mYBodyRot;
    }

    return {replayRenderPosition(actor.getPosition()), rotation.x, rotation.y, headYaw, bodyYaw};
}

void syncReplayRenderTransform(Actor& actor, Vec3 const& position, Vec2 const& rotation) {
    auto& context = actor.getEntityContext();
    if (auto renderPos = context.tryGetComponent<RenderPositionComponent>()) renderPos->mValue = position;
    if (auto renderRot = context.tryGetComponent<RenderRotationComponent>()) renderRot->mRot = rotation;
}

std::vector<visuals::EntityRenderTarget> collectEntityRenderTargets(
    Level&                                                             level,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& renderKeys
) {
    std::vector<visuals::EntityRenderTarget> targets;
    targets.reserve(renderKeys.size());
    for (auto const& [id, key] : renderKeys) {
        targets.push_back({key, level.fetchEntity(id, false)});
    }
    return targets;
}

bool equalsIgnoreCase(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(left[index]))
            != std::tolower(static_cast<unsigned char>(right[index]))) {
            return false;
        }
    }
    return true;
}

void lockReplayWorldRules(GameRules& gameRules) {
    static auto const setGameRuleFn = runtime::gameMember<std::unique_ptr<GameRulesChangedPacket> (GameRules::*)(
        GameRule*,
        std::variant<cereal::NullType, bool, int, float>,
        GameRule::Type,
        bool,
        bool*,
        bool*,
        GameRule::ValidationError*
    )>(runtime::GameFunction::GameRulesSetGameRule);
    if (!setGameRuleFn) return;
    auto&             rulesVec      = *gameRules.mGameRules;
    for (auto const index : {GameRules::GameRulesIndex::DoDaylightCycle, GameRules::GameRulesIndex::DoWeatherCycle}) {
        if (auto const idx = static_cast<size_t>(index); idx < rulesVec.size()) {
            (gameRules.*setGameRuleFn)(&rulesVec[idx], false, GameRule::Type::Bool, false, nullptr, nullptr, nullptr);
        }
    }
}

void resetReplayWalkAnimation(
    Actor&                                  actor,
    std::optional<visuals::EntityRenderKey> renderKey = std::nullopt
);

void cancelNativeMovementInterpolation(Actor& actor, Vec3 const& position, Vec2 const& rotation, float headYaw) {
    // Pin the pose directly so the vanilla movement system cannot re-apply the previous one.
    actor.mBuiltInComponents->mStateVectorComponent->mPos       = position;
    actor.mBuiltInComponents->mStateVectorComponent->mPosPrev   = position;
    actor.mBuiltInComponents->mStateVectorComponent->mPosDelta  = Vec3{};
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    syncReplayRenderTransform(actor, position, rotation);
    visuals::syncReplayEntityBoundingBox(actor, position);

    auto& context = actor.getEntityContext();
    context.removeComponent<MovementWasCorrectedComponent>();
    if (auto dynamicOffset = context.tryGetComponent<DynamicRenderOffsetComponent>()) {
        dynamicOffset->mCurrentOffset      = Vec3{};
        dynamicOffset->mNormalizedOffset   = Vec3{};
        dynamicOffset->mPreviousOffset     = Vec3{};
        dynamicOffset->mInterpolationSpeed = 0.0f;
        dynamicOffset->mCurrentPosDelta    = Vec3{};
    }

    resetReplayWalkAnimation(actor);

    auto const interpolator = context.tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;

    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
}

// Replay disables interpolation steps, so packet head/body yaw must be applied directly.
void pinReplayEntityHeadRotation(Actor& actor, float headYaw, float bodyYaw) {
    actor.setYHeadRotations(headYaw, headYaw);
    if (auto bodyRotation = actor.getEntityContext().tryGetComponent<MobBodyRotationComponent>()) {
        bodyRotation->mYBodyRot  = bodyYaw;
        bodyRotation->mYBodyRotO = bodyYaw;
    }
}

// The attributes the HUD draws: hearts, absorption, hunger, saturation and the experience bar.
std::array<Attribute const*, 6> hudAttributes() {
    return {
        &SharedAttributes::HEALTH(),
        &SharedAttributes::ABSORPTION(),
        &Player::HUNGER(),
        &Player::SATURATION(),
        &Player::LEVEL(),
        &Player::EXPERIENCE(),
    };
}

bool isHudAttribute(HashedString const& name) {
    auto const attributes = hudAttributes();
    return std::any_of(attributes.begin(), attributes.end(), [&](Attribute const* attribute) {
        return *attribute->mName == name;
    });
}

// BaseAttributeMap::updateAttribute applies value changes via AttributeInstance::addBuff, whose
// HealthAttributeDelegate rejects decreases on the invulnerable spectator observer and reverts
// mCurrentValue. Write the target value directly before and after updateAttribute so modifiers,
// bounds, defaults, and attribute-modified notifications still follow the normal update path.
void applyHudAttribute(BaseAttributeMap& attributes, AttributeData const& data, AttributeInstanceRef instance) {
    if (!instance.mPtr) return;
    if (std::isfinite(data.mCurrentValue)) {
        instance.mPtr->mCurrentValue = data.mCurrentValue;
    }
    AttributeModificationContext context{};
    context.mAttributeMap = &attributes;
    BaseAttributeMap::updateAttribute(data, instance, context);
    auto const minValue = std::min<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    auto const maxValue = std::max<float>(instance.mPtr->mCurrentMinValue, instance.mPtr->mCurrentMaxValue);
    if (std::isfinite(data.mCurrentValue) && std::isfinite(minValue) && std::isfinite(maxValue)) {
        auto const clampedValue = std::clamp<float>(data.mCurrentValue, minValue, maxValue);
        if (instance.mPtr->mCurrentValue != clampedValue) {
            instance.mPtr->mCurrentValue = clampedValue;
            if (auto const onModified = attributes.mOnAttributeModified.get()) {
                (attributes.*onModified)(*instance.mPtr);
            }
        }
    }
}

// The HUD draws health, hunger, armor and experience from the observer's own attributes, so the recorded player's
// are copied onto it. Only those: movement speed would carry the recorder's sprint into the free camera's FOV.
// Health never drops below 1: a dead local player would open the death screen.
void mirrorRecordedAttributes(Player& observer, UpdateAttributesPacket& packet) {
    auto& attributes = *observer.getAttributes();
    for (auto& data : *packet.mAttributeData) {
        if (!isHudAttribute(*data.mName)) continue;
        if (*data.mName == *SharedAttributes::HEALTH().mName && data.mCurrentValue < 1.0f) data.mCurrentValue = 1.0f;
        auto instance = attributes.getMutableInstance(Attribute::getByName(*data.mName));
        if (!instance.mPtr) continue;
        applyHudAttribute(attributes, data, instance);
    }
}

std::optional<FollowedHudMirror::SavedAttribute> readHudAttribute(Actor& actor, Attribute const& attribute) {
    auto const  instance = actor.getAttributes()->getMutableInstance(attribute);
    auto const* value    = instance.mPtr;
    if (!value) return std::nullopt;
    return FollowedHudMirror::SavedAttribute{
        *attribute.mName,
        value->mCurrentValue,
        value->mCurrentMinValue,
        value->mCurrentMaxValue,
        value->mDefaultValue,
        value->mDefaultMinValue,
        value->mDefaultMaxValue,
    };
}

void writeHudAttribute(Player& observer, FollowedHudMirror::SavedAttribute const& value) {
    auto const& attribute = Attribute::getByName(value.name);
    if (*attribute.mName != value.name) return;
    auto& attributes = *observer.getAttributes();
    auto  instance   = attributes.getMutableInstance(attribute);
    if (!instance.mPtr) return;
    // Built from the live instance so the modifiers stay; only the values are replaced.
    AttributeData data(*instance.mPtr);
    data.mCurrentValue    = value.current;
    data.mMinValue        = value.min;
    data.mMaxValue        = value.max;
    data.mDefaultValue    = value.defaultValue;
    data.mDefaultMinValue = value.defaultMin;
    data.mDefaultMaxValue = value.defaultMax;
    if (value.name == *SharedAttributes::HEALTH().mName && data.mCurrentValue < 1.0f) data.mCurrentValue = 1.0f;
    applyHudAttribute(attributes, data, instance);
}

// While another player's HUD is shown, the recorder's attribute updates are kept for the restore instead of applied.
void keepRecordedAttributes(FollowedHudMirror& mirror, UpdateAttributesPacket const& packet) {
    for (auto const& data : *packet.mAttributeData) {
        if (!isHudAttribute(*data.mName)) continue;
        auto const found = std::find_if(mirror.savedAttributes.begin(), mirror.savedAttributes.end(), [&](auto& kept) {
            return kept.name == *data.mName;
        });
        FollowedHudMirror::SavedAttribute value{
            *data.mName,
            data.mCurrentValue,
            data.mMinValue,
            data.mMaxValue,
            data.mDefaultValue,
            data.mDefaultMinValue,
            data.mDefaultMaxValue,
        };
        if (found != mirror.savedAttributes.end()) *found = std::move(value);
        else mirror.savedAttributes.push_back(std::move(value));
    }
}

// Bedrock's WalkDistComponent advances by exactly the horizontal distance moved (measured live, ratio 1.000).
constexpr float WalkDistancePerBlock = 1.0f;

bool hasUsableReplaySkin(SerializedSkinRef const& skin) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    if (image.mWidth == 0 || image.mHeight == 0 || image.mWidth > 4096 || image.mHeight > 4096) {
        return false;
    }
    auto const expectedBytes = static_cast<size_t>(image.mWidth) * static_cast<size_t>(image.mHeight) * 4u;
    return image.mImageBytes.size() == expectedBytes;
}

// Items flagged to tick during movement (trident) are skipped by the normal use-duration system, and a replayed
// player has no move request to drive the movement one.
void tickReplayItemUse(Actor& actor) {
    auto& context = actor.getEntityContext();
    if (!context.hasComponent<ItemInUseTicksDuringMovementComponent>()) return;
    if (auto inUse = context.tryGetComponent<ItemInUseComponent>()) {
        int& remaining = inUse->mDuration;
        if (remaining > 1) --remaining;
    }
}

// Tick of the last real step written into each player's PlayerBobComponent. A tick with no movement decays it.
std::unordered_map<int64_t, int> gReplayHandBobTick;

// Per-actor limb-swing state advanced once per replay tick so native client ticks cannot zero mWalkAnimSpeed
// between replay ticks (especially during slow motion, pause, or before movement packets apply).
struct ReplayWalkAnimationState {
    float speedOld{0.0f};
    float speedNew{0.0f};
    float pos{0.0f};
    int   lastTick{-1};
};
std::unordered_map<int64_t, ReplayWalkAnimationState> gReplayWalkAnimState;

MobWalkAnimationComponent* walkAnimationComponent(Actor& actor) {
    if (!actor.isType(ActorType::Mob)) return nullptr;
    return static_cast<Mob&>(actor).mBuiltInMobComponents->mWalkAnimationComponent.get();
}

void resetReplayWalkAnimation(Actor& actor, std::optional<visuals::EntityRenderKey> renderKey) {
    gReplayWalkAnimState.erase(actor.getOrCreateUniqueID().rawID);
    if (auto* walk = walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO   = 0.0f;
        walk->mWalkAnimSpeed    = 0.0f;
        walk->mWalkAnimPos      = 0.0f;
        walk->mMovementThisTick = 0.0f;
    }
    if (renderKey) {
        visuals::removeReplayEntityWalkAnimation(*renderKey);
    }
}

void advanceReplayWalkAnimation(
    Actor&                                  actor,
    float                                   horizontalDistance,
    bool                                    riding,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey = std::nullopt
) {
    auto&       state       = gReplayWalkAnimState[actor.getOrCreateUniqueID().rawID];
    float const prevSpeed   = state.speedNew;
    float const prevPos     = state.pos;
    float const targetSpeed = riding ? 0.0f : std::min(horizontalDistance * 4.0f, 1.0f);
    state.speedOld          = state.speedNew;
    state.speedNew         += (targetSpeed - state.speedNew) * 0.4f;
    state.pos              += state.speedNew;
    state.lastTick          = tick;

    if (auto* walk = walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = state.speedOld;
        walk->mWalkAnimSpeed  = state.speedNew;
        walk->mWalkAnimPos    = state.pos;
    }
    if (renderKey) {
        visuals::queueReplayEntityWalkAnimation(*renderKey, prevSpeed, state.speedNew, prevPos, state.pos);
    }
}

void decayIdleReplayWalkAnimation(
    Level&       level,
    Actor const* replayPlayer,
    auto const&  recordedEntityIds,
    auto const&  entityRenderKeys,
    int          tick
) {
    for (auto it = gReplayWalkAnimState.begin(); it != gReplayWalkAnimState.end();) {
        auto& state = it->second;
        if (state.lastTick == tick) {
            ++it;
            continue;
        }
        ActorUniqueID const id{it->first};
        if (!recordedEntityIds.contains(id)) {
            it = gReplayWalkAnimState.erase(it);
            continue;
        }
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == replayPlayer) {
            ++it;
            continue;
        }
        float const prevSpeed = state.speedNew;
        float const prevPos   = state.pos;
        state.speedOld        = state.speedNew;
        state.speedNew       += (0.0f - state.speedNew) * 0.4f;
        state.pos            += state.speedNew;
        state.lastTick        = tick;

        bool const settled = state.speedNew < 1e-4f && state.speedOld < 1e-4f;
        if (settled) {
            state.speedOld = 0.0f;
            state.speedNew = 0.0f;
        }
        if (auto* walk = walkAnimationComponent(*actor)) {
            walk->mWalkAnimSpeedO = state.speedOld;
            walk->mWalkAnimSpeed  = state.speedNew;
            walk->mWalkAnimPos    = state.pos;
        }
        if (auto distance = actor->getEntityContext().tryGetComponent<WalkDistComponent>()) {
            distance->mPrevious = distance->mCurrent;
        }
        if (auto const keyIt = entityRenderKeys.find(id); keyIt != entityRenderKeys.end()) {
            visuals::queueReplayEntityWalkAnimation(keyIt->second, prevSpeed, state.speedNew, prevPos, state.pos);
        }
        if (settled) {
            it = gReplayWalkAnimState.erase(it);
        } else {
            ++it;
        }
    }
}

// A remote player's inventory is never sent to clients; only the held item and its hotbar slot are (MobEquipment).
// The slots seen so far are kept per runtime id so a followed player's hotbar can be shown.
struct ReplayHotbar {
    std::array<ItemStack, 9> items{};
    int                      selected{-1};
};
std::unordered_map<uint64_t, ReplayHotbar> gReplayHotbars;

// PlayerTickBobSystem (1.26.20.04): the held map sways from this component. A remote player never runs that system.
void updateReplayHandBob(Actor& actor, float horizontalSpeed) {
    auto& context = actor.getEntityContext();
    auto  bob     = context.tryGetComponent<PlayerBobComponent>();
    if (!bob) {
        context.getRegistry().emplace<PlayerBobComponent>(context.mEntity);
        bob = context.tryGetComponent<PlayerBobComponent>();
        if (!bob) return;
    }
    float const target  = actor.getStatusFlag(ActorFlags::Swimming) ? 0.0f : std::min(0.1f, horizontalSpeed);
    bob->mBobPrev       = bob->mBob;
    bob->mBob          += (target - bob->mBob) * 0.08f;
}

// GlideInputSystem only ticks players with a local/server input request, leaving RemotePlayer::FallFlyTicksComponent
// stuck at 0 so getDamageOrGlidingXYRotation keeps the gliding body nearly upright.
constexpr int FullGlideFallFlyTicks = 10;

void updateReplayGlidingTicks(Player& player, bool snapToFull) {
    auto& context = player.getEntityContext();
    auto  fallFly = context.tryGetComponent<FallFlyTicksComponent>();
    if (!fallFly) {
        context.getRegistry().emplace<FallFlyTicksComponent>(context.mEntity);
        fallFly = context.tryGetComponent<FallFlyTicksComponent>();
        if (!fallFly) return;
    }
    int& ticks = fallFly->mValue;
    if (player.getStatusFlag(ActorFlags::Gliding)) {
        ticks = snapToFull ? std::max(ticks, FullGlideFallFlyTicks) : (ticks + 1);
    } else {
        ticks = 0;
    }
}

void applyReplayEntityMovement(
    Actor&                                  actor,
    Vec3 const&                             position,
    visuals::EntityRenderPose const&        previousPose,
    Vec2 const&                             rotation,
    float                                   headYaw,
    bool                                    onGround,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey = std::nullopt
) {
    Vec3 const previousPosition{
        previousPose.position.x,
        previousPose.position.y,
        previousPose.position.z,
    };
    auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
    state.mPos      = position;
    state.mPosPrev  = previousPosition;
    state.mPosDelta = Vec3{
        position.x - previousPosition.x,
        position.y - previousPosition.y,
        position.z - previousPosition.z,
    };
    auto& entityContext = actor.getEntityContext();
    if (onGround) {
        if (!entityContext.hasComponent<OnGroundFlagComponent>()) {
            entityContext.getRegistry().emplace<OnGroundFlagComponent>(entityContext.mEntity);
        }
    } else {
        entityContext.removeComponent<OnGroundFlagComponent>();
    }

    float const horizontal = std::hypot(state.mPosDelta->x, state.mPosDelta->z);
    bool const  riding     = actor.getVehicle() != nullptr;
    if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
        distance->mPrevious = distance->mCurrent;
        if (!riding) {
            distance->mCurrent += horizontal * WalkDistancePerBlock;
        }
    }
    advanceReplayWalkAnimation(actor, horizontal, riding, tick, renderKey);
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, riding ? 0.0f : horizontal);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
    }
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    syncReplayRenderTransform(actor, position, rotation);
    visuals::syncReplayEntityBoundingBox(actor, position);

    auto const interpolator = actor.getEntityContext().tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;
    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
}

void applyReplayRidingMovement(
    Actor&                                  actor,
    Vec3 const&                             position,
    Vec2 const&                             rotation,
    float                                   headYaw,
    float                                   bodyYaw,
    bool                                    onGround,
    bool                                    snapMovement,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey = std::nullopt
) {
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    pinReplayEntityHeadRotation(actor, headYaw, bodyYaw);

    auto& entityContext = actor.getEntityContext();
    if (auto renderRotation = entityContext.tryGetComponent<RenderRotationComponent>()) {
        renderRotation->mRot = rotation;
    }

    if (onGround) {
        if (!entityContext.hasComponent<OnGroundFlagComponent>()) {
            entityContext.getRegistry().emplace<OnGroundFlagComponent>(entityContext.mEntity);
        }
    } else {
        entityContext.removeComponent<OnGroundFlagComponent>();
    }

    if (auto interpolator = entityContext.tryGetComponent<MovementInterpolatorComponent>()) {
        *interpolator->mRot          = rotation;
        interpolator->mHeadYaw       = headYaw;
        interpolator->mRotationSteps = 0;
        interpolator->mHeadYawSteps  = 0;
    }

    if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
        distance->mPrevious = distance->mCurrent;
    }
    if (snapMovement) {
        resetReplayWalkAnimation(actor, renderKey);
    } else if (gReplayWalkAnimState.contains(actor.getOrCreateUniqueID().rawID)) {
        advanceReplayWalkAnimation(actor, 0.0f, true, tick, renderKey);
    } else if (auto* walk = walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = 0.0f;
        walk->mWalkAnimSpeed  = 0.0f;
    }
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, 0.0f);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
    }

    if (snapMovement) {
        Actor* vehicle        = actor.getVehicle();
        bool   farFromVehicle = false;
        if (vehicle) {
            Vec3 const delta = actor.getPosition() - vehicle->getPosition();
            farFromVehicle   = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z > 16.0f;
        }
        if (!vehicle || farFromVehicle) {
            auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
            state.mPos      = position;
            state.mPosPrev  = position;
            state.mPosDelta = Vec3{};
            if (auto renderPosition = entityContext.tryGetComponent<RenderPositionComponent>()) {
                renderPosition->mValue = position;
            }
            visuals::syncReplayEntityBoundingBox(actor, position);
        }
    }
}

std::string createReplayLevelId() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());

    auto id = uuids::uuid_random_generator(generator)();
    return std::string(ReplayLevelIdPrefix) + uuids::to_string(id);
}

bool isValidReplayLevelId(std::string_view levelId) {
    if (!levelId.starts_with(ReplayLevelIdPrefix)) return false;

    auto uuidText = levelId.substr(ReplayLevelIdPrefix.size());
    auto uuid     = uuids::uuid::from_string(uuidText);
    return uuid && uuids::to_string(*uuid) == uuidText;
}

std::optional<std::string> readArchiveEntry(zip_t* archive, std::string const& name) {
    zip_stat_t stat;
    zip_stat_init(&stat);
    if (zip_stat(archive, name.c_str(), 0, &stat) != 0) return std::nullopt;

    auto* file = zip_fopen(archive, name.c_str(), 0);
    if (!file) return std::nullopt;

    std::string data(static_cast<size_t>(stat.size), '\0');
    size_t      offset = 0;
    while (offset < data.size()) {
        auto read = zip_fread(file, data.data() + offset, data.size() - offset);
        if (read <= 0) {
            zip_fclose(file);
            return std::nullopt;
        }
        offset += static_cast<size_t>(read);
    }

    zip_fclose(file);
    return data;
}

bool appendChunkCache(std::string const& compressed, std::vector<std::string>& packets) {
    std::string data;
    if (!snappy::Uncompress(compressed.data(), compressed.size(), &data)) return false;

    ReadOnlyBinaryStream stream(data, false);
    while (stream.mReadPointer < data.size()) {
        if (data.size() - stream.mReadPointer < sizeof(uint32_t)) return false;

        uint32_t size = stream.getUnsignedInt().value();
        if (size > data.size() - stream.mReadPointer) return false;

        packets.emplace_back(data.data() + stream.mReadPointer, size);
        stream.mReadPointer += size;
    }
    return true;
}

struct InjectionReset {
    std::atomic<Packet const*>& injecting;
    ~InjectionReset() { injecting.store(nullptr, std::memory_order_release); }
};

float decodeRotationByte(uchar value) { return static_cast<float>(static_cast<schar>(value)) * (360.0f / 256.0f); }

// Like vanilla third person: back along the view ray from the eyes, stopping short of the first camera-blocking block.
keyframe::CameraRenderState thirdPersonFollowPose(Player& observer, keyframe::CameraRenderState state) {
    constexpr float Distance     = 4.0f;
    constexpr float WallMargin   = 0.2f;
    constexpr float DegToRadians = 0.017453292519943295f;
    float const     yaw          = state.yaw * DegToRadians;
    float const     pitch        = state.pitch * DegToRadians;
    // Opposite of the view direction {-sin(yaw)cos(pitch), -sin(pitch), cos(yaw)cos(pitch)}.
    float const backX = std::sin(yaw) * std::cos(pitch);
    float const backY = std::sin(pitch);
    float const backZ = -std::cos(yaw) * std::cos(pitch);
    Vec3 const  eye{state.x, state.y, state.z};
    Vec3 const  target{eye.x + backX * Distance, eye.y + backY * Distance, eye.z + backZ * Distance};

    float      distance = Distance;
    auto const hit      = observer.getDimensionBlockSource().clip(
        eye,
        target,
        false,
        ShapeType::CollisionForCamera,
        static_cast<int>(Distance) + 1,
        false,
        false,
        nullptr,
        [](BlockSource const&, Block const&, bool) { return true; },
        false
    );
    if (hit.mType == HitResultType::Tile) {
        float const dx = hit.mPos.x - eye.x;
        float const dy = hit.mPos.y - eye.y;
        float const dz = hit.mPos.z - eye.z;
        distance       = std::clamp(std::sqrt(dx * dx + dy * dy + dz * dz) - WallMargin, 0.0f, Distance);
    }
    state.x = eye.x + backX * distance;
    state.y = eye.y + backY * distance;
    state.z = eye.z + backZ * distance;
    return state;
}

// Parks a free-camera observer just outside the recorded player's view-dithering radius, falling back to other
// unobstructed directions when a wall or portal frame blocks the space directly behind them.
keyframe::CameraRenderState freeCameraSubjectPose(Player& observer, keyframe::CameraRenderState state) {
    constexpr float Distance         = 4.0f;
    constexpr float WallMargin       = 0.2f;
    constexpr float MinClearDistance = 2.0f;
    constexpr float DegToRadians     = 0.017453292519943295f;
    constexpr float RadToDegrees     = 57.29577951308232f;

    Vec3 const  eye{state.x, state.y, state.z};
    auto const  primary     = thirdPersonFollowPose(observer, state);
    float const pDx         = primary.x - eye.x;
    float const pDy         = primary.y - eye.y;
    float const pDz         = primary.z - eye.z;
    float const primaryDist = std::sqrt(pDx * pDx + pDy * pDy + pDz * pDz);
    if (primaryDist >= MinClearDistance) return primary;

    auto const probe = [&](float dirX, float dirY, float dirZ) {
        float const len = std::sqrt(dirX * dirX + dirY * dirY + dirZ * dirZ);
        float const nx  = len > 0.0f ? dirX / len : 0.0f;
        float const ny  = len > 0.0f ? dirY / len : 1.0f;
        float const nz  = len > 0.0f ? dirZ / len : 0.0f;
        Vec3 const  target{eye.x + nx * Distance, eye.y + ny * Distance, eye.z + nz * Distance};
        float       clippedDist = Distance;
        auto const  hit         = observer.getDimensionBlockSource().clip(
            eye,
            target,
            false,
            ShapeType::CollisionForCamera,
            static_cast<int>(Distance) + 1,
            false,
            false,
            nullptr,
            [](BlockSource const&, Block const&, bool) { return true; },
            false
        );
        if (hit.mType == HitResultType::Tile) {
            float const hx = hit.mPos.x - eye.x;
            float const hy = hit.mPos.y - eye.y;
            float const hz = hit.mPos.z - eye.z;
            clippedDist    = std::clamp(std::sqrt(hx * hx + hy * hy + hz * hz) - WallMargin, 0.0f, Distance);
        }
        Vec3 const clippedPos{eye.x + nx * clippedDist, eye.y + ny * clippedDist, eye.z + nz * clippedDist};
        return std::pair{clippedPos, clippedDist};
    };

    float const yaw    = state.yaw * DegToRadians;
    float const hBackX = std::sin(yaw);
    float const hBackZ = -std::cos(yaw);

    std::array<std::array<float, 3>, 5> const fallbacks{
        {
         {hBackX * 0.8660254f, 0.5f, hBackZ * 0.8660254f},
         {-hBackX, 0.0f, -hBackZ},
         {-hBackZ, 0.0f, hBackX},
         {hBackZ, 0.0f, -hBackX},
         {0.0f, 1.0f, 0.0f},
         }
    };

    Vec3  bestPos   = {primary.x, primary.y, primary.z};
    float bestDist  = primaryDist;
    bool  isPrimary = true;

    for (auto const& dir : fallbacks) {
        auto const [pos, dist] = probe(dir[0], dir[1], dir[2]);
        if (dist > bestDist) {
            bestPos   = pos;
            bestDist  = dist;
            isPrimary = false;
            if (bestDist >= MinClearDistance) break;
        }
    }

    auto result = state;
    result.x    = bestPos.x;
    result.y    = bestPos.y;
    result.z    = bestPos.z;
    if (!isPrimary) {
        float const dx    = eye.x - bestPos.x;
        float const dy    = eye.y - bestPos.y;
        float const dz    = eye.z - bestPos.z;
        float const horiz = std::hypot(dx, dz);
        if (horiz > 1e-4f) {
            result.yaw   = std::atan2(-dx, dz) * RadToDegrees;
            result.pitch = std::clamp(std::atan2(-dy, horiz) * RadToDegrees, -89.0f, 89.0f);
        } else {
            result.pitch = dy < 0.0f ? 89.0f : -89.0f;
        }
    }
    return result;
}

void forceFirstPersonCamera() {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto& options = client->getOptions();
    if (options.getPlayerViewPerspective() != 0) options.setPlayerViewPerspective(0);
}

// A seek replays every particle event it crosses, so they would all pile up on the landing frame.
void clearReplayParticles() {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;

    auto particleEngine = renderer->mParticleEngine.get();
    if (particleEngine) particleEngine->clear();
    if (auto systems = renderer->mParticleSystemEngine.get()) systems->clear();
    // The legacy engine caches one emitter per particle type and only respawns unset ones, so drop the now stale cache.
    if (particleEngine) {
        reinterpret_cast<std::unordered_map<ParticleType, uint64_t>*>(&particleEngine->mNewParticleSystemMap)->clear();
    }
}

// The forced level ticks of a seek never tick the particle systems, which age by wall-clock time between their own
// ticks, so backdate that clock by one replay tick and tick them here.
void ageReplayParticles() {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;
    auto systems = renderer->mParticleSystemEngine.get();
    if (!systems) return;

    systems->mLastTickTime      = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);
    systems->mLastTickTimeValid = true;
    systems->tick(1.0f, false);
}

// Server teleport lands one eye height above the request; compensate so the feet agree.
constexpr float kServerEyeHeight = 1.62f;

bool isContainerScreenOpener(MinecraftPacketIds packetId) {
    return packetId == MinecraftPacketIds::ContainerOpen || packetId == MinecraftPacketIds::UpdateTrade
        || packetId == MinecraftPacketIds::UpdateEquip;
}

bool isReplayPoppableScreen(std::string_view name) {
    constexpr std::array<std::string_view, 28> kScreens{
        "inventory_screen",     "crafting_screen",       "trade_screen",       "trade2.trade_screen",
        "trade.trade_screen",   "horse_screen",          "small_chest_screen", "large_chest_screen",
        "ender_chest_screen",   "shulker_box_screen",    "barrel_screen",      "furnace_screen",
        "blast_furnace_screen", "smoker_screen",         "dispenser_screen",   "dropper_screen",
        "hopper_screen",        "brewing_stand_screen",  "beacon_screen",      "anvil_screen",
        "enchanting_screen",    "loom_screen",           "cartography_screen", "grindstone_screen",
        "stonecutter_screen",   "smithing_table_screen", "crafter_screen",     "third_party_server_screen",
    };
    return std::find(kScreens.begin(), kScreens.end(), name) != kScreens.end();
}

// ContainerClose does not always dismiss a replay screen (player inventory, or a screen whose backing entity/block
// was cleared). Pop only known container, trade, and form screens so user menus are left alone.
void popReplayScreen() {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto const name = client->getTopScreenName();
    if (!isReplayPoppableScreen(name)) return;
    auto         sceneStackHolder = client->getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    if (!sceneStack || sceneStack->getScheduledPopCount() > 0) return;
    sceneStack->schedulePopScreenWithExpectedNames(std::vector<std::string>{name});
    getLogger().info("screenPreview pop screen={}", name);
}

// The replay observer cannot use every container the recorder opened, so some are not previewed.
char const* containerPreviewSkip(Player& observer, ContainerOpenPacket& open, int& blockEntity) {
    using Type     = SharedTypes::Legacy::ContainerType;
    auto const raw = open.mEntityUniqueID.get().rawID;
    // The player inventory screen does not follow the recorded player yet, so it is not previewed.
    if (open.mType == Type::Inventory) return "skip:inventory";
    if (raw != -1 && raw != 0) {
        return observer.getLevel().fetchEntity(open.mEntityUniqueID.get(), false) ? nullptr : "skip:entityMissing";
    }
    auto const kind             = open.mType;
    bool const needsBlockEntity = kind == Type::Container || kind == Type::Furnace || kind == Type::BrewingStand
                               || kind == Type::Dispenser || kind == Type::Dropper || kind == Type::Hopper
                               || kind == Type::BlastFurnace || kind == Type::Smoker;
    if (!needsBlockEntity) return nullptr;
    blockEntity = observer.getDimensionBlockSource().getBlockEntity(open.mPos.get()) ? 1 : 0;
    return blockEntity ? nullptr : "skip:noBlockEntity";
}

bool sameHudStack(ItemStack const& left, ItemStack const& right) {
    if (left.isNull() || right.isNull()) return left.isNull() && right.isNull();
    return left.getId() == right.getId() && left.hasSameAuxValue(right) && left.mCount == right.mCount
        && left.hasSameUserData(right);
}

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette const& palette) {
    static auto const getItemStack =
        runtime::gameMember<ItemStack (NetworkItemStackDescriptor::*)(BlockPalette const&) const>(
            runtime::GameFunction::NetworkItemStackDescriptorGetItemStack
        );
    if (!getItemStack) return {};
    return (descriptor.*getItemStack)(palette);
}

constexpr std::array<SharedTypes::Legacy::ArmorSlot, 4> HudArmorSlots{
    SharedTypes::Legacy::ArmorSlot::Head,
    SharedTypes::Legacy::ArmorSlot::Torso,
    SharedTypes::Legacy::ArmorSlot::Legs,
    SharedTypes::Legacy::ArmorSlot::Feet,
};

// While another player's HUD is shown, the recorded local player's inventory packets describe the observer. Keeping
// them in the mirror's saved slots lets the restore put the recorder's items back, instead of writing them now.
bool divertRecordedHudPacket(Packet& packet, FollowedHudMirror& mirror) {
    auto const level  = ll::service::getMultiPlayerLevel();
    auto const toItem = [&](NetworkItemStackDescriptor const& descriptor) {
        return itemFromDescriptor(descriptor, level->getBlockPalette());
    };

    switch (packet.getId()) {
    case MinecraftPacketIds::InventorySlot: {
        if (!level) return true;
        auto&     slotPacket = static_cast<InventorySlotPacket&>(packet);
        int const slot       = static_cast<int>(slotPacket.mSlot);
        if (slotPacket.mInventoryId == ContainerID::Inventory && slot >= 0 && slot < 9) {
            mirror.savedHotbar[static_cast<size_t>(slot)] = toItem(*slotPacket.mItem);
        } else if (slotPacket.mInventoryId == ContainerID::Armor && slot >= 0 && slot < 4) {
            mirror.savedArmor[static_cast<size_t>(slot)] = toItem(*slotPacket.mItem);
        } else if (slotPacket.mInventoryId == ContainerID::Offhand && slot == 0) {
            mirror.savedOffhand = toItem(*slotPacket.mItem);
        }
        ++mirror.diverted;
        return true;
    }
    case MinecraftPacketIds::InventoryContent: {
        if (!level) return true;
        auto& content = static_cast<InventoryContentPacket&>(packet);
        auto& slots   = *content.mSlots;
        if (content.mInventoryId == ContainerID::Inventory) {
            int const count = std::min(static_cast<int>(slots.size()), 9);
            for (int slot = 0; slot < count; ++slot) {
                mirror.savedHotbar[static_cast<size_t>(slot)] = toItem(slots[static_cast<size_t>(slot)]);
            }
        } else if (content.mInventoryId == ContainerID::Armor) {
            int const count = std::min(static_cast<int>(slots.size()), 4);
            for (int slot = 0; slot < count; ++slot) {
                mirror.savedArmor[static_cast<size_t>(slot)] = toItem(slots[static_cast<size_t>(slot)]);
            }
        } else if (content.mInventoryId == ContainerID::Offhand && !slots.empty()) {
            mirror.savedOffhand = toItem(slots.front());
        }
        ++mirror.diverted;
        return true;
    }
    case MinecraftPacketIds::PlayerHotbar: {
        auto const& hotbar = static_cast<PlayerHotbarPacket const&>(packet);
        if (hotbar.mContainerId == ContainerID::Inventory && hotbar.mShouldSelectSlot) {
            mirror.savedSelected = std::clamp(static_cast<int>(hotbar.mSelectedSlot), 0, 8);
        }
        ++mirror.diverted;
        return true;
    }
    default:
        return false;
    }
}

} // namespace

ReplaySession::ReplaySession()  = default;
ReplaySession::~ReplaySession() = default;

bool ReplaySession::start(std::filesystem::path filePath) {
    if (mActive || mCleanupState != CleanupState::None || !mReplayLevelId.empty()) {
        getLogger().error("Unable to start replay while another replay world is active or being removed");
        return false;
    }
    auto client = ll::service::getClientInstance();
    if (!client || ll::service::getMultiPlayerLevel() || client->hasLevel() || client->isWorldActive()
        || !client->isLeaveGameDone()) {
        getLogger().error("Replay can only be started from the main menu");
        return false;
    }
    auto& game = client->getMinecraftGame_DEPRECATED();
    if (game.isInServer() || game.getServerInstance()) {
        getLogger().error("Replay cannot start until the current world server has completely stopped");
        return false;
    }

    auto screenModel = mScreenModel.lock();
    if (!screenModel) {
        getLogger().error("Unable to start replay because the main menu is not ready");
        return false;
    }

    forceFirstPersonCamera();
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    mScreenPreviewTicks = 0;
    mLastScreenSkipTick = -1;
    mLastScreenSkipAction.clear();
    // Installed once per replay (inert until the subject is hidden) so toggling follow never hooks anything.
    visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Session);
    visuals::hookReplayAttachables(true, visuals::SubjectHideReason::Session);
    visuals::hookReplayFirstPersonHands(true, visuals::SubjectHideReason::Session);
    visuals::installReplayHudHooks();

    try {
        if (!init(std::move(filePath))) {
            stop();
            return false;
        }
        if (mSnapshotContexts.empty()) throw std::runtime_error("Replay contains no snapshot contexts");
        auto const configurationPackets = mReaders.front()->readConfigurationPackets();
        if (!prepareReplayResourcePacks(configurationPackets)) {
            throw std::runtime_error("Unable to prepare the recorded resource-pack configuration");
        }
        prepareRecordedBlockRegistry(configurationPackets);
        prepareRecordedItemRegistry(configurationPackets);
        auto const& context = mSnapshotContexts.front();

        mStartGameDaylightLocked        = false;
        mInitialRecordedDoDaylightCycle = true;
        mRecordedDoDaylightCycle        = true;
        mRecordedDoWeatherCycle         = true;
        mRecordedRainLevel              = 0.0f;
        mRecordedLightningLevel         = 0.0f;
        if (mReplayStartGame) {
            auto const&         recordedSettings = *mReplayStartGame->mSettings;
            DaylightCycle const recordedCycle    = recordedSettings.mDaylightCycle;
            mStartGameDaylightLocked =
                recordedCycle == DaylightCycle::AlwaysDay || recordedCycle == DaylightCycle::LockTime;
            if (mStartGameDaylightLocked) {
                mInitialRecordedDoDaylightCycle = false;
            } else {
                mInitialRecordedDoDaylightCycle = recordedSettings.mGameRules->getBool(
                    GameRuleId{static_cast<int>(GameRules::GameRulesIndex::DoDaylightCycle)},
                    true
                );
            }
            mRecordedDoDaylightCycle = mInitialRecordedDoDaylightCycle;
            mRecordedDoWeatherCycle  = recordedSettings.mGameRules->getBool(
                GameRuleId{static_cast<int>(GameRules::GameRulesIndex::DoWeatherCycle)},
                true
            );
            mRecordedRainLevel      = recordedSettings.mRainLevel;
            mRecordedLightningLevel = recordedSettings.mLightningLevel;
        }

        LevelSettings settings;
        settings.mGameType                  = GameType::Spectator;
        settings.mForceGameType             = true;
        settings.mGenerator                 = GeneratorType::Void;
        settings.mImmutableWorld            = true;
        settings.mMultiplayerGameIntent     = false;
        settings.mLANBroadcastIntent        = false;
        settings.mDisablePlayerInteractions = true;
        settings.mDefaultSpawn              = BlockPos(Vec3{context.x, context.y, context.z});
        settings.mDaylightCycle             = DaylightCycle::LockTime;
        lockReplayWorldRules(*settings.mGameRules);
        if (mReplayStartGame) settings.mSeed = mReplayStartGame->mSettings->mSeed;

        mReplayLevelId            = createReplayLevelId();
        auto dimensionProfile     = std::make_shared<ReplayDimensionProfile>();
        dimensionProfile->levelId = mReplayLevelId;
        for (auto const& snapshot : mSnapshotContexts) {
            auto const minimum = snapshot.dimensionMinHeight;
            auto const maximum = snapshot.dimensionMaxHeight;
            if (!isValidRecordedHeightRange(minimum, maximum)) {
                throw std::runtime_error(
                    std::format(
                        "Replay dimension {} has invalid recorded height range [{}, {})",
                        snapshot.dimensionId,
                        minimum,
                        maximum
                    )
                );
            }

            if (!snapshot.dimensionName.empty()) {
                dimensionProfile->names.insert_or_assign(snapshot.dimensionId, snapshot.dimensionName);
            }

            RecordedDimensionHeightRange const range{minimum, maximum};
            auto const [it, inserted] = dimensionProfile->heightRanges.emplace(snapshot.dimensionId, range);
            if (!inserted && it->second != range) {
                throw std::runtime_error(
                    std::format(
                        "Replay dimension {} has conflicting recorded height ranges [{}, {}) and [{}, {})",
                        snapshot.dimensionId,
                        it->second.minimum,
                        it->second.maximum,
                        minimum,
                        maximum
                    )
                );
            }
        }
        mReplayDimensionDataPayloads.clear();
        extractRecordedCustomDimensions(configurationPackets, *dimensionProfile, mReplayDimensionDataPayloads);
        for (size_t i = 1; i < mReaders.size(); ++i) {
            auto const chunkConfigPackets =
                mReaders[i]->readConfigurationPackets(static_cast<int32_t>(MinecraftPacketIds::DimensionDataPacket));
            extractRecordedCustomDimensions(chunkConfigPackets, *dimensionProfile, mReplayDimensionDataPayloads);
        }
        for (auto const& snapshot : mSnapshotContexts) {
            if (snapshot.dimensionId < kFirstCustomDimensionId) continue;
            auto [it, inserted] = dimensionProfile->customDimensions.try_emplace(snapshot.dimensionId);
            if (!inserted) continue;

            auto& fallback       = it->second;
            fallback.dimensionId = snapshot.dimensionId;
            fallback.name        = !snapshot.dimensionName.empty() ? snapshot.dimensionName
                                                                   : std::format("playback:custom_{}", snapshot.dimensionId);
            fallback.minHeight   = snapshot.dimensionMinHeight;
            fallback.maxHeight   = snapshot.dimensionMaxHeight;
            applyDimensionDefinitionFields(
                fallback.definition,
                fallback.minHeight,
                fallback.maxHeight,
                DimensionType{snapshot.dimensionId},
                /*isFallback=*/true
            );
            dimensionProfile->names.insert_or_assign(snapshot.dimensionId, fallback.name);
        }
        mReplayDimensionProfile.store(std::move(dimensionProfile), std::memory_order_release);

        mCleanupState = CleanupState::None;
        mActive       = true;
        mChunkModChannels.clear();
        integration::ModDataRegistry::instance().beginReplaySession();
        integration::setCompatReplayClock(mCurrentTick, true);
        publishCompatSnapshot();
        screenModel->startLocalServerAsync(mReplayLevelId, "Playback Replay", settings);
        getLogger().debug("Starting replay from {} in {}", mReplayFilePath, mReplayLevelId);
        return true;
    } catch (std::exception const& e) {
        getLogger().error("Unable to start replay: {}", e.what());
        stop();
        return false;
    }
}

void ReplaySession::clearReplayData() {
    restoreFollowedPlayerHud();
    restoreObserverSkin();
    {
        std::lock_guard lock(mReplayItemRegistryMutex);
        mReplayItemRegistryPayload.clear();
    }
    mClientThreadId.store(std::thread::id{}, std::memory_order_release);
    clearBlockPickState();
    mReplayDimensionProfile.store({}, std::memory_order_release);
    mReplayDimensionDataPayloads.clear();
    mStopRequested.store(false, std::memory_order_release);
    mRequestedSeekTick.store(-1, std::memory_order_release);
    integration::clearCompatReplayClock();
    mActive.store(false, std::memory_order_release);
    integration::clearCompatSessionSnapshot();
    mChunkModChannels.clear();
    integration::ModDataRegistry::instance().endReplaySession();
    mAllowedServerSubTicks.store(0, std::memory_order_release);
    mIsPaused                    = false;
    mWorldReady                  = false;
    mReplayFailed                = false;
    mSkippedCustomPacketWarnings = 0;
    mInjectingPacket.store(nullptr, std::memory_order_release);
    mScreenPreview.reset();
    mRecordedScreens.clear();
    mTriedScreenOpenTick  = -1;
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    mScreenPreviewTicks = 0;
    mLastScreenSkipTick = -1;
    mLastScreenSkipAction.clear();
    visuals::setReplayContainerKeepOpen(false);
    visuals::setReplayHudGameType(-1);
    mLevelSimFrozen       = false;
    mSeekParticlesCleared = false;
    mSeekParticlesStale   = false;
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mReplayDimension.store(nullptr, std::memory_order_release);
    mInitialSnapshotApplied = false;
    mChunkInjectionPending  = false;
    mDimensionEntryChunks   = false;
    clearSeekChunkDeferral();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty = false;
    mChunkCenterLogKey.clear();
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mIsProcessingSnapshot    = false;
    mCurrentTick             = 0;
    mPreviewPlayheadTick     = 0;
    mResumeAfterFreezeSeek   = false;
    {
        std::scoped_lock lock(mPreviewFreezeMutex);
        mPreviewFreezeTrack = {};
    }
    mReaderIndex             = 0;
    mSeekTargetTick          = -1;
    mExportSeekRequested     = false;
    mSnapMovementDuringSeek  = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Inactive;
    mExportTargetTick          = -1;
    mExportForceSnapshotOnSeek = false;
    mExportCameraViewpoint.reset();
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
        mExportShotSubject.reset();
        mPreviewCustomThirdPerson = false;
        mPreviewCustomThirdPersonSubject.clear();
    }
    mPlaybackSpeed           = 1.0f;
    mClipSpeedScale          = 1.0f;
    mPlaybackTickAccumulator = 0.0f;
    mObserverPreviewInRange  = false;
    mPausedPreviewPose.reset();
    clearPreviewShot();
    setFollowRecordedPlayer(false);
    mFollowExitParkPending    = false;
    mTeleportToSubjectPending = false;
    mPendingObserverPark.reset();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    invalidateObserverServerSync();
    mReplayTime.reset();
    mRecordedDoDaylightCycle        = true;
    mInitialRecordedDoDaylightCycle = true;
    mStartGameDaylightLocked        = false;
    mRecordedDoWeatherCycle         = true;
    mRecordedRainLevel       = 0.0f;
    mRecordedLightningLevel  = 0.0f;
    mTimeOfDayOverride.reset();
    mWeatherOverride              = visuals::ReplayWeatherMode::Recorded;
    mLastAppliedWeatherMode       = visuals::ReplayWeatherMode::Recorded;
    mLastAppliedRecordedRainLevel = -1.0f;
    mWeatherRendererNeedsPrime = false;
    mLastPrimedWeatherPos.reset();
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    mPendingReplayDimension.reset();
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mPendingSnapshotApply.reset();
    if (mDimensionTransitionRequest) {
        mDimensionTransitionRequest->status.store(DimensionTransitionStatus::Cancelled, std::memory_order_release);
        mDimensionTransitionRequest.reset();
    }
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;

    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionStartedAt      = {};

    mCompletedDimensionGeneration  = 0;
    mDimensionTransitionGeneration = 0;

    mInjectedLevelChunks     = 0;
    mInjectedSubChunkPackets = 0;
    mInjectedSubChunkEntries = 0;
    mReusedSnapshotColumns   = 0;
    mDirectLevelChunks       = 0;
    mDirectSubChunkPackets   = 0;
    mDirectSubChunkEntries   = 0;
    mReplayPlayer            = nullptr;
    mNetworkHandler          = nullptr;
    mReplayFilePath.clear();
    mMeta = PlaybackMeta{};
    mReaders.clear();
    mSnapshotContexts.clear();
    mDimensionTransitionTicks.clear();
    mChunkPackets.clear();
    mChunkPacketMetaCache.clear();
    mMemorySoundCache.clear();
    mMemorySoundSlot = 0;
    mInlineLevelChunkPacketIndices.clear();
    mInlineSubChunkPacketIndices.clear();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
    mPendingLevelChunkIndices.clear();
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mAppliedSnapshotColumns.clear();
    mPendingSnapshotColumns.clear();
    mDirtySnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mAppliedConfigurationPackets.clear();
    mAppliedSnapshotConfigReaderIndex.reset();
    mSnapshotConfigDirty              = true;
    mSkipCurrentSnapshotConfigPackets = false;
    mFlushingSnapshotGamePackets      = false;
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mRecordedLocalPlayerId.reset();
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    clearReplayPlayers(true);
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mReplayObjectiveNames.clear();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mApplyingChunkSnapshot      = false;
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionStartedAt    = {};
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
}

void ReplaySession::finishWorldCleanup() {
    releaseReplayResourcePacks();
    clearReplayData();
    mReplayWorldJoined = false;
    mCleanupState      = CleanupState::None;
    mCleanupWaitTicks  = 0;
    mReplayLevelId.clear();
    mOrphanReplayWorldsScanned = false;
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
}

void ReplaySession::clearPendingReloadState() noexcept {
    mPendingReload.reset();
    mPendingRestoreTickAfterReload.reset();
}

bool ReplaySession::requestReloadCurrentReplay(int restoreTick) {
    if (!mActive || mReplayFilePath.empty()) return false;
    auto      reloadPath  = mReplayFilePath;
    int const clampedTick = std::clamp(restoreTick, 0, getTotalTicks());
    stop();
    mPendingReload                 = PendingReloadState{std::move(reloadPath)};
    mPendingRestoreTickAfterReload = clampedTick;
    getLogger().debug(
        "Requesting in-place reload of replay {} (restoreTick={})",
        mPendingReload->replayPath,
        *mPendingRestoreTickAfterReload
    );
    return true;
}

void ReplaySession::stop() {
    clearPendingReloadState();
    if (mReplayLevelId.empty()) {
        finishWorldCleanup();
        return;
    }
    if (mCleanupState != CleanupState::None) return;

    if (auto level = ll::service::getMultiPlayerLevel(); level && !isReplayLevel(level.value())) {
        getLogger().error("Cancelling replay without leaving the non-replay world {}", level->getLevelId());
        mCleanupState     = CleanupState::ReadyToDelete;
        mCleanupWaitTicks = 0;
        clearReplayData();
        mReplayWorldJoined = false;
        return;
    }

    mCleanupState     = CleanupState::WaitingForExit;
    mCleanupWaitTicks = 0;
    clearReplayData();

    auto client = ll::service::getClientInstance();
    if (!client) {
        getLogger().error("Unable to leave replay world {} because the client is unavailable", mReplayLevelId);
        return;
    }

    getLogger().debug("Leaving replay world {}", mReplayLevelId);
    client->requestLeaveGameAsync();
}

bool ReplaySession::setPaused(bool paused) {
    if (!mActive) return false;
    if (mIsPaused == paused) return true;

    bool const wasPreviewing = keyframe::wasPreviewCameraApplied();
    // Hold the fraction the preview stopped at, so resuming continues from the same pose instead of the tick boundary.
    if (paused) mFrozenPreviewPartial.store(previewPartialTick(), std::memory_order_release);
    mIsPaused = paused;
    // Pausing parks the observer and resuming hands it to the timeline or the player; neither keeps the old pose.
    mObserverPreviewInRange = false;
    if (!paused) {
        mPausedPreviewPose.reset();
        invalidateObserverServerSync();
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        resumePreviewClockFromFrozenPartial();
    }
    getLogger().debug("Replay {} at tick {}", paused ? "paused" : "playing", mCurrentTick);
    if (paused && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && wasPreviewing) {
        parkReplayCameraAtPreview();
    } else if (mReplayPlayer && mReplayWorldJoined) {
        auto const position = mReplayPlayer->getPosition();
        auto const rotation = mReplayPlayer->getRotation();
        if (paused) {
            cancelNativeMovementInterpolation(*mReplayPlayer, position, rotation, rotation.y);
            if (mObserverServerPositionDirty) syncObserverServerPosition(position, rotation);
        } else if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
            // The epoch bump dropped any sync still queued (such as the one an export end sends); resend it.
            syncObserverServerPosition(position, rotation);
        }
    }
    publishCompatSnapshot();
    return true;
}

void ReplaySession::parkReplayCameraAtPreview() {
    keyframe::setPreviewCameraApplied(false);
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    if (mPendingReplayDimension) return;

    auto const sampleTime = getCameraRenderSampleTime();
    if (!sampleTime) return;
    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *sampleTime);
    if (!sample) return;

    auto const lastPose = keyframe::takeLastPreviewPose();
    parkObserverAtPose(lastPose.value_or(sample->state));
}

void ReplaySession::parkObserverAtPose(keyframe::CameraRenderState const& pose) {
    Vec3 const feetPosition{pose.x, pose.y, pose.z};
    Vec2 const rotation{pose.pitch, pose.yaw};
    forceFirstPersonCamera();
    teleportReplayPlayer(feetPosition, rotation);
    cancelNativeMovementInterpolation(*mReplayPlayer, feetPosition, rotation, rotation.y);
    syncObserverServerPosition(feetPosition, rotation);
}

// On a paused seek, park the observer at the pose the preview timeline samples here.
void ReplaySession::updatePausedObserverPreview() {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || !mNetworkHandler) return;
    if (!isReplayWorldReady() || mPendingSnapshotApply || isSeekPending()) return;
    if (!keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
        mPausedPreviewPose.reset();
        return;
    }
    // Player input owns the camera; only a new seek or a changed sample takes it back.
    if (editor::input::isGameInputCaptured()) return;

    auto const time = getCameraRenderSampleTime();
    if (!time) return;
    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *time);
    if (!sample) {
        mPausedPreviewPose.reset();
        return;
    }

    auto const seekCount = seekFinishCount();
    if (mPausedPreviewPose == sample->state && mPausedPreviewSeekCount == seekCount) return;
    mPausedPreviewPose      = sample->state;
    mPausedPreviewSeekCount = seekCount;
    parkObserverAtPose(sample->state);
}

void ReplaySession::applyFollowView() {
    bool const active = isFollowViewActive();
    bool const third  = active && isFollowViewThirdPerson();
    if (active != mFollowViewApplied) {
        mFollowViewApplied = active;
        // The camera sits inside the followed player, so its own model would fill the view. The hide and hand
        // hooks stay installed for the whole replay; (un)hooking them here froze the game for seconds.
        visuals::setReplaySubjectHidden(visuals::SubjectHideReason::Follow, active);
        mLastObserverServerSyncChunk.reset();
        mPausedPreviewPose.reset();
        // The server copy only moved on chunk changes while following; park it so its next correction does not
        // snap back.
        mFollowExitParkPending = !active;
    }
    if (third != mFollowViewThirdApplied) {
        mFollowViewThirdApplied = third;
        visuals::setReplaySubjectThirdPerson(third);
        mFollowHeldPose.reset();
    }
    if (isActive()) publishCompatSnapshot();
}

void ReplaySession::setFollowRecordedPlayer(bool follow) {
    if (mFollowRecordedPlayer.exchange(follow, std::memory_order_acq_rel) == follow) return;
    if (!follow) {
        mFollowThirdPerson.store(false, std::memory_order_release);
    } else {
        resetThirdPersonOrbit();
        mPreviewShotMode.store(PreviewShotMode::None, std::memory_order_release);
        mShotThirdPerson.store(false, std::memory_order_release);
        {
            std::lock_guard lock(mCompatShotMutex);
            mPreviewCustomThirdPerson = false;
            mPreviewCustomThirdPersonSubject.clear();
        }
        setShotSubject(std::nullopt);
    }
    applyFollowView();
    if (isActive()) publishCompatSnapshot();
    getLogger().debug("Observer {} the recorded player", follow ? "follows" : "stopped following");
}

void ReplaySession::setFollowThirdPerson(bool thirdPerson) {
    if (thirdPerson && !isFollowingRecordedPlayer()) thirdPerson = false;
    if (mFollowThirdPerson.exchange(thirdPerson, std::memory_order_acq_rel) == thirdPerson) return;
    if (thirdPerson) resetThirdPersonOrbit();
    applyFollowView();
    if (isActive()) publishCompatSnapshot();
    getLogger().debug("Follow view switched to {} person", thirdPerson ? "third" : "first");
}

void ReplaySession::resetThirdPersonOrbit() {
    std::lock_guard lock(mThirdPersonOrbitMutex);
    mThirdPersonOrbit.initialized = false;
    mThirdPersonOrbit.yaw         = 0.0f;
    mThirdPersonOrbit.pitch       = 15.0f;
    mThirdPersonOrbit.distance    = 4.0f;
    mThirdPersonOrbit.offset      = {0.0f, 0.0f, 0.0f};
}

void ReplaySession::adjustThirdPersonOrbit(float deltaYaw, float deltaPitch, float deltaDistance) {
    if (!std::isfinite(deltaYaw)) deltaYaw = 0.0f;
    if (!std::isfinite(deltaPitch)) deltaPitch = 0.0f;
    if (!std::isfinite(deltaDistance)) deltaDistance = 0.0f;

    bool needsSample = false;
    {
        std::lock_guard lock(mThirdPersonOrbitMutex);
        needsSample = !mThirdPersonOrbit.initialized;
    }
    auto const sampled = needsSample ? sampleSubjectFollowState() : std::nullopt;

    std::lock_guard lock(mThirdPersonOrbitMutex);
    if (!mThirdPersonOrbit.initialized) {
        if (sampled) {
            mThirdPersonOrbit.yaw   = sampled->yaw;
            mThirdPersonOrbit.pitch = std::clamp(sampled->pitch, -89.0f, 89.0f);
        }
        mThirdPersonOrbit.distance    = 4.0f;
        mThirdPersonOrbit.offset      = {0.0f, 0.0f, 0.0f};
        mThirdPersonOrbit.initialized = true;
    }
    mThirdPersonOrbit.yaw   += deltaYaw;
    mThirdPersonOrbit.pitch  = std::clamp(mThirdPersonOrbit.pitch + deltaPitch, -89.0f, 89.0f);
    if (deltaDistance != 0.0f) {
        float const scaledDelta    = deltaDistance * std::clamp(mThirdPersonOrbit.distance * 0.25f, 0.35f, 3.0f);
        mThirdPersonOrbit.distance = std::clamp(mThirdPersonOrbit.distance + scaledDelta, 1.0f, 32.0f);
    }
}

ReplaySession::ThirdPersonOrbitSnapshot ReplaySession::thirdPersonOrbitSnapshot() const {
    auto const  sampled = sampleSubjectFollowState();
    float const fov     = sampled && sampled->fov > 0.0f ? sampled->fov : 70.0f;

    std::lock_guard lock(mThirdPersonOrbitMutex);
    if (mThirdPersonOrbit.initialized) {
        return {
            mThirdPersonOrbit.yaw,
            mThirdPersonOrbit.pitch,
            mThirdPersonOrbit.distance,
            mThirdPersonOrbit.offset,
            fov,
        };
    }
    if (sampled) {
        return {
            sampled->yaw,
            std::clamp(sampled->pitch, -89.0f, 89.0f),
            4.0f,
            {0.0f, 0.0f, 0.0f},
            fov,
        };
    }
    return {
        0.0f,
        15.0f,
        4.0f,
        {0.0f, 0.0f, 0.0f},
        fov
    };
}

void ReplaySession::setShotSubject(std::optional<std::string> subject) {
    {
        std::lock_guard lock(mReplayPlayersMutex);
        if (mShotSubject == subject) return;
        mShotSubject = std::move(subject);
    }
    mReplaySubjectEntityMissingTicks    = 0;
    mReplaySubjectEntityMissingLastTick = -1;
    rebindReplaySubject();
}

void ReplaySession::clearPreviewShot() {
    mPreviewShotMode.store(PreviewShotMode::None, std::memory_order_release);
    mShotThirdPerson.store(false, std::memory_order_release);
    {
        std::lock_guard lock(mCompatShotMutex);
        mPreviewCustomThirdPerson = false;
        mPreviewCustomThirdPersonSubject.clear();
    }
    setShotSubject(std::nullopt);
    applyFollowView();
}

// The user's explicit follow mode owns the view when active; otherwise the highest camera track under the playhead
// owns it (a keyframe track uses evaluator preview, a person track follows its subject).
void ReplaySession::updatePreviewShot() {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) return;
    using state::editing::model::CameraKeyframeMode;
    auto                       mode = PreviewShotMode::None;
    std::optional<std::string> subject;
    bool                       third             = false;
    bool                       customThirdPerson = false;
    std::string                customThirdPersonSubject;
    // Captured player input and explicit follow mode own the camera over any track under the playhead.
    if (!editor::input::isGameInputCaptured() && !isFollowingRecordedPlayer()) {
        if (auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
            auto const time = getCameraRenderSampleTime();
            auto const shot = timeline->shotAt(time ? time->floorTick() : getCurrentTick());
            if (shot && shot.isEvaluatorDriven()) {
                mode = PreviewShotMode::Keyframe;
                if (shot.mode == CameraKeyframeMode::ThirdPerson && shot.thirdPersonCustom) {
                    customThirdPerson        = true;
                    customThirdPersonSubject = shot.subject;
                }
            } else if (shot) {
                mode    = PreviewShotMode::Person;
                subject = shot.subject;
                third   = shot.mode == CameraKeyframeMode::ThirdPerson;
            }
        }
    }
    mShotThirdPerson.store(third, std::memory_order_release);
    if (mPreviewShotMode.exchange(mode, std::memory_order_acq_rel) != mode) {
        getLogger().debug(
            "preview shot mode={} subject={} third={} tick={}",
            static_cast<int>(mode),
            subject.value_or(""),
            third,
            mCurrentTick
        );
    }
    {
        std::lock_guard lock(mCompatShotMutex);
        mPreviewCustomThirdPerson        = customThirdPerson;
        mPreviewCustomThirdPersonSubject = std::move(customThirdPersonSubject);
    }
    setShotSubject(std::move(subject));
    applyFollowView();
}

keyframe::CameraRenderState ReplaySession::thirdPersonView(keyframe::CameraRenderState const& eye) const {
    return mReplayPlayer ? thirdPersonFollowPose(*mReplayPlayer, eye) : eye;
}

std::optional<keyframe::CameraRenderState>
ReplaySession::sampleEntityAnchor(visuals::ReplaySampleTime const& time, std::string const& choice) const {
    std::optional<int64_t> rawId;
    if (choice.empty()) {
        std::lock_guard lock(mEntityAnchorMutex);
        rawId = mRecorderAnchorId;
    } else if (auto const parsed = parseEntityChoice(choice)) {
        rawId = *parsed;
    } else if (auto const resolved = resolveReplaySubjectId(choice)) {
        rawId = resolved->rawID;
    }
    if (!rawId) return std::nullopt;

    EntityAnchorMeta meta;
    {
        std::lock_guard lock(mEntityAnchorMutex);
        auto const      it = mEntityAnchors.find(*rawId);
        if (it == mEntityAnchors.end()) return std::nullopt;
        meta = it->second;
    }

    if (meta.renderKey) {
        if (auto const pose = visuals::sampleReplayEntityPose(
                *meta.renderKey,
                time,
                meta.isRecorder,
                meta.isPlayer,
                meta.eyeHeight,
                meta.postureOffsetY
            )) {
            return keyframe::CameraRenderState{
                pose->position.x,
                pose->position.y,
                pose->position.z,
                pose->yaw,
                pose->pitch,
                0.0f,
                70.0f,
            };
        }
    }

    if (!std::isfinite(meta.fallbackX) || !std::isfinite(meta.fallbackY) || !std::isfinite(meta.fallbackZ)) {
        return std::nullopt;
    }
    return keyframe::CameraRenderState{
        meta.fallbackX,
        meta.fallbackY,
        meta.fallbackZ,
        meta.fallbackYaw,
        meta.fallbackPitch,
        0.0f,
        70.0f,
    };
}

bool ReplaySession::isOnClientThread() const {
    auto const owner = mClientThreadId.load(std::memory_order_acquire);
    return owner != std::thread::id{} && owner == std::this_thread::get_id();
}

void ReplaySession::clearBlockPickState() {
    std::scoped_lock lock(mBlockPickMutex);
    mPendingBlockPick.reset();
    mCompletedBlockPick.reset();
}

void ReplaySession::processPendingBlockPick() {
    std::optional<PendingBlockPickRequest> request;
    {
        std::scoped_lock lock(mBlockPickMutex);
        if (!mPendingBlockPick) return;
        request = std::exchange(mPendingBlockPick, std::nullopt);
    }
    auto const       block = pickBlock(request->origin, request->direction, request->maxDistance);
    std::scoped_lock lock(mBlockPickMutex);
    mCompletedBlockPick = CompletedBlockPick{request->token, block};
}

uint64_t ReplaySession::requestBlockPick(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) {
    std::scoped_lock lock(mBlockPickMutex);
    uint64_t const   token = mNextBlockPickToken++;
    if (mNextBlockPickToken == 0) ++mNextBlockPickToken;
    mPendingBlockPick = PendingBlockPickRequest{token, origin, direction, maxDistance};
    return token;
}

ReplaySession::BlockPickResult ReplaySession::pollBlockPick(uint64_t token) const {
    if (token == 0) return {};
    std::scoped_lock lock(mBlockPickMutex);
    if (!mCompletedBlockPick || mCompletedBlockPick->token != token) return {};
    return BlockPickResult{true, mCompletedBlockPick->block};
}

state::editing::model::Vec3 ReplaySession::clipCameraRay(
    state::editing::model::Vec3 const& anchor,
    state::editing::model::Vec3 const& target
) const {
    // BlockSource is only safe on the client main thread; other threads fall back to the unclipped target.
    if (!isOnClientThread()) return target;
    if (!mReplayPlayer || !mReplayWorldJoined || mPendingReplayDimension) return target;
    float const dx       = target.x - anchor.x;
    float const dy       = target.y - anchor.y;
    float const dz       = target.z - anchor.z;
    float const distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!std::isfinite(distance) || distance <= 1e-4f) return target;

    constexpr float WallMargin = 0.2f;
    ::Vec3 const    start{anchor.x, anchor.y, anchor.z};
    ::Vec3 const    end{target.x, target.y, target.z};
    auto const      hit = mReplayPlayer->getDimensionBlockSource().clip(
        start,
        end,
        false,
        ShapeType::CollisionForCamera,
        static_cast<int>(std::ceil(distance)) + 1,
        false,
        false,
        nullptr,
        [](BlockSource const&, Block const&, bool) { return true; },
        false
    );
    if (hit.mType != HitResultType::Tile) return target;

    float const hx      = hit.mPos.x - anchor.x;
    float const hy      = hit.mPos.y - anchor.y;
    float const hz      = hit.mPos.z - anchor.z;
    float const hitDist = std::sqrt(hx * hx + hy * hy + hz * hz);
    float const clamped = std::clamp(hitDist - WallMargin, 0.0f, distance);
    float const scale   = clamped / distance;
    return {anchor.x + dx * scale, anchor.y + dy * scale, anchor.z + dz * scale};
}

std::optional<std::array<int, 3>> ReplaySession::pickBlock(
    state::editing::model::Vec3 const& origin,
    state::editing::model::Vec3 const& direction,
    float                              maxDistance
) const {
    // BlockSource is only safe on the client main thread; off-thread callers must use requestBlockPick/pollBlockPick.
    if (!isOnClientThread()) return std::nullopt;
    if (!mReplayPlayer || !mReplayWorldJoined || mPendingReplayDimension) return std::nullopt;
    if (!std::isfinite(maxDistance) || maxDistance <= 0.0f) return std::nullopt;
    if (!std::isfinite(origin.x) || !std::isfinite(origin.y) || !std::isfinite(origin.z)) return std::nullopt;
    if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z)) return std::nullopt;
    float const lenSq = direction.x * direction.x + direction.y * direction.y + direction.z * direction.z;
    if (!std::isfinite(lenSq)) return std::nullopt;
    float const len = std::sqrt(lenSq);
    if (len <= 1e-5f) return std::nullopt;
    state::editing::model::Vec3 const dir{direction.x / len, direction.y / len, direction.z / len};
    // Short segments, like the camera clip: one long ray can end in unloaded chunks before reaching nearby terrain.
    constexpr float Segment = 16.0f;
    auto&           region  = mReplayPlayer->getDimensionBlockSource();
    for (float from = 0.0f; from < maxDistance; from += Segment) {
        float const  to = std::min(maxDistance, from + Segment);
        ::Vec3 const start{origin.x + dir.x * from, origin.y + dir.y * from, origin.z + dir.z * from};
        ::Vec3 const end{origin.x + dir.x * to, origin.y + dir.y * to, origin.z + dir.z * to};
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
    }
    return std::nullopt;
}

void ReplaySession::parkObserverAfterFollow() {
    if (!mFollowExitParkPending) return;
    // An export drives the observer and syncs it when it ends; a dimension change teleports it on both sides.
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || mPendingReplayDimension) {
        mFollowExitParkPending = false;
        return;
    }
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    mFollowExitParkPending = false;
    if (auto const pose = mFollowHeldPose ? mFollowHeldPose : sampleSubjectFollowState()) {
        auto landed = *pose;
        if (!editor::input::isGameInputCaptured()) {
            if (auto const subject = sampleSubjectFollowState()) {
                float const dx = landed.x - subject->x;
                float const dy = landed.y - subject->y;
                float const dz = landed.z - subject->z;
                if (dx * dx + dy * dy + dz * dz < 1.0f) {
                    landed = freeCameraSubjectPose(*mReplayPlayer, *subject);
                }
            }
        }
        parkObserverAtPose(landed);
        return;
    }
    // No pose to park at (a seek is streaming in): pin the server to where following left the client.
    auto const position = mReplayPlayer->getPosition();
    auto const rotation = mReplayPlayer->getRotation();
    syncObserverServerPosition(position, rotation);
}

// The preview moved the server copy only on chunk changes; once it stops driving the observer, pin the server.
void ReplaySession::releasePreviewObserver() {
    mLastObserverServerSyncChunk.reset();
    if (!std::exchange(mObserverPreviewInRange, false)) return;
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    teleportReplayPlayer(mLastObserverPreviewFeet, mLastObserverPreviewRotation);
    cancelNativeMovementInterpolation(
        *mReplayPlayer,
        mLastObserverPreviewFeet,
        mLastObserverPreviewRotation,
        mLastObserverPreviewRotation.y
    );
    syncObserverServerPosition(mLastObserverPreviewFeet, mLastObserverPreviewRotation);
}

namespace {
// Servers such as Hive append "\nLevel N" to name tags. Menus and logs need a single line.
std::string firstNameLine(std::string name) {
    if (auto const cut = name.find_first_of("\r\n"); cut != std::string::npos) name.resize(cut);
    while (!name.empty() && name.back() == ' ') name.pop_back();
    return name;
}
} // namespace

void ReplaySession::rememberReplayPlayer(std::string uuid, std::string name, ActorUniqueID id, bool recorder) {
    name = firstNameLine(std::move(name));
    std::lock_guard lock(mReplayPlayersMutex);
    auto const      found = mReplayPlayers.find(uuid);
    if (found == mReplayPlayers.end()) {
        mReplayPlayers.emplace(std::move(uuid), ReplayPlayerRecord{id, std::move(name), recorder, true});
        return;
    }
    found->second.id       = id;
    found->second.recorder = recorder;
    found->second.present  = true;
    if (!name.empty()) found->second.name = std::move(name);
}

void ReplaySession::noteReplayIdentity(std::string uuid, std::string name, ActorUniqueID id, bool recorder) {
    name = firstNameLine(std::move(name));
    std::lock_guard lock(mReplayPlayersMutex);
    auto const      found = mReplayPlayers.find(uuid);
    if (found == mReplayPlayers.end()) {
        mReplayPlayers.emplace(std::move(uuid), ReplayPlayerRecord{id, std::move(name), recorder, false});
        return;
    }
    found->second.id       = id;
    found->second.recorder = recorder;
    if (!name.empty()) found->second.name = std::move(name);
}

void ReplaySession::forgetReplayIdentity(std::string const& uuid) {
    std::lock_guard lock(mReplayPlayersMutex);
    mReplayPlayers.erase(uuid);
}

void ReplaySession::markReplayPlayerAbsent(ActorUniqueID id) {
    std::lock_guard lock(mReplayPlayersMutex);
    for (auto& [uuid, record] : mReplayPlayers) {
        (void)uuid;
        if (record.id == id) record.present = false;
    }
}

void ReplaySession::clearReplayPlayers(bool clearChoice) {
    restoreObserverSkin();
    std::lock_guard lock(mReplayPlayersMutex);
    if (!clearChoice) {
        for (auto& [uuid, record] : mReplayPlayers) {
            (void)uuid;
            record.present = false;
        }
        return;
    }
    mReplayPlayers.clear();
    mReplaySubjectChoice.clear();
    mShotSubject.reset();
    mReplaySubjectGapChoice.clear();
    mReplaySubjectEntityMissingTicks    = 0;
    mReplaySubjectEntityMissingLastTick = -1;
    {
        std::lock_guard entitiesLock(mReplayEntitiesMutex);
        mReplayEntities.clear();
    }
    {
        std::lock_guard anchorLock(mEntityAnchorMutex);
        mEntityAnchors.clear();
        mRecorderAnchorId.reset();
    }
    mObserverOriginalSkin.reset();
    mObserverSkinApplied = false;
}

void ReplaySession::refreshReplayPlayerRoster() {
    if (!mReplayPlayer || mPendingReplayDimension || mPendingSnapshotApply || chunkInjectionHoldsReplay()) return;

    auto&      level     = mReplayPlayer->getLevel();
    auto const dimension = mReplayPlayer->getDimensionId();
    auto const actors    = level.getRuntimeActorList();
    struct LivePlayer {
        ActorUniqueID id;
        std::string   name;
        bool          recorder{};
    };
    std::unordered_map<std::string, LivePlayer> live;
    live.reserve(actors.size());
    auto const collectPlayer = [&](Player const& player) {
        if (&player == mReplayPlayer || player.getDimensionId() != dimension) return;
        std::string uuid = player.getUuid().asString();
        if (uuid.empty()) return;
        auto const uniqueId = player.getOrCreateUniqueID();
        bool const recorder = mRecordedLocalPlayerId && uniqueId == *mRecordedLocalPlayerId;
        live.insert_or_assign(std::move(uuid), LivePlayer{uniqueId, firstNameLine(player.getNameTag()), recorder});
    };
    for (auto const* actor : actors) {
        if (!actor || !actor->isPlayer()) continue;
        collectPlayer(static_cast<Player const&>(*actor));
    }
    level.forEachPlayer([&](Player& player) {
        collectPlayer(player);
        return true;
    });

    std::lock_guard                 lock(mReplayPlayersMutex);
    bool                            changed = false;
    std::unordered_set<std::string> spawned;
    spawned.reserve(live.size());
    for (auto& [uuid, info] : live) {
        spawned.insert(uuid);
        auto const found = mReplayPlayers.find(uuid);
        if (found == mReplayPlayers.end()) {
            auto name = info.name.empty() ? uuid : std::move(info.name);
            mReplayPlayers.emplace(uuid, ReplayPlayerRecord{info.id, std::move(name), info.recorder, true});
            changed = true;
            continue;
        }
        auto& record = found->second;
        if (record.id != info.id || record.recorder != info.recorder || !record.present) changed = true;
        record.id       = info.id;
        record.recorder = info.recorder;
        record.present  = true;
        // The player list name is the identity; the name tag only fills a missing one.
        bool const unnamed = record.name.empty() || record.name == uuid;
        if (unnamed && !info.name.empty() && record.name != info.name) {
            record.name = std::move(info.name);
            changed     = true;
        }
    }
    for (auto& [uuid, record] : mReplayPlayers) {
        if (spawned.contains(uuid) || !record.present) continue;
        record.present = false;
        changed        = true;
    }
    if (!changed) return;
    int present = 0;
    for (auto const& [uuid, record] : mReplayPlayers) {
        (void)uuid;
        if (record.present) ++present;
    }
    getLogger().debug(
        "replay player list refreshed present={} identity={} tick={}",
        present,
        mReplayPlayers.size(),
        mCurrentTick
    );
}

std::string ReplaySession::replaySubjectChoice() const {
    std::lock_guard lock(mReplayPlayersMutex);
    return mShotSubject ? *mShotSubject : mReplaySubjectChoice;
}

std::string ReplaySession::userReplaySubjectChoice() const {
    std::lock_guard lock(mReplayPlayersMutex);
    return mReplaySubjectChoice;
}

std::vector<ReplaySession::ReplayPlayerInfo> ReplaySession::replayPlayers() const {
    std::vector<ReplayPlayerInfo> recorder;
    std::vector<ReplayPlayerInfo> others;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        recorder.reserve(mReplayPlayers.size());
        for (auto const& [uuid, record] : mReplayPlayers) {
            ReplayPlayerInfo info{uuid, record.name, record.recorder, record.present};
            if (record.recorder) recorder.push_back(std::move(info));
            else others.push_back(std::move(info));
        }
    }
    auto const byName = [](ReplayPlayerInfo const& a, ReplayPlayerInfo const& b) { return a.name < b.name; };
    std::sort(recorder.begin(), recorder.end(), byName);
    std::sort(others.begin(), others.end(), byName);
    recorder.insert(recorder.end(), others.begin(), others.end());
    return recorder;
}

void ReplaySession::setReplaySubjectChoice(std::string uuid) {
    bool changed = false;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        changed              = mReplaySubjectChoice != uuid;
        mReplaySubjectChoice = std::move(uuid);
    }
    if (changed) {
        mReplaySubjectEntityMissingTicks    = 0;
        mReplaySubjectEntityMissingLastTick = -1;
        resetThirdPersonOrbit();
        getLogger().debug("replay subject choice={}", replaySubjectChoice());
    }
    rebindReplaySubject();
}

std::optional<int64_t> ReplaySession::parseEntityChoice(std::string_view choice) {
    if (!choice.starts_with(EntityChoicePrefix)) return std::nullopt;
    choice.remove_prefix(EntityChoicePrefix.size());
    int64_t value{};
    auto const [end, error] = std::from_chars(choice.data(), choice.data() + choice.size(), value);
    if (error != std::errc{} || end != choice.data() + choice.size()) return std::nullopt;
    return value;
}

std::optional<ActorUniqueID> ReplaySession::resolveReplaySubjectId(std::string const& choice) const {
    if (choice.empty()) return mRecordedLocalPlayerId;
    if (auto const raw = parseEntityChoice(choice)) return ActorUniqueID{*raw};
    std::lock_guard lock(mReplayPlayersMutex);
    auto const      it = mReplayPlayers.find(choice);
    if (it == mReplayPlayers.end()) return std::nullopt;
    return it->second.id;
}

std::optional<int64_t> ReplaySession::resolveReplaySubjectRawId(std::string const& choice) const {
    auto const id = resolveReplaySubjectId(choice);
    if (!id) return std::nullopt;
    return id->rawID;
}

Level* ReplaySession::getActiveLevel() const noexcept {
    if (!mActive || !mReplayWorldJoined || !mReplayPlayer) return nullptr;
    auto& level = mReplayPlayer->getLevel();
    return isReplayLevel(level) ? &level : nullptr;
}

IClientInstance* ReplaySession::getExportClientInstance() const noexcept {
    auto client = ll::service::getClientInstance();
    return client ? static_cast<IClientInstance*>(client.as_ptr()) : nullptr;
}

std::optional<int> ReplaySession::getObserverDimensionId() const noexcept {
    if (!mActive || !mReplayWorldJoined || !mReplayPlayer) return std::nullopt;
    return mReplayPlayer->getDimensionId().mValue;
}

void ReplaySession::refreshReplayEntityList() {
    std::vector<ReplayEntityInfo>                 entities;
    std::unordered_map<int64_t, EntityAnchorMeta> anchors;
    std::optional<int64_t>                        recorderAnchorId;
    if (mReplayPlayer) {
        auto&                                    level    = mReplayPlayer->getLevel();
        auto const                               observer = mReplayPlayer->getPosition();
        std::unordered_map<int64_t, std::string> playerUuids;
        {
            std::lock_guard lock(mReplayPlayersMutex);
            for (auto const& [uuid, record] : mReplayPlayers) playerUuids.emplace(record.id.rawID, uuid);
        }

        auto processEntity = [&](ActorUniqueID const& id, bool addToList) {
            Actor* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || actor->mRemoved) return;
            bool const player = actor->isPlayer();
            bool const isMob  = !player && actor->hasCategory(ActorCategory::Mob);
            if ((player || isMob) && !actor->isAlive()) return;

            bool const isRecorder = player && mRecordedLocalPlayerId && *mRecordedLocalPlayerId == id;
            if (isRecorder) recorderAnchorId = id.rawID;

            auto const  position  = actor->getPosition();
            auto const& box       = actor->getAABB();
            float const boxHeight = std::isfinite(box.max.y - box.min.y) ? std::max(0.0f, box.max.y - box.min.y) : 0.0f;

            float eyeHeight = 0.0f;
            if (!player) {
                if (isMob) {
                    eyeHeight = entityEyeHeight(*actor);
                } else {
                    float const eye = actor->getEyePos().y - position.y;
                    if (std::isfinite(eye) && eye > 0.05f && eye < 64.0f) {
                        eyeHeight = eye;
                    } else if (boxHeight > 0.05f) {
                        eyeHeight = boxHeight * 0.5f;
                    }
                }
            }

            float postureOffsetY = 0.0f;
            if (player && !isRecorder) {
                if (actor->getStatusFlag(ActorFlags::Swimming) || actor->getStatusFlag(ActorFlags::Crawling)
                    || actor->getStatusFlag(ActorFlags::Gliding)) {
                    postureOffsetY = -1.22f;
                } else if (actor->getStatusFlag(ActorFlags::Sneaking)) {
                    postureOffsetY = -0.35f;
                }
            }

            std::optional<visuals::EntityRenderKey> renderKey;
            if (auto const rk = mEntityRenderKeys.find(id); rk != mEntityRenderKeys.end()) {
                renderKey = rk->second;
            } else {
                renderKey = replayEntityRenderKey(level, id);
            }

            auto const       pose = replayRenderPose(*actor);
            EntityAnchorMeta meta;
            meta.renderKey      = renderKey;
            meta.isRecorder     = isRecorder;
            meta.isPlayer       = player;
            meta.eyeHeight      = eyeHeight;
            meta.postureOffsetY = postureOffsetY;
            meta.fallbackX      = pose.position.x;
            meta.fallbackY      = pose.position.y + (player ? (isRecorder ? 0.0f : postureOffsetY) : eyeHeight);
            meta.fallbackZ      = pose.position.z;
            meta.fallbackYaw    = player ? pose.yaw : pose.headYaw;
            meta.fallbackPitch  = pose.pitch;
            anchors.insert_or_assign(id.rawID, meta);

            if (!addToList) return;

            ReplayEntityInfo info;
            info.player   = player;
            info.mob      = isMob;
            info.filter   = static_cast<uint8_t>(visuals::replayEntityFilterCategory(*actor));
            info.recorder = isRecorder;
            if (isRecorder) {
                // the empty choice
            } else if (player) {
                auto const uuid = playerUuids.find(id.rawID);
                if (uuid == playerUuids.end()) return;
                info.choice = uuid->second;
            } else {
                info.choice = entityChoice(id.rawID);
            }
            info.label = plainNameTag(actor->getNameTag());
            if (info.label.empty()) info.label = entityTypeLabel(*actor);
            info.x      = position.x;
            info.y      = player ? box.min.y : position.y;
            info.z      = position.z;
            info.height = boxHeight > 0.0f ? boxHeight : 1.0f;
            if (!std::isfinite(info.x) || !std::isfinite(info.y) || !std::isfinite(info.z)) return;
            float const dx = info.x - observer.x;
            float const dy = info.y - observer.y;
            float const dz = info.z - observer.z;
            info.distance  = std::sqrt(dx * dx + dy * dy + dz * dz);
            entities.push_back(std::move(info));
        };

        // Every recorded add, not only the actors that moved: a stationary entity has no render key yet.
        entities.reserve(mRecordedEntityIds.size());
        anchors.reserve(mRecordedEntityIds.size() + 1);
        for (auto const& id : mRecordedEntityIds) processEntity(id, true);
        if (mRecordedLocalPlayerId && !anchors.contains(mRecordedLocalPlayerId->rawID)) {
            processEntity(*mRecordedLocalPlayerId, true);
        }

        std::sort(entities.begin(), entities.end(), [](ReplayEntityInfo const& a, ReplayEntityInfo const& b) {
            return a.distance < b.distance;
        });
    }
    {
        std::lock_guard anchorLock(mEntityAnchorMutex);
        mEntityAnchors    = std::move(anchors);
        mRecorderAnchorId = recorderAnchorId;
    }
    std::lock_guard lock(mReplayEntitiesMutex);
    mReplayEntities = std::move(entities);
}

std::vector<ReplaySession::ReplayEntityInfo> ReplaySession::replayEntities() const {
    std::lock_guard lock(mReplayEntitiesMutex);
    return mReplayEntities;
}

std::string ReplaySession::replaySubjectLabel(std::string const& choice) const {
    {
        std::lock_guard lock(mReplayEntitiesMutex);
        for (auto const& entity : mReplayEntities) {
            if (entity.choice == choice) return entity.label;
        }
    }
    std::lock_guard lock(mReplayPlayersMutex);
    if (auto const it = mReplayPlayers.find(choice); it != mReplayPlayers.end() && !it->second.name.empty()) {
        return it->second.name;
    }
    return choice;
}

void ReplaySession::applyObserverSkin(SerializedSkinRef const& skin) {
    if (!mReplayPlayer || !skin.mSkinImpl) return;
    if (!mObserverOriginalSkin) {
        auto const& current = mReplayPlayer->mSkin;
        if (current && current->mSkinImpl) {
            mObserverOriginalSkin  = std::make_unique<SerializedSkinRef>();
            *mObserverOriginalSkin = *current;
        }
    }
    mReplayPlayer->updateSkin(skin, static_cast<int>(mReplayPlayer->getClientSubId()));
    mReplayPlayer->mFirstPersonAnimationComponent.reset();
    mObserverSkinApplied = true;
}

void ReplaySession::restoreObserverSkin() {
    if (!mObserverSkinApplied || !mReplayPlayer || !mObserverOriginalSkin || !mObserverOriginalSkin->mSkinImpl) {
        mObserverSkinApplied = false;
        return;
    }
    mReplayPlayer->updateSkin(*mObserverOriginalSkin, static_cast<int>(mReplayPlayer->getClientSubId()));
    mReplayPlayer->mFirstPersonAnimationComponent.reset();
    mObserverSkinApplied = false;
    getLogger().debug("replay observer skin restored");
}

void ReplaySession::restoreFollowedPlayerHud() {
    if (!mFollowedHudMirror || !mFollowedHudMirror->active) {
        mFollowedHudMirror.reset();
        return;
    }
    auto* observer = mReplayPlayer;
    auto  mirror   = std::move(mFollowedHudMirror);
    if (!observer) return;

    auto& inventory = observer->getInventory();
    for (int slot = 0; slot < 9; ++slot) inventory.setItem(slot, mirror->savedHotbar[static_cast<size_t>(slot)]);
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        observer->setArmor(HudArmorSlots[index], mirror->savedArmor[index]);
    }
    observer->setOffhandSlot(mirror->savedOffhand);
    if (observer->mInventory) (void)observer->mInventory->selectSlot(mirror->savedSelected, ContainerID::Inventory);
    for (auto const& attribute : mirror->savedAttributes) writeHudAttribute(*observer, attribute);
    getLogger().debug(
        "replay hud restored selected={} attributes={} diverted={}",
        mirror->savedSelected,
        mirror->savedAttributes.size(),
        mirror->diverted
    );
}

void ReplaySession::syncFollowedPlayerHud() {
    if (!mReplayPlayer) {
        restoreFollowedPlayerHud();
        return;
    }
    bool const showOther =
        visuals::isReplaySubjectViewDriven() && visuals::hasReplaySubject() && !visuals::isReplaySubjectRecorder();
    if (!showOther) {
        restoreFollowedPlayerHud();
        if (visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder() && mRecordedLocalPlayerId) {
            Actor* recorded = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false);
            if (recorded && recorded->isPlayer()) {
                visuals::setReplayHudGameType(static_cast<int>(static_cast<Player*>(recorded)->getPlayerGameType()));
            }
        }
        return;
    }

    std::string const choice = replaySubjectChoice();
    if (choice.empty()) {
        restoreFollowedPlayerHud();
        return;
    }
    ActorUniqueID id;
    std::string   name;
    {
        std::lock_guard lock(mReplayPlayersMutex);
        auto const      found = mReplayPlayers.find(choice);
        if (found == mReplayPlayers.end() || !found->second.present || found->second.recorder) {
            restoreFollowedPlayerHud();
            return;
        }
        id   = found->second.id;
        name = found->second.name;
    }
    Actor* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer || !actor->isPlayer()) {
        restoreFollowedPlayerHud();
        return;
    }

    auto& subject = static_cast<Player&>(*actor);
    auto  mode    = subject.getPlayerGameType();
    if (mode == GameType::Spectator || mode == GameType::Default || mode == GameType::Undefined) {
        mode = GameType::Survival;
    }
    visuals::setReplayHudGameType(static_cast<int>(mode));

    if (!mFollowedHudMirror) mFollowedHudMirror = std::make_unique<FollowedHudMirror>();
    auto& mirror    = *mFollowedHudMirror;
    auto& inventory = mReplayPlayer->getInventory();
    if (!mirror.active || mirror.subjectId != id) {
        if (mirror.active) {
            for (auto& written : mirror.writtenHotbar) written = ItemStack{};
            for (auto& written : mirror.writtenArmor) written = ItemStack{};
            mirror.writtenOffhand  = ItemStack{};
            mirror.writtenSelected = -1;
        } else {
            for (int slot = 0; slot < 9; ++slot)
                mirror.savedHotbar[static_cast<size_t>(slot)] = inventory.getItem(slot);
            for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
                mirror.savedArmor[index] = mReplayPlayer->getArmor(HudArmorSlots[index]);
            }
            mirror.savedOffhand  = mReplayPlayer->getOffhandSlot();
            mirror.savedSelected = mReplayPlayer->getSelectedItemSlot();
            mirror.savedAttributes.clear();
            for (auto const* attribute : hudAttributes()) {
                if (auto value = readHudAttribute(*mReplayPlayer, *attribute)) {
                    mirror.savedAttributes.push_back(std::move(*value));
                }
            }
        }
        mirror.subjectId  = id;
        mirror.active     = true;
        mirror.forceWrite = true;
        getLogger().debug("replay hud mirrored name={}", name);
    } else {
        // Anything that changed the observer behind the mirror's back is the recorder's own state; keep it for the
        // restore.
        for (int slot = 0; slot < 9; ++slot) {
            auto const& live = inventory.getItem(slot);
            if (!sameHudStack(live, mirror.writtenHotbar[static_cast<size_t>(slot)])) {
                mirror.savedHotbar[static_cast<size_t>(slot)] = live;
            }
        }
        for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
            auto const& live = mReplayPlayer->getArmor(HudArmorSlots[index]);
            if (!sameHudStack(live, mirror.writtenArmor[index])) mirror.savedArmor[index] = live;
        }
        auto const& offhand = mReplayPlayer->getOffhandSlot();
        if (!sameHudStack(offhand, mirror.writtenOffhand)) mirror.savedOffhand = offhand;
        int const selected = mReplayPlayer->getSelectedItemSlot();
        if (selected != mirror.writtenSelected) mirror.savedSelected = selected;
    }

    // A remote player's own inventory only ever holds what the vanilla handler put there, and its selected slot stays
    // 0, so the hotbar is rebuilt from the recorded MobEquipment slots. The held item is always the latest truth.
    // Rewriting an unchanged slot every tick resets the slot's render state and makes the hotbar flicker.
    bool const          force   = std::exchange(mirror.forceWrite, false);
    auto const          tracked = gReplayHotbars.find(subject.getRuntimeID().rawID);
    ReplayHotbar const* hotbar  = tracked == gReplayHotbars.end() ? nullptr : &tracked->second;
    int const           selected =
        std::clamp(hotbar && hotbar->selected >= 0 ? hotbar->selected : subject.getSelectedItemSlot(), 0, 8);
    auto& subjectInventory = subject.getInventory();
    for (int slot = 0; slot < 9; ++slot) {
        ItemStack item = subjectInventory.getItem(slot);
        if (item.isNull() && hotbar) item = hotbar->items[static_cast<size_t>(slot)];
        if (slot == selected) item = subject.getCarriedItem();
        if (force || !sameHudStack(item, inventory.getItem(slot))) inventory.setItem(slot, item);
        mirror.writtenHotbar[static_cast<size_t>(slot)] = item;
    }
    for (size_t index = 0; index < HudArmorSlots.size(); ++index) {
        ItemStack item = subject.getArmor(HudArmorSlots[index]);
        if (force || !sameHudStack(item, mReplayPlayer->getArmor(HudArmorSlots[index]))) {
            mReplayPlayer->setArmor(HudArmorSlots[index], item);
        }
        mirror.writtenArmor[index] = item;
    }
    ItemStack offhand = subject.getOffhandSlot();
    if (force || !sameHudStack(offhand, mReplayPlayer->getOffhandSlot())) mReplayPlayer->setOffhandSlot(offhand);
    mirror.writtenOffhand = offhand;
    if ((force || mReplayPlayer->getSelectedItemSlot() != selected) && mReplayPlayer->mInventory) {
        (void)mReplayPlayer->mInventory->selectSlot(selected, ContainerID::Inventory);
    }
    mirror.writtenSelected = selected;

    // Hearts, hunger and the experience bar are drawn from the observer's attributes.
    for (auto const* attribute : hudAttributes()) {
        auto const wanted = readHudAttribute(subject, *attribute);
        if (!wanted) continue;
        auto const shown = readHudAttribute(*mReplayPlayer, *attribute);
        if (!force && shown && shown->current == wanted->current && shown->max == wanted->max) continue;
        writeHudAttribute(*mReplayPlayer, *wanted);
    }
}

void ReplaySession::rebindReplaySubject() {
    CompatSnapshotGuard compatScope{*this};

    auto const loseSubject = [this](std::string const& missing) {
        visuals::setReplaySubject(std::nullopt);
        restoreObserverSkin();
        restoreFollowedPlayerHud();
        if (missing.empty() || mReplaySubjectGapChoice == missing) return;
        mReplaySubjectGapChoice = missing;
        getLogger().debug("replay subject pending choice={} reason=missing", missing);
    };
    if (!mReplayPlayer) {
        loseSubject("");
        return;
    }
    std::string const choice = replaySubjectChoice();
    ActorUniqueID     id;
    bool              recorder = false;
    std::string       name;
    std::string       uuid;
    auto const        entityRaw = parseEntityChoice(choice);
    if (choice.empty()) {
        if (!mRecordedLocalPlayerId) {
            loseSubject("");
            return;
        }
        id       = *mRecordedLocalPlayerId;
        recorder = true;
    } else if (entityRaw) {
        id = ActorUniqueID{*entityRaw};
    } else {
        std::lock_guard lock(mReplayPlayersMutex);
        auto const      it = mReplayPlayers.find(choice);
        if (it == mReplayPlayers.end()) {
            loseSubject(choice);
            return;
        }
        id       = it->second.id;
        recorder = it->second.recorder;
        name     = it->second.name;
        uuid     = it->first;
    }
    if (choice.empty()) {
        std::lock_guard lock(mReplayPlayersMutex);
        for (auto const& [playerUuid, record] : mReplayPlayers) {
            if (record.id != id) continue;
            name = record.name;
            uuid = playerUuid;
            break;
        }
    }
    // A followed entity that stays gone hands the view back to the recorder.
    auto const loseEntity = [&]() {
        loseSubject(choice);
        // A seek catch-up replays the entity's add later; only played ticks count toward the grace.
        if (mSeekTargetTick >= 0 || isSeekPending()) return;
        if (mReplaySubjectEntityMissingLastTick == mCurrentTick) return;
        mReplaySubjectEntityMissingLastTick = mCurrentTick;
        if (++mReplaySubjectEntityMissingTicks < EntitySubjectGraceTicks) return;
        getLogger().debug(
            "replay subject entity gone choice={} tick={} missingTicks={} fallback=recorder",
            choice,
            mCurrentTick,
            mReplaySubjectEntityMissingTicks
        );
        setReplaySubjectChoice({});
    };
    Actor* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer
        || (entityRaw && (actor->mRemoved || (actor->hasCategory(ActorCategory::Mob) && !actor->isAlive())))) {
        if (entityRaw) loseEntity();
        else loseSubject(choice);
        return;
    }
    auto const renderKey = replayEntityRenderKey(actor->getLevel(), id);
    if (!renderKey) {
        if (entityRaw) loseEntity();
        else loseSubject(choice);
        return;
    }
    mReplaySubjectEntityMissingTicks    = 0;
    mReplaySubjectEntityMissingLastTick = -1;
    if (!mEntityRenderKeys.contains(id)) {
        auto const pose = replayRenderPose(*actor);
        mEntityRenderKeys.insert_or_assign(id, *renderKey);
        visuals::queueReplayEntityPose(*renderKey, pose, pose);
    }
    bool const  player    = actor->isPlayer();
    float const eyeHeight = player ? 0.0f : entityEyeHeight(*actor);
    bool const  changed   = !visuals::isReplaySubject(*renderKey) || visuals::isReplaySubjectRecorder() != recorder
                      || visuals::isReplaySubjectPlayer() != player;
    visuals::setReplaySubjectRecorder(recorder);
    visuals::setReplaySubjectEntity(player, eyeHeight);
    visuals::setReplaySubject(*renderKey);
    mReplaySubjectGapChoice.clear();
    if (!changed) return;
    if (!player) {
        if (name.empty()) name = plainNameTag(actor->getNameTag());
        getLogger().debug(
            "replay subject bound entity={} type={} name={} eyeHeight={:.2f}",
            id.rawID,
            actor->getTypeName(),
            name,
            eyeHeight
        );
    } else {
        getLogger().debug("replay subject bound recorder={} name={} uuid={}", recorder, name, uuid);
    }
    bool applied = false;
    if (actor->isPlayer()) {
        auto& subject = static_cast<Player&>(*actor);
        if (auto const& subjectSkin = subject.mSkin; subjectSkin && subjectSkin->mSkinImpl) {
            // Prefer the live actor skin over the player list entry: ClientSkinSystem rebuilds persona skins with a
            // session-local id and registers the renderer under the actor's rebuilt skin, not the recorded list entry.
            applyObserverSkin(*subjectSkin);
            getLogger().debug("replay observer skin applied from actor name={} uuid={}", name, uuid);
            applied = true;
        } else {
            auto const& entries = subject.getLevel().getPlayerList();
            auto const  entry   = entries.find(subject.getUuid());
            if (entry != entries.end() && entry->second.mSkin->mSkinImpl) {
                applyObserverSkin(*entry->second.mSkin);
                getLogger().debug("replay observer skin applied name={} uuid={}", name, uuid);
                applied = true;
            }
        }
    }
    if (!applied) restoreObserverSkin();
    updateReplaySubjectPosture(true);
}

void ReplaySession::updateReplaySubjectPosture(bool snap) {
    if (!mReplayPlayer || !visuals::hasReplaySubject()) return;
    auto const resolved = resolveReplaySubjectId(replaySubjectChoice());
    if (!resolved) return;
    ActorUniqueID const id    = *resolved;
    Actor*              actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer) return;
    // A growing baby or a resized slime changes its eyes; players use the recorded or measured offsets instead.
    if (!actor->isPlayer()) visuals::setReplaySubjectEntity(false, entityEyeHeight(*actor));
    visuals::noteReplaySubjectPosture(
        mCurrentTick,
        snap,
        visuals::ReplaySubjectPosture{
            actor->getStatusFlag(ActorFlags::Sneaking),
            actor->getStatusFlag(ActorFlags::Swimming),
            actor->getStatusFlag(ActorFlags::Crawling),
            actor->getStatusFlag(ActorFlags::Gliding),
            actor->getStatusFlag(ActorFlags::Sleeping),
            actor->isSleeping(),
        }
    );
}

// A snapshot wipes every player, and the chosen one may spawn a tick later or be absent from that snapshot.
void ReplaySession::refreshReplaySubjectBinding() {
    if (!mReplayPlayer || mPendingReplayDimension || mPendingSnapshotApply || chunkInjectionHoldsReplay()) return;
    if (visuals::hasReplaySubject()) {
        mReplaySubjectGapChoice.clear();
        return;
    }
    rebindReplaySubject();
}

// Teleports the viewer to the local player: a pending request lands once, following repeats per frame.
bool ReplaySession::updateSubjectFollow() {
    // Player input owns the camera, and a started export drives it from the export timeline.
    bool const exporting = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;
    if (isFollowingRecordedPlayer() && (editor::input::isGameInputCaptured() || exporting)) {
        setFollowRecordedPlayer(false);
    }
    bool const following = !exporting && isFollowViewActive();
    if (exporting) mTeleportToSubjectPending = false;
    if (!following && !mTeleportToSubjectPending) return false;

    if (!mNetworkHandler || !isReplayWorldReady() || mPendingSnapshotApply || isSeekPending()) return following;

    auto const sampled = sampleSubjectFollowState();
    if (!sampled) return following;
    auto const& state   = *sampled;
    bool const  oneShot = std::exchange(mTeleportToSubjectPending, false);
    if (oneShot && !following) {
        auto const landed = freeCameraSubjectPose(*mReplayPlayer, state);
        parkObserverAtPose(landed);
        getLogger().debug(
            "Observer teleported to the recorded player at tick {} ({:.2f}, {:.2f}, {:.2f})",
            mCurrentTick,
            landed.x,
            landed.y,
            landed.z
        );
        return false;
    }

    Vec3 const     feetPosition{state.x, state.y, state.z};
    Vec2 const     rotation{state.pitch, state.yaw};
    ChunkPos const chunk{feetPosition.x, feetPosition.z};
    bool const serverSyncNeeded = oneShot || !mLastObserverServerSyncChunk || mLastObserverServerSyncChunk->x != chunk.x
                               || mLastObserverServerSyncChunk->z != chunk.z;
    forceFirstPersonCamera();
    teleportReplayPlayer(feetPosition, rotation);
    cancelNativeMovementInterpolation(*mReplayPlayer, feetPosition, rotation, rotation.y);
    if (serverSyncNeeded) syncObserverServerPosition(feetPosition, rotation);
    return true;
}

std::optional<keyframe::CameraRenderState>
ReplaySession::sampleSubjectFollowState(std::optional<visuals::ReplaySampleTime> sampleTimeOverride) const {
    // The entity pose trails the camera by one tick; the camera time covers tick 0.
    auto time = sampleTimeOverride;
    if (!time) time = getEntityRenderSampleTime();
    if (!time) time = getCameraRenderSampleTime();
    if (!time) return std::nullopt;
    auto const pose = visuals::sampleReplaySubjectPose(*time);
    if (!pose) return std::nullopt;
    auto const& position = pose->position;
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)
        || !std::isfinite(pose->yaw) || !std::isfinite(pose->pitch)
        || (position.x == 0.0f && position.y == 0.0f && position.z == 0.0f)) {
        return std::nullopt;
    }
    // The recorded player's position is already its eye position; the recorded FOV carries the spyglass zoom.
    auto const fov = visuals::sampleReplaySubjectFov(*time);
    // The hand and vignette hooks read the sleep state sampled here.
    (void)visuals::sampleReplaySubjectViewWeight(*time);
    return keyframe::CameraRenderState{
        position.x,
        position.y,
        position.z,
        pose->yaw,
        pose->pitch,
        0.0f,
        fov && *fov > 1.0f && *fov < 179.0f ? *fov : 70.0f,
    };
}

// Server corrections land during the client update, after the previous frame's pin; pin again right before drawing.
std::optional<keyframe::CameraRenderState>
ReplaySession::pinFollowObserverForRender(std::optional<visuals::ReplaySampleTime> sampleTimeOverride) {
    if (!isFollowViewActive() || !mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler
        || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || mPendingReplayDimension) {
        mFollowHeldPose.reset();
        return std::nullopt;
    }
    // The tick stops while chunks or a snapshot stream in, but frames keep coming: keep the last pose.
    if (!isReplayWorldReady() || mPendingSnapshotApply || isSeekPending()) return mFollowHeldPose;

    auto state = sampleSubjectFollowState(sampleTimeOverride);
    if (!state) return mFollowHeldPose;
    cancelNativeMovementInterpolation(
        *mReplayPlayer,
        Vec3{state->x, state->y, state->z},
        Vec2{state->pitch, state->yaw},
        state->yaw
    );
    // The observer stays on the eyes so chunks and the server copy follow; only the drawn camera orbits around it.
    // The sample above refreshed the sleep weight, so a subject in bed already reads as first person here.
    if (isFollowViewThirdPerson() && visuals::isReplaySubjectThirdPerson()) {
        if (isFollowingRecordedPlayer()) {
            ThirdPersonOrbitState orbit;
            {
                std::lock_guard lock(mThirdPersonOrbitMutex);
                if (!mThirdPersonOrbit.initialized) {
                    mThirdPersonOrbit.yaw         = state->yaw;
                    mThirdPersonOrbit.pitch       = std::clamp(state->pitch, -89.0f, 89.0f);
                    mThirdPersonOrbit.distance    = 4.0f;
                    mThirdPersonOrbit.offset      = {0.0f, 0.0f, 0.0f};
                    mThirdPersonOrbit.initialized = true;
                }
                orbit = mThirdPersonOrbit;
            }
            float const fov       = state->fov > 0.0f ? state->fov : 70.0f;
            auto const  orbitPose = keyframe::computeCustomThirdPersonPose(
                *state,
                orbit.offset,
                orbit.distance,
                orbit.yaw,
                orbit.pitch,
                0.0f,
                fov,
                false
            );
            auto const clipped =
                clipCameraRay(orbitPose.anchor, {orbitPose.camera.x, orbitPose.camera.y, orbitPose.camera.z});
            state->x     = clipped.x;
            state->y     = clipped.y;
            state->z     = clipped.z;
            state->yaw   = orbitPose.camera.yaw;
            state->pitch = orbitPose.camera.pitch;
            state->fov   = orbitPose.camera.fov;
        } else {
            state = thirdPersonFollowPose(*mReplayPlayer, *state);
        }
    }
    mFollowHeldPose = state;
    return state;
}

void ReplaySession::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    mTimeOfDayOverride = ticks;
    visuals::setReplayWorldTimeOverride(mTimeOfDayOverride);
    enforceReplayWorldTime();
}

void ReplaySession::setWeatherOverride(visuals::ReplayWeatherMode mode) noexcept {
    if (mWeatherOverride != mode) {
        mWeatherOverride           = mode;
        mWeatherRendererNeedsPrime = mode == visuals::ReplayWeatherMode::Rain
                                  || mode == visuals::ReplayWeatherMode::Snow
                                  || mode == visuals::ReplayWeatherMode::Thunder;
        if (!mWeatherRendererNeedsPrime) mLastPrimedWeatherPos.reset();
    }
    visuals::setReplayWeatherOverride(mWeatherOverride);
    enforceReplayWorldTime();
}

void ReplaySession::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    if (!mActive) return;

    if (mReplayPlayer && (mReplayTime || mTimeOfDayOverride)) {
        int const effectiveInt =
            mTimeOfDayOverride ? static_cast<int>(std::floor(*mTimeOfDayOverride)) : *mReplayTime;
        auto& level = mReplayPlayer->getLevel();
        if (level.getTime() != effectiveInt) level.setTime(effectiveInt);
    }

    if (mReplayTime) {
        bool const daylightRunning =
            mRecordedDoDaylightCycle
            && (partialTickOverride.has_value() ? (mSeekTargetTick < 0) : (!mIsPaused && mSeekTargetTick < 0));
        float partial = 0.0f;
        if (daylightRunning) {
            if (partialTickOverride.has_value()) {
                partial = *partialTickOverride;
            } else if (auto const sample = getEntityRenderSampleTime()) {
                partial = sample->partialTick();
            }
        }
        visuals::setReplayWorldTimeState(*mReplayTime, daylightRunning, partial);
    }
    visuals::setReplayWorldTimeOverride(mTimeOfDayOverride);
    visuals::setReplayWeatherOverride(mWeatherOverride);

    if (mReplayPlayer) {
        auto& dimension = mReplayPlayer->getDimension();
        if (dimension.mHasWeather && dimension.mWeather.get() != nullptr) {
            float targetRain      = mRecordedRainLevel;
            float targetLightning = mRecordedLightningLevel;
            switch (mWeatherOverride) {
            case visuals::ReplayWeatherMode::Clear:
                targetRain      = 0.0f;
                targetLightning = 0.0f;
                break;
            case visuals::ReplayWeatherMode::Overcast:
            case visuals::ReplayWeatherMode::Rain:
            case visuals::ReplayWeatherMode::Snow:
                targetRain      = 1.0f;
                targetLightning = 0.0f;
                break;
            case visuals::ReplayWeatherMode::Thunder:
                targetRain      = 1.0f;
                targetLightning = 1.0f;
                break;
            case visuals::ReplayWeatherMode::Recorded:
                break;
            }
            bool const modeChanged         = (mWeatherOverride != mLastAppliedWeatherMode);
            bool const recordedRainChanged = (mRecordedRainLevel != mLastAppliedRecordedRainLevel);
            mLastAppliedWeatherMode        = mWeatherOverride;
            auto& weather                  = *dimension.mWeather;
            weather.mRainLevel             = targetRain;
            weather.mOldRainLevel          = targetRain;
            weather.mTargetRainLevel       = targetRain;
            weather.mLightningLevel        = targetLightning;
            weather.mOldLightningLevel     = targetLightning;
            weather.mTargetLightningLevel  = targetLightning;
            if (mWeatherOverride == visuals::ReplayWeatherMode::Clear) {
                weather.mFogLevel             = 0.0f;
                mLastAppliedRecordedRainLevel = -1.0f;
            } else if (mWeatherOverride != visuals::ReplayWeatherMode::Recorded) {
                weather.mFogLevel             = 1.0f;
                mLastAppliedRecordedRainLevel = -1.0f;
            } else if (modeChanged || recordedRainChanged) {
                weather.mFogLevel             = mRecordedRainLevel;
                mLastAppliedRecordedRainLevel = mRecordedRainLevel;
                if (mRecordedRainLevel > 0.0f) mWeatherRendererNeedsPrime = true;
            }
        }
    }
}

void ReplaySession::primePausedWeatherRenderer() {
    if (!mActive || !mWorldReady || mPendingReplayDimension) return;
    bool const needsPrecipitation =
        mWeatherOverride == visuals::ReplayWeatherMode::Rain || mWeatherOverride == visuals::ReplayWeatherMode::Snow
        || mWeatherOverride == visuals::ReplayWeatherMode::Thunder
        || (mWeatherOverride == visuals::ReplayWeatherMode::Recorded && mRecordedRainLevel > 0.0f);
    if (!needsPrecipitation) {
        mWeatherRendererNeedsPrime = false;
        mLastPrimedWeatherPos.reset();
        return;
    }
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;
    auto* playerRenderer = renderer->mLevelRendererPlayer.get();
    if (!playerRenderer) return;
    auto const& rawCamPos = playerRenderer->mWorldSpaceCamera->mPosition.get();
    Vec3 const  camPos{rawCamPos.x, rawCamPos.y, rawCamPos.z};
    bool const  forcePrime = mWeatherRendererNeedsPrime || !mLastPrimedWeatherPos;
    bool const  movedFar   = mIsPaused && mLastPrimedWeatherPos && camPos.distanceToSqr(*mLastPrimedWeatherPos) > 64.0f;
    if (!forcePrime && !movedFar) return;
    playerRenderer->tickRain();
    if (forcePrime) playerRenderer->tickRain();
    mWeatherRendererNeedsPrime = false;
    mLastPrimedWeatherPos      = camPos;
}

void ReplaySession::teleportReplayPlayer(Vec3 const& feetPosition, Vec2 const& rotation) {
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) return;
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
    if (!packet || !packet->mHandler) return;
    auto& move          = static_cast<MovePlayerPacket&>(*packet);
    move.mPlayerID      = mReplayPlayer->getRuntimeID();
    move.mPos           = feetPosition;
    move.mRot           = rotation;
    move.mYHeadRot      = rotation.y;
    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
    move.mTeleportData  = MovePlayerTeleportData{0, -1};
    // The spectator observer flies with noclip, so setting on-ground leaves ground friction stuck on it.
    move.mOnGround      = false;
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    mObserverServerPositionDirty = true;
}

void ReplaySession::invalidateObserverServerSync() noexcept {
    mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
    mObserverServerSyncCompletedSequence.store(
        mObserverServerSyncSequence.load(std::memory_order_acquire),
        std::memory_order_release
    );
}

void ReplaySession::syncObserverServerPosition(Vec3 const& feetPosition, Vec2 const& rotation) {
    if (!mReplayPlayer || !mReplayWorldJoined || mPendingReplayDimension) return;
    mLastObserverServerSyncChunk   = ChunkPos{feetPosition.x, feetPosition.z};
    auto const playerUuid          = mReplayPlayer->getUuid();
    auto const replayLevelId       = mReplayLevelId;
    auto const dimension           = mReplayPlayer->getDimensionId();
    auto const syncEpoch           = mObserverServerSyncEpoch.load(std::memory_order_acquire);
    auto*      syncEpochCounter    = &mObserverServerSyncEpoch;
    auto const syncSequence        = mObserverServerSyncSequence.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto*      allowedServerSubTicks    = &mAllowedServerSubTicks;
    auto*      syncSequenceCounter = &mObserverServerSyncSequence;
    auto*      completedSequenceCounter = &mObserverServerSyncCompletedSequence;
    Vec3 const serverPosition{feetPosition.x, feetPosition.y - kServerEyeHeight, feetPosition.z};
    mObserverServerPositionDirty = false;
    allowServerSubTicks(2);
    ll::thread::ServerThreadExecutor::getDefault().execute([playerUuid,
                                                            replayLevelId,
                                                            serverPosition,
                                                            rotation,
                                                            dimension,
                                                            syncEpoch,
                                                            syncEpochCounter,
                                                            syncSequence,
                                                            syncSequenceCounter,
                                                            completedSequenceCounter,
                                                            allowedServerSubTicks] {
        auto advanceCompleted = [syncSequence, completedSequenceCounter] {
            auto observed = completedSequenceCounter->load(std::memory_order_acquire);
            while (observed < syncSequence
                   && !completedSequenceCounter->compare_exchange_weak(
                       observed,
                       syncSequence,
                       std::memory_order_acq_rel,
                       std::memory_order_acquire
                   )) {}
        };
        auto markCompletedIfCurrent = [syncSequence, syncSequenceCounter, &advanceCompleted] {
            if (syncSequenceCounter->load(std::memory_order_acquire) == syncSequence) {
                advanceCompleted();
            }
        };
        if (syncEpochCounter->load(std::memory_order_acquire) != syncEpoch
            || syncSequenceCounter->load(std::memory_order_acquire) != syncSequence) {
            markCompletedIfCurrent();
            return;
        }
        auto level = ll::service::getLevel();
        if (!level || level->getLevelId() != replayLevelId) {
            markCompletedIfCurrent();
            return;
        }
        auto* player = level->getPlayer(playerUuid);
        if (!player) {
            markCompletedIfCurrent();
            return;
        }
        if (syncEpochCounter->load(std::memory_order_acquire) != syncEpoch
            || syncSequenceCounter->load(std::memory_order_acquire) != syncSequence) {
            markCompletedIfCurrent();
            return;
        }
        player->teleport(serverPosition, dimension, rotation);
        // The server may have consumed the initial allowance while this task was queued.
        if (syncEpochCounter->load(std::memory_order_acquire) == syncEpoch) {
            int current = allowedServerSubTicks->load(std::memory_order_acquire);
            while (current < 2
                   && !allowedServerSubTicks
                           ->compare_exchange_weak(current, 2, std::memory_order_acq_rel, std::memory_order_acquire)) {}
        }
        advanceCompleted();
    });
}

void ReplaySession::updateObserverPreview() {
    if (!mReplayPlayer || !mReplayWorldJoined) return;
    CompatSnapshotGuard compatScope{*this};
    updatePreviewShot();
    if (updateSubjectFollow()) {
        mPendingObserverPark.reset();
        return;
    }
    parkObserverAfterFollow();
    if (mPendingObserverPark && mNetworkHandler && isReplayWorldReady() && !mPendingSnapshotApply && !isSeekPending()
        && !mPendingReplayDimension && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
        auto const pose = *std::exchange(mPendingObserverPark, std::nullopt);
        parkObserverAtPose(pose);
        return;
    }
    if (mIsPaused) {
        if (!mPendingReplayDimension) updatePausedObserverPreview();
        return;
    }
    if (mPendingReplayDimension) return;
    if (!mNetworkHandler) return;
    if (!keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Preview)) {
        releasePreviewObserver();
        return;
    }
    auto const time = getCameraRenderSampleTime();
    if (!time) return;
    // Republishing (a track was toggled or edited) invalidates the cached pose, unlike merely leaving the range.
    auto const timelineGeneration = keyframe::previewTimelineGeneration();
    if (mObserverPreviewGeneration != timelineGeneration) {
        mObserverPreviewGeneration = timelineGeneration;
        releasePreviewObserver();
    }

    auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *time);
    if (!sample) {
        // Leaving the range: pin the observer and server to the last in-range pose.
        releasePreviewObserver();
        return;
    }
    mObserverPreviewInRange = true;

    // First-person spectator: camera sits at the feet, so the pose is the feet position.
    Vec3 const feetPosition{sample->state.x, sample->state.y, sample->state.z};
    Vec2 const rotation{sample->state.pitch, sample->state.yaw};
    mLastObserverPreviewFeet     = feetPosition;
    mLastObserverPreviewRotation = rotation;
    moveObserverTo(feetPosition, rotation);
}

void ReplaySession::moveObserverTo(Vec3 const& feetPosition, Vec2 const& rotation) {
    forceFirstPersonCamera();
    ChunkPos const cameraChunk{feetPosition.x, feetPosition.z};
    bool const     serverSyncNeeded = !mLastObserverServerSyncChunk || mLastObserverServerSyncChunk->x != cameraChunk.x
                               || mLastObserverServerSyncChunk->z != cameraChunk.z;
    teleportReplayPlayer(feetPosition, rotation);
    cancelNativeMovementInterpolation(*mReplayPlayer, feetPosition, rotation, rotation.y);
    if (serverSyncNeeded) syncObserverServerPosition(feetPosition, rotation);
}

void ReplaySession::syncPreviewObserverForTick(int targetTick, bool onlyIfMoved) {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || !mReplayPlayer || !mReplayWorldJoined
        || !mNetworkHandler || mPendingReplayDimension) {
        return;
    }
    if (isFollowViewActive() || editor::input::isGameInputCaptured()) return;
    auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Preview);
    if (!timeline) return;

    auto const moveIfNeeded = [&](Vec3 const& feetPosition, Vec2 const& rotation) {
        if (onlyIfMoved && mReplayPlayer->getPosition().distanceToSqr(feetPosition) <= 1e-4f) return;
        moveObserverTo(feetPosition, rotation);
    };

    auto const sampleTime = visuals::ReplaySampleTime::fromPreview(targetTick, 0.0f);
    if (sampleTime) {
        if (auto const sample = keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Preview, *sampleTime)) {
            moveIfNeeded(
                Vec3{sample->state.x, sample->state.y, sample->state.z},
                Vec2{sample->state.pitch, sample->state.yaw}
            );
            return;
        }
    }

    auto const shot = timeline->shotAt(targetTick);
    if (!shot || shot.isEvaluatorDriven()) return;
    auto const id = resolveReplaySubjectId(shot.subject);
    if (!id) return;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(*id, false);
    if (!actor || actor == mReplayPlayer) return;
    moveIfNeeded(actor->getPosition(), actor->getRotation());
}

void ReplaySession::syncSeekObserver() {
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler || mPendingReplayDimension) return;
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) {
        if (!mExportCameraViewpoint) return;
        Vec3 const target{mExportCameraViewpoint->x, mExportCameraViewpoint->y, mExportCameraViewpoint->z};
        if (mReplayPlayer->getPosition().distanceToSqr(target) > 1e-4f) {
            updateExportObserver(*mExportCameraViewpoint);
        }
        return;
    }
    syncPreviewObserverForTick(mPreviewPlayheadTick, true);
}

void ReplaySession::markReplayTickAdvanced() noexcept {
    mTickAdvancedAt.store(std::chrono::steady_clock::now(), std::memory_order_release);
    mFrozenPreviewPartial.store(-1.0f, std::memory_order_release);
}

// Backdate the tick start by the frozen fraction so the first resumed frame keeps the paused pose.
void ReplaySession::resumePreviewClockFromFrozenPartial() noexcept {
    auto const frozen = mFrozenPreviewPartial.exchange(-1.0f, std::memory_order_acq_rel);
    auto const speed  = effectivePlaybackSpeed();
    auto const offset = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(std::max(0.0f, frozen) / (20.0f * speed))
    );
    mTickAdvancedAt.store(std::chrono::steady_clock::now() - offset, std::memory_order_release);
}

float ReplaySession::previewPartialTick() const noexcept {
    auto const frozen = mFrozenPreviewPartial.load(std::memory_order_acquire);
    if (frozen >= 0.0f) return frozen;

    auto const advancedAt = mTickAdvancedAt.load(std::memory_order_acquire);
    if (advancedAt == SteadyTimePoint{}) return 0.0f;

    auto const speed = effectivePlaybackSpeed();
    auto const elapsed =
        std::chrono::duration_cast<std::chrono::duration<float>>(std::chrono::steady_clock::now() - advancedAt).count();
    constexpr float SecondsPerTick = 1.0f / 20.0f;
    return std::clamp(elapsed * speed / SecondsPerTick, 0.0f, 1.0f);
}

void ReplaySession::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    std::scoped_lock lock(mPreviewFreezeMutex);
    mPreviewFreezeTrack = track;
}

state::editing::model::FreezeTrack ReplaySession::previewFreezeTrackCopy() const {
    std::scoped_lock lock(mPreviewFreezeMutex);
    return mPreviewFreezeTrack;
}

int ReplaySession::previewWorldTargetTick(int playheadTick) const {
    int const clampedPlayhead = std::clamp(playheadTick, 0, getTotalTicks());
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) return clampedPlayhead;
    auto const track = previewFreezeTrackCopy();
    if (!keyframe::hasActiveFreezeTrack(track)) return clampedPlayhead;
    auto const eval = keyframe::evaluateFreezeAt(track, static_cast<long double>(clampedPlayhead));
    if (!eval.frozen) return clampedPlayhead;
    auto const worldTick = static_cast<int64_t>(std::floor(eval.clientTick));
    return static_cast<int>(std::clamp<int64_t>(worldTick, 0, getTotalTicks()));
}

// Native render alpha uses a different clock and can move replay sampling backwards.
std::optional<visuals::ReplaySampleTime> ReplaySession::getCameraRenderSampleTime() const noexcept {
    if (!mActive || !mReplayWorldJoined) return std::nullopt;

    auto const playheadTick = std::max(0, mPreviewPlayheadTick);
    return visuals::ReplaySampleTime::fromPreview(playheadTick, previewPartialTick());
}

// Pose history spans [appliedTick - 1, appliedTick], so entity sampling trails the camera by one tick.
std::optional<visuals::ReplaySampleTime> ReplaySession::getEntityRenderSampleTime() const noexcept {
    if (!mActive || !mReplayWorldJoined) return std::nullopt;

    auto const appliedTick = std::max(0, mCurrentTick);
    if (appliedTick == 0) return std::nullopt;
    auto const partial = previewPartialTick();
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
        auto const track = previewFreezeTrackCopy();
        if (keyframe::hasActiveFreezeTrack(track)) {
            long double const playhead =
                static_cast<long double>(std::max(0, mPreviewPlayheadTick)) + static_cast<long double>(partial);
            auto const eval = keyframe::evaluateFreezeAt(track, playhead);
            if (eval.frozen) {
                long double const entityTime = eval.clientTick - 1.0L;
                if (entityTime < 0.0L) return std::nullopt;
                auto const whole = static_cast<int64_t>(std::floor(entityTime));
                auto const frac  = static_cast<float>(entityTime - static_cast<long double>(whole));
                return visuals::ReplaySampleTime::fromPreview(whole, frac);
            }
        }
    }
    return visuals::ReplaySampleTime::fromPreview(appliedTick - 1, partial);
}

bool ReplaySession::beginExportTimeline(int startTick) {
    if (!mActive || mReplayFailed || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) return false;

    // The export warm-up waits for a menu-free scene, so a preview from before the export must not stay open.
    closeScreenPreview("exportBegin");
    popReplayScreen();
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
        mExportShotSubject.reset();
    }
    clearPreviewShot();
    setFollowRecordedPlayer(false);
    mTeleportToSubjectPending = false;
    startTick                 = std::clamp(startTick, 0, getTotalTicks());
    mIsPaused                 = true;
    mPlaybackTickAccumulator  = 0.0f;
    mResumeAfterFreezeSeek    = false;
    mPreviewPlayheadTick      = startTick;

    if (!mDeferredSeekEntityMoves.empty()) (void)flushDeferredSeekEntityMoves();
    restoreAfterSeekBulkCatchUp(false);
    mRequestedSeekTick.store(startTick, std::memory_order_release);
    mSeekTargetTick            = -1;
    mExportSeekRequested       = true;
    mSnapMovementDuringSeek    = false;
    mExportTargetTick          = startTick;
    mExportForceSnapshotOnSeek = true;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Initializing;
    invalidateObserverServerSync();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    publishCompatSnapshot();
    getLogger().debug("Export timeline initialization queued (startTick={}, currentTick={})", startTick, mCurrentTick);
    return true;
}

bool ReplaySession::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    if (!mActive || mReplayFailed || mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) return false;

    targetTick               = std::clamp(targetTick, 0, getTotalTicks());
    mIsPaused                = true;
    mPlaybackTickAccumulator = 0.0f;
    if (!mDeferredSeekEntityMoves.empty()) (void)flushDeferredSeekEntityMoves();
    restoreAfterSeekBulkCatchUp(false);
    mRequestedSeekTick.store(targetTick, std::memory_order_release);
    mSeekTargetTick            = -1;
    mExportSeekRequested       = true;
    mSnapMovementDuringSeek    = false;
    mExportTargetTick          = targetTick;
    mExportForceSnapshotOnSeek = forceSnapshot;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Initializing;
    invalidateObserverServerSync();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    publishCompatSnapshot();
    getLogger().debug(
        "Export cut seek queued (targetTick={}, currentTick={}, forceSnapshot={})",
        targetTick,
        mCurrentTick,
        forceSnapshot
    );
    return true;
}

void ReplaySession::setExportCameraViewpoint(std::optional<ReplayCameraViewpoint> viewpoint) noexcept {
    if (viewpoint
        && (!std::isfinite(viewpoint->x) || !std::isfinite(viewpoint->y) || !std::isfinite(viewpoint->z)
            || !std::isfinite(viewpoint->pitch) || !std::isfinite(viewpoint->yaw) || !std::isfinite(viewpoint->roll)
            || !std::isfinite(viewpoint->fov) || viewpoint->fov <= 1.0f || viewpoint->fov >= 179.0f)) {
        viewpoint.reset();
    }
    mExportCameraViewpoint = viewpoint;
}

std::optional<ReplayCameraViewpoint> ReplaySession::currentCameraViewpoint() const noexcept {
    if (!isReadyForExport()) return std::nullopt;
    auto const position = mReplayPlayer->getPosition();
    auto const rotation = mReplayPlayer->getRotation();
    float      fov      = 70.0f;
    if (auto const rendererCamera = editor::graphics::currentRendererCameraState();
        rendererCamera && std::isfinite(rendererCamera->fov) && rendererCamera->fov > 1.0f
        && rendererCamera->fov < 179.0f) {
        fov = rendererCamera->fov;
    }
    ReplayCameraViewpoint viewpoint{position.x, position.y, position.z, rotation.x, rotation.y, 0.0f, fov};
    if (!std::isfinite(viewpoint.x) || !std::isfinite(viewpoint.y) || !std::isfinite(viewpoint.z)
        || !std::isfinite(viewpoint.pitch) || !std::isfinite(viewpoint.yaw)) {
        return std::nullopt;
    }
    return viewpoint;
}

std::optional<ReplayCameraViewpoint> ReplaySession::exportCameraViewpoint() const noexcept {
    return mExportCameraViewpoint;
}

void ReplaySession::updateExportObserver(ReplayCameraViewpoint const& viewpoint) {
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive || !mReplayPlayer || !mReplayWorldJoined
        || !mNetworkHandler || mPendingReplayDimension || !std::isfinite(viewpoint.x) || !std::isfinite(viewpoint.y)
        || !std::isfinite(viewpoint.z) || !std::isfinite(viewpoint.pitch) || !std::isfinite(viewpoint.yaw)) {
        return;
    }

    moveObserverTo(Vec3{viewpoint.x, viewpoint.y, viewpoint.z}, Vec2{viewpoint.pitch, viewpoint.yaw});
}

std::unique_ptr<visuals::ScopedReplayEntityPose>
ReplaySession::createReplayEntityRenderScope(visuals::ReplaySampleTime const& sample) {
    if (!sample.isValid() || !mActive || !mReplayWorldJoined || !mWorldReady || !refreshReplayPlayer()) return {};

    auto const targets = collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys);
    return visuals::createReplayEntityRenderScope(targets, sample);
}

ReplayExportTickState ReplaySession::prepareExportTick(int targetTick) {
    if (!mActive) return ReplayExportTickState::Unavailable;
    if (mReplayFailed) return ReplayExportTickState::Failed;
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) return ReplayExportTickState::Unavailable;

    targetTick               = std::clamp(targetTick, 0, getTotalTicks());
    mIsPaused                = true;
    mPlaybackTickAccumulator = 0.0f;

    if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) {
        if (targetTick != mExportTargetTick) return ReplayExportTickState::Invalid;
    } else {
        if (targetTick < mExportTargetTick || targetTick < mCurrentTick) return ReplayExportTickState::Invalid;
        mExportTargetTick = targetTick;

        if (mRequestedSeekTick.load(std::memory_order_acquire) >= 0 || mSeekTargetTick >= 0) {
            getLogger().error("A normal replay seek was requested while continuous export was active");
            return ReplayExportTickState::Failed;
        }
    }

    if (!mReplayWorldJoined || !mWorldReady || !mNetworkHandler) return ReplayExportTickState::Waiting;

    if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) {
        auto const requestedTick = mRequestedSeekTick.load(std::memory_order_acquire);
        if (requestedTick >= 0) {
            mExportSeekRequested = true;
            if (requestedTick != targetTick) mRequestedSeekTick.store(targetTick, std::memory_order_release);
            return ReplayExportTickState::Waiting;
        }
        if (mSeekTargetTick >= 0 || mPendingReplayDimension || mPendingSnapshotApply || mChunkInjectionPending) {
            return ReplayExportTickState::Waiting;
        }
    } else if (mPendingReplayDimension || mPendingSnapshotApply || mChunkInjectionPending) {
        return ReplayExportTickState::Waiting;
    }

    if (hasPendingReplayReaderBoundary()) return ReplayExportTickState::Waiting;
    if (mCurrentTick == targetTick) return ReplayExportTickState::Ready;
    if (mReaderIndex >= mReaders.size() && mCurrentTick < targetTick) return ReplayExportTickState::Failed;

    if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) {
        mExportSeekRequested = true;
        mRequestedSeekTick.store(targetTick, std::memory_order_release);
    }
    return ReplayExportTickState::Waiting;
}

bool ReplaySession::finishExportTimelineInitialization() {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Initializing || !mActive || mReplayFailed) return false;
    if (mCurrentTick != mExportTargetTick || mSeekTargetTick >= 0
        || mRequestedSeekTick.load(std::memory_order_acquire) >= 0 || mPendingReplayDimension || mPendingSnapshotApply
        || mChunkInjectionPending || hasPendingReplayReaderBoundary()) {
        return false;
    }

    mExportSeekRequested       = false;
    mSnapMovementDuringSeek    = false;
    mExportForceSnapshotOnSeek = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Continuous;
    syncScreenPreviewAfterSeek();
    publishCompatSnapshot();
    return true;
}

void ReplaySession::endExportTimeline() {
    bool const wasActive = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;
    if (!mDeferredSeekEntityMoves.empty()) (void)flushDeferredSeekEntityMoves();
    restoreAfterSeekBulkCatchUp(false);
    mRequestedSeekTick.store(-1, std::memory_order_release);
    mSeekTargetTick            = -1;
    mExportSeekRequested       = false;
    mSnapMovementDuringSeek    = false;
    mExportTargetTick          = -1;
    mExportForceSnapshotOnSeek = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Inactive;
    mExportCameraViewpoint.reset();
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
        mExportShotSubject.reset();
    }
    mResumeAfterFreezeSeek = false;
    mPreviewPlayheadTick   = mCurrentTick;
    if (wasActive) {
        invalidateObserverServerSync();
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        if (mReplayPlayer && mReplayWorldJoined) {
            auto const position = mReplayPlayer->getPosition();
            auto const rotation = mReplayPlayer->getRotation();
            syncObserverServerPosition(position, rotation);
        }
    }
    if (isActive()) publishCompatSnapshot();
}

int ReplaySession::getTotalTicks() const { return std::max(0, mMeta.totalTicks); }

double ReplaySession::getCompatReplayTimeSeconds() const noexcept {
    if (!mActive.load(std::memory_order_acquire)) return 0.0;
    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->source == keyframe::CameraTimelineSource::Export && ctx->time.isValid()) {
        return static_cast<double>(ctx->time.value()) / 20.0;
    }
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) {
        return static_cast<double>(std::max(0, getCurrentTick())) / 20.0;
    }
    if (auto const sample = getCameraRenderSampleTime()) {
        return static_cast<double>(sample->value()) / 20.0;
    }
    return static_cast<double>(std::max(0, getCurrentTick())) / 20.0;
}

int64_t ReplaySession::getRecordedPlayerRuntimeId() const noexcept {
    if (!mActive.load(std::memory_order_acquire) || !mReplayWorldJoined.load(std::memory_order_acquire)
        || !mReplayPlayer || !mRecordedLocalPlayerId) {
        return 0;
    }
    if (auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
        return static_cast<int64_t>(actor->getRuntimeID().rawID);
    }
    return 0;
}

void ReplaySession::setExportCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
    bool changed = false;
    {
        std::lock_guard lock(mCompatShotMutex);
        if (mExportShotMode != mode || mExportShotSubject != subject) {
            mExportShotMode    = mode;
            mExportShotSubject = std::move(subject);
            changed            = true;
        }
    }
    if (changed && isActive()) publishCompatSnapshot();
}

integration::CompatCameraResolveResult ReplaySession::resolveEffectiveCompatCamera() const {
    integration::CompatCameraResolveInput input{};
    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->source == keyframe::CameraTimelineSource::Export) {
        if (ctx->sample) {
            input.exportRenderShot = integration::CompatTrackCameraShot{
                toCompatMode(ctx->sample->mode),
                ctx->sample->subject,
            };
        } else {
            input.exportRenderShot = integration::CompatTrackCameraShot{
                integration::CompatTrackCameraMode::Interpolated,
                std::nullopt,
            };
        }
    }
    input.exporting = (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive)
                   || exporting::isExportActivityActive();
    {
        std::lock_guard lock(mCompatShotMutex);
        input.exportTimelineShot = integration::CompatTrackCameraShot{
            toCompatMode(mExportShotMode),
            mExportShotSubject,
        };
        input.previewCustomThirdPerson        = mPreviewCustomThirdPerson;
        input.previewCustomThirdPersonSubject = mPreviewCustomThirdPersonSubject;
    }
    input.interactiveFollow        = mFollowRecordedPlayer.load(std::memory_order_acquire);
    input.interactiveThirdPerson   = mFollowThirdPerson.load(std::memory_order_acquire);
    input.previewPersonShot        = mPreviewShotMode.load(std::memory_order_acquire) == PreviewShotMode::Person;
    input.previewPersonThirdPerson = mShotThirdPerson.load(std::memory_order_acquire);
    if (input.interactiveFollow || input.previewPersonShot) {
        auto subjectChoice = replaySubjectChoice();
        if (input.interactiveFollow) {
            input.interactiveSubject = subjectChoice;
        }
        if (input.previewPersonShot) {
            input.previewPersonSubject = std::move(subjectChoice);
        }
    }
    return integration::resolveCompatCamera(input);
}

int64_t ReplaySession::resolveFollowedActorRuntimeId(std::optional<std::string> const& subjectChoice) const noexcept {
    if (!subjectChoice || !mActive.load(std::memory_order_acquire) || !mReplayWorldJoined.load(std::memory_order_acquire)
        || !mReplayPlayer) {
        return 0;
    }
    auto const id = resolveReplaySubjectId(*subjectChoice);
    if (!id) return 0;
    if (auto* actor = mReplayPlayer->getLevel().fetchEntity(*id, false)) {
        return static_cast<int64_t>(actor->getRuntimeID().rawID);
    }
    return 0;
}

int64_t ReplaySession::getFollowedActorRuntimeId() const noexcept {
    return resolveFollowedActorRuntimeId(resolveEffectiveCompatCamera().followedSubject);
}

void ReplaySession::publishCompatSnapshot() const {
    bool const active = isActive();
    if (!active) {
        integration::clearCompatSessionSnapshot();
        return;
    }

    auto const camera = resolveEffectiveCompatCamera();
    bool const exporting =
        exporting::isExportActivityActive() || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;

    integration::CompatSessionSnapshot snapshot{};
    snapshot.replayActive             = true;
    snapshot.previewing               = isPreviewing();
    snapshot.paused                   = isPaused() && !exporting;
    snapshot.catchingUp               = isInSeekBulkCatchUp();
    snapshot.firstPersonFollow        = camera.firstPersonFollow;
    snapshot.thirdPersonFollow        = camera.thirdPersonFollow;
    snapshot.firstPersonModHudVisible = camera.firstPersonFollow && visuals::shouldShowFirstPersonModHud();
    snapshot.wholeHudHidden           = visuals::isWholeHudHiddenNow();
    snapshot.currentTick              = static_cast<int32_t>(getCurrentTick());
    snapshot.totalTicks               = static_cast<int32_t>(getTotalTicks());
    snapshot.playbackSpeed            = static_cast<double>(effectivePlaybackSpeed());
    snapshot.replayTimeSeconds        = getCompatReplayTimeSeconds();
    snapshot.recordedPlayerRuntimeId  = static_cast<uint64_t>(getRecordedPlayerRuntimeId());
    snapshot.followedActorRuntimeId   = static_cast<uint64_t>(resolveFollowedActorRuntimeId(camera.followedSubject));
    integration::publishCompatSessionSnapshot(snapshot);
}

float ReplaySession::effectivePlaybackSpeed() const noexcept {
    float const base = mPlaybackSpeed > 0.0f ? mPlaybackSpeed : 1.0f;
    return std::clamp(base * mClipSpeedScale, 0.01f, 32.0f);
}

void ReplaySession::setClipSpeedScale(float scale) noexcept {
    mClipSpeedScale = std::isfinite(scale) ? std::clamp(scale, 0.01f, 32.0f) : 1.0f;
    if (isActive()) publishCompatSnapshot();
}

void ReplaySession::adjustPlaybackSpeed(int direction) {
    if (!mActive || direction == 0) return;

    size_t currentIndex = 0;
    for (size_t index = 1; index < PlaybackSpeeds.size(); ++index) {
        if (std::abs(PlaybackSpeeds[index] - mPlaybackSpeed)
            < std::abs(PlaybackSpeeds[currentIndex] - mPlaybackSpeed)) {
            currentIndex = index;
        }
    }

    auto const nextIndex     = static_cast<size_t>(std::clamp(
        static_cast<int>(currentIndex) + (direction < 0 ? -1 : 1),
        0,
        static_cast<int>(PlaybackSpeeds.size() - 1)
    ));
    mPlaybackSpeed           = PlaybackSpeeds[nextIndex];
    mPlaybackTickAccumulator = 0.0f;
    publishCompatSnapshot();
    getLogger().debug("Replay speed set to {:.2f}x", mPlaybackSpeed);
}

void ReplaySession::setPlaybackSpeed(float speed) {
    if (!mActive || !std::isfinite(speed)) return;

    // Snap to the same ladder the stepping shortcuts walk, so both entry points agree.
    size_t nearest = 0;
    for (size_t index = 1; index < PlaybackSpeeds.size(); ++index) {
        if (std::abs(PlaybackSpeeds[index] - speed) < std::abs(PlaybackSpeeds[nearest] - speed)) nearest = index;
    }
    if (std::abs(PlaybackSpeeds[nearest] - mPlaybackSpeed) < 0.0001f) return;
    mPlaybackSpeed           = PlaybackSpeeds[nearest];
    mPlaybackTickAccumulator = 0.0f;
    publishCompatSnapshot();
    getLogger().debug("Replay speed set to {:.2f}x", mPlaybackSpeed);
}

std::span<float const> ReplaySession::playbackSpeeds() noexcept { return PlaybackSpeeds; }

void ReplaySession::finishSeek() {
    if (!mDeferredSeekEntityMoves.empty() && !flushDeferredSeekEntityMoves()) {
        mReplayFailed = true;
    }
    restoreAfterSeekBulkCatchUp(true);
    // Export seeks never tick the level during catch-up, so they always drop the particles it piled up.
    if (mExportSeekRequested) mSeekParticlesStale = true;
    mSeekTargetTick         = -1;
    mExportSeekRequested    = false;
    mSnapMovementDuringSeek = false;
    mSeekFinishCount.fetch_add(1, std::memory_order_acq_rel);
    settleAfterSeek();
    refreshReplayEntityList();
    // Catch-up ticks bypassed the preview clock, so restart it at the tick the seek landed on.
    markReplayTickAdvanced();
    bool const resumeAfterSeek = std::exchange(mResumeAfterFreezeSeek, false);
    if (resumeAfterSeek && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
        mIsPaused               = false;
        mObserverPreviewInRange = false;
        mPausedPreviewPose.reset();
        invalidateObserverServerSync();
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        if (mReplayPlayer && mReplayWorldJoined) {
            syncObserverServerPosition(mReplayPlayer->getPosition(), mReplayPlayer->getRotation());
        }
    } else if (mIsPaused) {
        mFrozenPreviewPartial.store(0.0f, std::memory_order_release);
    }
    syncScreenPreviewAfterSeek();
    syncFollowedPlayerHud();
    publishCompatSnapshot();
}

bool ReplaySession::isInSeekBulkCatchUp() const noexcept {
    return mSeekTargetTick >= 0 && !mExportSeekRequested && !mIsProcessingSnapshot && !mApplyingChunkSnapshot
        && !mChunkInjectionPending && mCurrentTick < mSeekTargetTick - SeekParticleWindowTicks;
}

bool ReplaySession::applyDeferredSeekEntityMove(ActorUniqueID id, DeferredSeekEntityMove const& move) {
    if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) return true;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor) return true;
    if (move.requirePlayer && !actor->isPlayer()) return true;
    if (move.requireNonPlayer && actor->isPlayer()) return true;
    bool const observerIsFree = !mIsPaused;
    if (observerIsFree && actor == mReplayPlayer) return true;

    bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
    auto const previousPose = replayRenderPose(*actor);
    auto const renderKey    = replayEntityRenderKey(actor->getLevel(), id);
    auto const currentPose  = visuals::EntityRenderPose{
        replayRenderPosition(move.position),
        move.rotation.x,
        move.rotation.y,
        move.headYaw,
        move.bodyYaw,
    };

    if (actor->getVehicle() != nullptr) {
        if (renderKey) {
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
        }
        applyReplayRidingMovement(
            *actor,
            move.position,
            move.rotation,
            move.headYaw,
            move.bodyYaw,
            move.onGround,
            snapMovement,
            mCurrentTick,
            renderKey
        );
        return true;
    }

    std::shared_ptr<Packet> packet;
    if (actor->isPlayer()) {
        packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
        if (packet) {
            auto& movePacket          = static_cast<MovePlayerPacket&>(*packet);
            movePacket.mPlayerID      = actor->getRuntimeID();
            movePacket.mPos           = move.position;
            movePacket.mRot           = move.rotation;
            movePacket.mYHeadRot      = move.headYaw;
            movePacket.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
            movePacket.mTeleportData  = MovePlayerTeleportData{0, -1};
            movePacket.mOnGround      = move.onGround;
        }
    } else {
        packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
        if (packet) {
            auto& moveData      = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
            moveData.mRuntimeId = actor->getRuntimeID();
            moveData.mPos       = move.position;
            if (move.hasRawBytes) {
                moveData.mHeader->mRaw = static_cast<uchar>(move.rawHeader | 2);
                moveData.mRotX         = static_cast<schar>(move.rawRotX);
                moveData.mRotY         = static_cast<schar>(move.rawRotY);
                moveData.mRotYHead     = static_cast<schar>(move.rawHeadRotY);
                moveData.mRotYBody     = static_cast<schar>(move.rawBodyRotY);
            } else {
                auto quantizeRotation = [](float degrees) {
                    return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f));
                };
                moveData.mHeader->mRaw = static_cast<uchar>((move.onGround ? 1 : 0) | 2);
                moveData.mRotX         = quantizeRotation(move.rotation.x);
                moveData.mRotY         = quantizeRotation(move.rotation.y);
                moveData.mRotYHead     = quantizeRotation(move.headYaw);
                moveData.mRotYBody     = quantizeRotation(move.bodyYaw);
            }
        }
    }

    if (!packet || !mNetworkHandler || !packet->mHandler) {
        mReplayFailed = true;
        return false;
    }
    {
        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }

    if (renderKey) {
        mEntityRenderKeys.insert_or_assign(id, *renderKey);
        visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
    }
    pinReplayEntityHeadRotation(*actor, move.headYaw, move.bodyYaw);
    if (snapMovement) {
        cancelNativeMovementInterpolation(*actor, move.position, move.rotation, move.headYaw);
        if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
    } else {
        applyReplayEntityMovement(
            *actor,
            move.position,
            previousPose,
            move.rotation,
            move.headYaw,
            move.onGround,
            mCurrentTick,
            renderKey
        );
    }
    return true;
}

bool ReplaySession::flushDeferredSeekEntityMove(ActorUniqueID id) {
    auto const it = mDeferredSeekEntityMoves.find(id);
    if (it == mDeferredSeekEntityMoves.end()) return true;
    DeferredSeekEntityMove const move = it->second;
    mDeferredSeekEntityMoves.erase(it);
    return applyDeferredSeekEntityMove(id, move);
}

bool ReplaySession::flushDeferredSeekEntityMoves() {
    if (mDeferredSeekEntityMoves.empty()) return true;
    auto pending = std::move(mDeferredSeekEntityMoves);
    mDeferredSeekEntityMoves.clear();
    if (!mReplayPlayer) return true;

    auto&                                                         level = mReplayPlayer->getLevel();
    std::vector<std::pair<ActorUniqueID, DeferredSeekEntityMove>> ridingMoves;
    for (auto const& [id, move] : pending) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor) continue;
        if (actor->getVehicle() != nullptr) {
            ridingMoves.emplace_back(id, move);
            continue;
        }
        if (!applyDeferredSeekEntityMove(id, move)) return false;
    }
    for (auto const& [id, move] : ridingMoves) {
        if (!applyDeferredSeekEntityMove(id, move)) return false;
    }
    return true;
}

void ReplaySession::restoreAfterSeekBulkCatchUp(bool syncRosterAndObserver) {
    if (!std::exchange(mSeekBulkCatchUpDirty, false)) return;
    integration::setCompatReplayClock(mCurrentTick, true);
    enforceReplayWorldTime();
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto const& id : mRecordedPlayerIds) {
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            auto& player = static_cast<Player&>(*actor);
            if (player.getStatusFlag(ActorFlags::Gliding)) {
                updateReplayGlidingTicks(player, true);
            }
        }
    }
    if (syncRosterAndObserver) {
        refreshReplayPlayerRoster();
        refreshReplaySubjectBinding();
        syncSeekObserver();
    }
    updateReplaySubjectPosture(false);
}

bool ReplaySession::tryRedirectSeekInPlace(bool duringChunkInjection) {
    if (mExportSeekRequested || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || mSeekTargetTick < 0
        || mPendingSnapshotApply || mPendingReplayDimension || mReaders.empty() || !mReplayPlayer) {
        return false;
    }

    int pendingRaw = mRequestedSeekTick.load(std::memory_order_acquire);
    if (pendingRaw < 0) return false;

    int const clampedPlayhead = std::clamp(pendingRaw, 0, getTotalTicks());
    int const newTargetTick   = previewWorldTargetTick(clampedPlayhead);
    if (newTargetTick < mCurrentTick) return false;

    size_t selectedReader = mReaders.size() - 1;
    int    chunkStart     = 0;
    size_t chunkIndex     = 0;
    for (auto const& [_, chunkMeta] : mMeta.chunks) {
        int const chunkEnd = chunkStart + std::max(0, chunkMeta.duration);
        if (newTargetTick < chunkEnd || chunkIndex + 1 == mReaders.size()) {
            selectedReader = chunkIndex;
            break;
        }
        chunkStart = chunkEnd;
        ++chunkIndex;
    }
    if (selectedReader >= mSnapshotContexts.size()) return false;

    bool const changesDimension =
        mReplayPlayer->getDimensionId() != DimensionType{mSnapshotContexts[selectedReader].dimensionId};
    if (changesDimension) return false;

    if (selectedReader != mReaderIndex) {
        size_t const firstReader = std::min(selectedReader, mReaderIndex);
        size_t const lastReader  = std::max(selectedReader, mReaderIndex);
        size_t       readerIndex = 0;
        for (auto const& [_, chunkMeta] : mMeta.chunks) {
            if (readerIndex > firstReader && readerIndex <= lastReader && chunkMeta.forcePlaySnapshot) {
                return false;
            }
            ++readerIndex;
        }
    }

    if (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0) {
        auto const* landing    = recordedScreenOpenAt(newTargetTick);
        bool const  sameScreen = mScreenPreview && landing && mScreenPreview->shows(*landing);
        if (!sameScreen) return false;
        mScreenCloseWaitTicks = 0;
        mWaitingForScreenClose.store(false, std::memory_order_release);
    }

    if (!mRequestedSeekTick
             .compare_exchange_strong(pendingRaw, -1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return false;
    }

    mResumeAfterFreezeSeek = false;
    mPreviewPlayheadTick   = clampedPlayhead;
    mSeekTargetTick        = newTargetTick;
    if (mCurrentTick < mSeekTargetTick - SeekParticleWindowTicks) {
        mSeekWindowEntered = false;
        if (mSeekParticlesCleared) {
            mSeekParticlesCleared = false;
            mSeekParticlesStale   = true;
        }
    }
    if (!duringChunkInjection) syncSeekObserver();
    getLogger().debug(
        "Redirected active replay seek in place to tick {} (currentTick={}, duringChunkInjection={})",
        newTargetTick,
        mCurrentTick,
        duringChunkInjection
    );
    return true;
}

// Per-action snapping misses entities that never moved during catch-up, so settle every recorded one here.
void ReplaySession::settleAfterSeek() {
    if (mSeekParticlesStale) clearReplayParticles();
    mSeekParticlesStale   = false;
    mSeekParticlesCleared = false;
    if (!mReplayPlayer || !mReplayWorldJoined) return;

    auto& level = mReplayPlayer->getLevel();
    for (auto const& id : mRecordedEntityIds) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == mReplayPlayer) continue;
        auto const rotation = actor->getRotation();
        cancelNativeMovementInterpolation(*actor, actor->getPosition(), rotation, rotation.y);
        if (auto const renderKey = replayEntityRenderKey(level, id)) {
            auto const pose = replayRenderPose(*actor);
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, pose, pose);
        }
    }
    visuals::commitReplayEntityPoses(mCurrentTick);
    visuals::refreshReplayRidingAttachments(collectEntityRenderTargets(level, mEntityRenderKeys));
}

void ReplaySession::beginSeek(int targetTick) {
    targetTick = std::clamp(targetTick, 0, getTotalTicks());
    if (mReaders.empty()) return;
    if (!refreshReplayPlayer()) throw std::runtime_error("Replay player is unavailable while seeking");

    if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && mSeekTargetTick < 0
        && !mChunkInjectionPending && !mPendingSnapshotApply && !mPendingReplayDimension && !mSeekChunksDeferred
        && !hasPendingReplayReaderBoundary() && targetTick == mCurrentTick) {
        bool const resumeAfterSeek = std::exchange(mResumeAfterFreezeSeek, false);
        mIsPaused                  = !resumeAfterSeek;
        mPlaybackTickAccumulator   = 0.0f;
        if (mIsPaused) mFrozenPreviewPartial.store(0.0f, std::memory_order_release);
        publishCompatSnapshot();
        return;
    }

    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    visuals::setReplaySubject(std::nullopt);

    size_t selectedReader = mReaders.size() - 1;
    int    selectedStart  = 0;
    int    chunkStart     = 0;
    size_t chunkIndex     = 0;
    for (auto const& [_, chunkMeta] : mMeta.chunks) {
        int const chunkEnd = chunkStart + std::max(0, chunkMeta.duration);
        if (targetTick < chunkEnd || chunkIndex + 1 == mReaders.size()) {
            selectedReader = chunkIndex;
            selectedStart  = chunkStart;
            break;
        }
        chunkStart = chunkEnd;
        ++chunkIndex;
    }

    bool const exportSeek    = mExportSeekRequested;
    mIsPaused                = true;
    mPlaybackTickAccumulator = 0.0f;
    mSeekTargetTick          = targetTick;
    mSeekWindowEntered       = false;
    mSeekTickResuming        = false;
    mSnapMovementDuringSeek  = !exportSeek || mExportTimelinePhase == ReplayExportTimelinePhase::Initializing;
    mSeekParticlesCleared    = false;
    mSeekParticlesStale      = false;
    if (selectedReader >= mSnapshotContexts.size()) {
        throw std::runtime_error("Replay seek snapshot context index is out of range");
    }

    auto const currentDimension      = mReplayPlayer->getDimensionId();
    auto const targetDimension       = DimensionType{mSnapshotContexts[selectedReader].dimensionId};
    bool const changesDimension      = currentDimension != targetDimension;
    bool       crossesForcedSnapshot = false;
    if (selectedReader != mReaderIndex) {
        size_t const firstReader = std::min(selectedReader, mReaderIndex);
        size_t const lastReader  = std::max(selectedReader, mReaderIndex);
        size_t       readerIndex = 0;
        for (auto const& [_, chunkMeta] : mMeta.chunks) {
            if (readerIndex > firstReader && readerIndex <= lastReader && chunkMeta.forcePlaySnapshot) {
                crossesForcedSnapshot = true;
                break;
            }
            ++readerIndex;
        }
    }
    bool const followRecordedPlayer = changesDimension || crossesForcedSnapshot;
    bool const forceExportSnapshot  = exportSeek && mExportTimelinePhase == ReplayExportTimelinePhase::Initializing
                                  && (mExportForceSnapshotOnSeek || selectedReader != mReaderIndex);
    if (targetTick >= mCurrentTick && !followRecordedPlayer && !forceExportSnapshot) {
        auto const* landing    = recordedScreenOpenAt(targetTick);
        bool const  sameScreen = mScreenPreview && landing && mScreenPreview->shows(*landing);
        if (!sameScreen) {
            closeScreenPreview("seek");
            if (!mScreenPreview) popReplayScreen();
        }
        if (exportSeek) mSnapMovementDuringSeek = mExportTimelinePhase == ReplayExportTimelinePhase::Initializing;
        getLogger().debug(
            "Fast-forwarding replay from tick {} to tick {} without reloading snapshots",
            mCurrentTick,
            targetTick
        );
        rebindReplaySubject();
        publishCompatSnapshot();
        return;
    }

    if (forceExportSnapshot) {
        getLogger().debug(
            "Rebuilding replay snapshot for export initialization at tick {} (snapshotTick={})",
            targetTick,
            selectedStart
        );
    }

    // A reloaded world keeps the particles of the place it left, so they are dropped even when the landing ticks
    // nothing. The same interval does not close: the screen stays until the landing tick leaves it.
    auto const* landing    = recordedScreenOpenAt(targetTick);
    bool const  sameScreen = mScreenPreview && landing && mScreenPreview->shows(*landing);
    if (changesDimension || forceExportSnapshot || !sameScreen) {
        closeScreenPreview("seek");
        if (!mScreenPreview) popReplayScreen();
    }
    mSeekParticlesStale = true;
    mReaderIndex        = selectedReader;
    mCurrentTick        = selectedStart;
    integration::setCompatReplayClock(mCurrentTick, true);
    applySnapshot(*mReaders[mReaderIndex], followRecordedPlayer);
    publishCompatSnapshot();
    getLogger()
        .debug("Seeking replay to tick {} from snapshot {} at tick {}", targetTick, selectedReader, selectedStart);
}

void ReplaySession::tick() {
    if (!mActive) return;
    ++mSessionTickSerial;
    try {
        CompatSnapshotGuard compatScope{*this};
        if (!mReplayWorldJoined || !mNetworkHandler || !refreshReplayPlayer()) return;
        // The level stays live on every early return; only a settled pause or slow-motion gap freezes it.
        struct LevelFreezeScope {
            ReplaySession& session;
            bool           freeze{};
            ~LevelFreezeScope() { session.syncLevelSimPause(freeze); }
        } levelFreeze{*this};
        // First-person keeps the observer camera offset stable.
        forceFirstPersonCamera();
        enforceReplayWorldTime();
        primePausedWeatherRenderer();
        updateScreenPreview();
        syncFollowedPlayerHud();

        if (mPendingSnapshotApply) {
            if (mPendingReplayDimension) return;
            if ((mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)
                && !ensureReplayScreenClosedForMutation("snapshot")) {
                return;
            }
            auto pending = *mPendingSnapshotApply;
            mPendingSnapshotApply.reset();
            if (pending.readerIndex >= mReaders.size()) {
                throw std::runtime_error("Pending replay snapshot index is out of range");
            }
            if (pending.dimensionGeneration != 0 && pending.dimensionGeneration != mCompletedDimensionGeneration) {
                throw std::runtime_error("Pending replay snapshot does not match the completed dimension transition");
            }
            applySnapshot(*mReaders[pending.readerIndex], pending.followRecordedPlayer, pending.serverPlayerRelocated);
            return;
        }

        if (mPendingReplayDimension) return;

        if (!mWorldReady) {
            onWorldReady();
            return;
        }
        // An interactive seek holds the frame frozen until it lands, so its chunks drain under the seek's frame budget
        // instead of the per-tick playback budget. Both injections below share one deadline.
        std::optional<std::chrono::steady_clock::time_point> seekFrameDeadline;
        auto const injectionDeadline = [&]() -> std::optional<std::chrono::steady_clock::time_point> {
            if (mExportSeekRequested || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive
                || mSeekTargetTick < 0) {
                return std::nullopt;
            }
            if (!seekFrameDeadline) seekFrameDeadline = std::chrono::steady_clock::now() + SeekFrameBudget;
            return seekFrameDeadline;
        };
        if (mChunkInjectionPending) {
            if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive
                && mSeekTargetTick >= 0 && mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
                (void)tryRedirectSeekInPlace(true);
            }
            bool const snapshotEntitiesFinishing =
                mApplyingChunkSnapshot || mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList;
            if (!tryFinishChunkInjection(injectionDeadline())) {
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                // A timeline batch keeps loading under the per-tick budget while playback goes on.
                if (chunkInjectionHoldsReplay()) return;
            } else {
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                // Yielding the tick that dispatches snapshot entities lets the client rebuild players/actors before
                // catch-up.
                if (snapshotEntitiesFinishing) return;
            }
        }

        if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && mSeekTargetTick >= 0
            && mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
            (void)tryRedirectSeekInPlace(false);
        }

        auto const pendingRequestedSeek = mRequestedSeekTick.load(std::memory_order_acquire);
        if (hasPendingReplayReaderBoundary() && pendingRequestedSeek < 0) {
            if (nextReaderForcesSnapshot()
                && (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)
                && !ensureReplayScreenClosedForMutation("snapshot")) {
                return;
            }
            bool const stopAtEnd = mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && mSeekTargetTick < 0;
            (void)advanceReplayReader(stopAtEnd);
            if (chunkInjectionHoldsReplay() || mPendingSnapshotApply || mPendingReplayDimension) return;
        }

        if (pendingRequestedSeek >= 0
            && (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)) {
            bool keepOpenForSameScreenFastForward = false;
            if (!mReaders.empty()) {
                int const clampedSeek    = mExportSeekRequested ? std::clamp(pendingRequestedSeek, 0, getTotalTicks())
                                                                : previewWorldTargetTick(pendingRequestedSeek);
                size_t    selectedReader = mReaders.size() - 1;
                int       chunkStart     = 0;
                size_t    chunkIndex     = 0;
                for (auto const& [_, chunkMeta] : mMeta.chunks) {
                    int const chunkEnd = chunkStart + std::max(0, chunkMeta.duration);
                    if (clampedSeek < chunkEnd || chunkIndex + 1 == mReaders.size()) {
                        selectedReader = chunkIndex;
                        break;
                    }
                    chunkStart = chunkEnd;
                    ++chunkIndex;
                }
                if (selectedReader < mSnapshotContexts.size()) {
                    bool const changesDimension =
                        mReplayPlayer->getDimensionId() != DimensionType{mSnapshotContexts[selectedReader].dimensionId};
                    bool crossesForcedSnapshot = false;
                    if (selectedReader != mReaderIndex) {
                        size_t const firstReader = std::min(selectedReader, mReaderIndex);
                        size_t const lastReader  = std::max(selectedReader, mReaderIndex);
                        size_t       readerIndex = 0;
                        for (auto const& [_, chunkMeta] : mMeta.chunks) {
                            if (readerIndex > firstReader && readerIndex <= lastReader && chunkMeta.forcePlaySnapshot) {
                                crossesForcedSnapshot = true;
                                break;
                            }
                            ++readerIndex;
                        }
                    }
                    bool const followRecordedPlayer = changesDimension || crossesForcedSnapshot;
                    bool const forceExportSnapshot  = mExportSeekRequested
                                                  && mExportTimelinePhase == ReplayExportTimelinePhase::Initializing
                                                  && (mExportForceSnapshotOnSeek || selectedReader != mReaderIndex);
                    bool const fastForward =
                        clampedSeek >= mCurrentTick && !followRecordedPlayer && !forceExportSnapshot;
                    auto const* landing              = recordedScreenOpenAt(clampedSeek);
                    bool const  sameScreen           = mScreenPreview && landing && mScreenPreview->shows(*landing);
                    keepOpenForSameScreenFastForward = fastForward && sameScreen;
                }
            }
            if (!keepOpenForSameScreenFastForward) {
                if (!ensureReplayScreenClosedForMutation("seek")) return;
            } else {
                mScreenCloseWaitTicks = 0;
                mWaitingForScreenClose.store(false, std::memory_order_release);
            }
        }

        // A seek may reload a snapshot, which needs the streaming batch to land first; the gate above waits for it.
        int const requestedSeek =
            mChunkInjectionPending ? -1 : mRequestedSeekTick.exchange(-1, std::memory_order_acq_rel);
        if (requestedSeek >= 0) {
            mResumeAfterFreezeSeek = false;
            if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
                mPreviewPlayheadTick = std::clamp(requestedSeek, 0, getTotalTicks());
                beginSeek(previewWorldTargetTick(mPreviewPlayheadTick));
            } else {
                beginSeek(requestedSeek);
            }
            if (mPendingSnapshotApply || mPendingReplayDimension) return;
        }
        if (mPendingSnapshotApply || mPendingReplayDimension) return;
        // A seek cleared from outside, such as by an export, leaves nothing to land the held chunks.
        if (mSeekChunksDeferred && mSeekTargetTick < 0) {
            flushSeekChunks();
            if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
        }
        // Start snapshot chunk injection on the same tick; if snapshot entities finish here, yield 1 tick so the
        // client can rebuild newly spawned players/actors before catch-up resumes. A streaming batch already had its
        // budget for this tick above.
        if (chunkInjectionHoldsReplay()) {
            bool const snapshotEntitiesFinishing =
                mApplyingChunkSnapshot || mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList;
            if (!tryFinishChunkInjection(injectionDeadline())) {
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                return;
            }
            if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
            if (snapshotEntitiesFinishing) return;
        }

        refreshReplayPlayerRoster();
        refreshReplaySubjectBinding();
        refreshReplayEntityList();

        if (mSeekTargetTick >= 0) {
            if (!mChunkInjectionPending) syncSeekObserver();
            auto const catchUpStart     = std::chrono::steady_clock::now();
            auto const budget           = mExportSeekRequested ? SeekCatchUpBudget : SeekFrameBudget;
            auto const deadline         = catchUpStart + budget;
            bool       advancedThisCall = false;
            while (mCurrentTick < mSeekTargetTick) {
                if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive
                    && mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
                    if (!tryRedirectSeekInPlace(false) || mCurrentTick >= mSeekTargetTick) break;
                }
                // Draining here instead of returning keeps the rest of this client tick usable for replay.
                if (mChunkInjectionPending) {
                    auto const injectDeadline =
                        mExportSeekRequested
                            ? deadline
                            : std::min(deadline, std::chrono::steady_clock::now() + OuterChunkInjectionBudget * 4);
                    if (!tryFinishChunkInjection(injectDeadline)) {
                        if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                        break;
                    }
                    if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                }
                if (mPendingSnapshotApply || mPendingReplayDimension) break;
                // The terrain loaded so far is the landing's base, so it lands once as the window opens. Chunks sent
                // inside the window stay held for the final flush instead of each stopping catch-up for a frame.
                if (!mSeekWindowEntered && mCurrentTick >= mSeekTargetTick - SeekParticleWindowTicks) {
                    // The flush and the plan after it each take about a frame's budget, so a frame already half spent
                    // leaves them to the next one.
                    auto const halfSpent = [&] {
                        return std::chrono::steady_clock::now() - catchUpStart >= budget / 2;
                    };
                    if (mSeekChunksDeferred && advancedThisCall && !mExportSeekRequested && halfSpent()) break;
                    mSeekWindowEntered = true;
                    if (mSeekChunksDeferred) {
                        flushSeekChunks();
                        if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                        if (!mExportSeekRequested && halfSpent()) break;
                        continue;
                    }
                }
                bool const bulkCatchUp = isInSeekBulkCatchUp();
                if (!bulkCatchUp) {
                    if (!mDeferredSeekEntityMoves.empty() && !flushDeferredSeekEntityMoves()) {
                        throw std::runtime_error("Unable to apply deferred replay entity movements");
                    }
                    restoreAfterSeekBulkCatchUp(false);
                    refreshReplayPlayerRoster();
                    refreshReplaySubjectBinding();
                    syncSeekObserver();
                }
                // A tick resumed after its entity's chunks landed already ticked the level the first time through.
                bool const resumingTick = std::exchange(mSeekTickResuming, false);
                // Export seeks keep the clear at the landing frame so their first frames stay unchanged.
                bool const inParticleWindow =
                    !mExportSeekRequested && mCurrentTick >= mSeekTargetTick - SeekParticleWindowTicks;
                if (inParticleWindow) {
                    if (!mSeekParticlesCleared) {
                        mSeekParticlesCleared = true;
                        // Ticks skipped before the window left their particle events piled up at age zero.
                        if (mSeekParticlesStale) {
                            clearReplayParticles();
                            mSeekParticlesStale = false;
                        }
                        // A paused level would tick its particles as frozen.
                        syncLevelSimPause(false);
                    }
                    // Like normal playback the level ticks before each replay tick, so the landing is not aged past it.
                    if (!resumingTick) {
                        if (runtime::runNativeLevelTick()) ageReplayParticles();
                        else mSeekParticlesStale = true;
                    }
                } else {
                    mSeekParticlesStale = true;
                }
                if (!advanceReplayTick(false)) {
                    getLogger().warn("Replay ended at tick {} while seeking to tick {}", mCurrentTick, mSeekTargetTick);
                    flushSeekChunks();
                    if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                    if (mChunkInjectionPending) {
                        mSeekTargetTick = mCurrentTick;
                        return;
                    }
                    finishSeek();
                    return;
                }
                if (hasPendingReplayReaderBoundary()) break;
                advancedThisCall = true;
                if (std::chrono::steady_clock::now() >= deadline) break;
            }

            if (mCurrentTick >= mSeekTargetTick) {
                flushSeekChunks();
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                if (mChunkInjectionPending) return;
                getLogger().debug("Replay seek completed at tick {}", mCurrentTick);
                finishSeek();
                // The next level tick runs before the next replay tick, so a paused landing is frozen from here.
                levelFreeze.freeze = mIsPaused && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive;
            }
            return;
        }

        if (mExportTimelinePhase == ReplayExportTimelinePhase::Continuous) {
            if (mCurrentTick > mExportTargetTick) {
                throw std::runtime_error("Continuous export replay tick moved past its frame target");
            }
            if (mCurrentTick < mExportTargetTick) {
                if (!advanceReplayTick(false)) {
                    throw std::runtime_error("Replay ended before the continuous export frame target");
                }
                refreshReplayEntityList();
            }
            return;
        }

        bool const exportActive = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;
        if (!exportActive) {
            int const desiredWorldTick = previewWorldTargetTick(mPreviewPlayheadTick);
            if (mCurrentTick != desiredWorldTick && !mChunkInjectionPending && !mPendingSnapshotApply
                && !mPendingReplayDimension && !hasPendingReplayReaderBoundary()) {
                mResumeAfterFreezeSeek = !mIsPaused;
                beginSeek(desiredWorldTick);
                return;
            }
        }
        if (mIsPaused) {
            // Like every other wait for chunks, a streaming batch keeps the level live until it lands.
            levelFreeze.freeze = !exportActive && !mChunkInjectionPending;
            holdItemUseBetweenTicks();
            return;
        }
        float const speed          = effectivePlaybackSpeed();
        mPlaybackTickAccumulator  += speed;
        int const ticksToAdvance  = static_cast<int>(mPlaybackTickAccumulator);
        mPlaybackTickAccumulator -= static_cast<float>(ticksToAdvance);
        auto const freezeTrack      = previewFreezeTrackCopy();
        bool const hasFreeze        = !exportActive && keyframe::hasActiveFreezeTrack(freezeTrack);
        if (!hasFreeze) {
            if (ticksToAdvance == 0) holdItemUseBetweenTicks();
            for (int tick = 0; tick < ticksToAdvance && !chunkInjectionHoldsReplay() && !mPendingSnapshotApply
                               && !mPendingReplayDimension && !hasPendingReplayReaderBoundary();
                 ++tick) {
                int const before = mCurrentTick;
                syncPreviewObserverForTick(before + 1);
                if (!advanceReplayTick(true)) break;
                if (mCurrentTick != before) {
                    mPreviewPlayheadTick = mCurrentTick;
                    markReplayTickAdvanced();
                }
            }
            // The next client tick runs before its replay tick, so freeze it only when that replay tick will not
            // advance.
            bool const settled = !mChunkInjectionPending && !mPendingSnapshotApply && !mPendingReplayDimension;
            levelFreeze.freeze = settled && !exportActive && mPlaybackTickAccumulator + speed < 1.0f;
        } else {
            bool      worldAdvanced = false;
            int const totalTicks    = getTotalTicks();
            for (int tick = 0; tick < ticksToAdvance && !chunkInjectionHoldsReplay() && !mPendingSnapshotApply
                               && !mPendingReplayDimension && !hasPendingReplayReaderBoundary();
                 ++tick) {
                if (mPreviewPlayheadTick >= totalTicks
                    && previewWorldTargetTick(mPreviewPlayheadTick) == mCurrentTick) {
                    mIsPaused                = true;
                    mPlaybackTickAccumulator = 0.0f;
                    mFrozenPreviewPartial.store(0.0f, std::memory_order_release);
                    getLogger().debug("Replay finished and paused at tick {}", mPreviewPlayheadTick);
                    break;
                }
                int const nextPlayhead  = mPreviewPlayheadTick + 1;
                int const nextWorldTick = previewWorldTargetTick(nextPlayhead);
                syncPreviewObserverForTick(nextPlayhead);
                if (nextWorldTick == mCurrentTick) {
                    mPreviewPlayheadTick = nextPlayhead;
                    markReplayTickAdvanced();
                    continue;
                }
                if (nextWorldTick == mCurrentTick + 1) {
                    int const before = mCurrentTick;
                    if (!advanceReplayTick(true)) break;
                    if (mCurrentTick != before) {
                        mPreviewPlayheadTick = nextPlayhead;
                        markReplayTickAdvanced();
                        worldAdvanced = true;
                    }
                    continue;
                }
                // The jump may reload a snapshot, so it waits for the streaming batch to land.
                if (mChunkInjectionPending) break;
                mPreviewPlayheadTick   = nextPlayhead;
                mResumeAfterFreezeSeek = true;
                beginSeek(nextWorldTick);
                if (mPendingSnapshotApply || mPendingReplayDimension) return;
                break;
            }
            if (!worldAdvanced) holdItemUseBetweenTicks();
            auto const freezeNow =
                keyframe::evaluateFreezeAt(freezeTrack, static_cast<long double>(mPreviewPlayheadTick));
            bool const settled = !mChunkInjectionPending && !mPendingSnapshotApply && !mPendingReplayDimension;
            levelFreeze.freeze =
                settled && (freezeNow.worldFrozen || (!worldAdvanced && mPlaybackTickAccumulator + speed < 1.0f));
        }
    } catch (std::exception const& e) {
        getLogger().error("Replay session failed: {}", e.what());
        stop();
    }
}

void ReplaySession::updateControlPlane() {
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    if (mStopRequested.exchange(false, std::memory_order_acq_rel)) {
        if (mActive) stop();
        return;
    }
    processPendingBlockPick();
    if (!mActive || !mReplayWorldJoined || !mPendingReplayDimension) return;

    try {
        CompatSnapshotGuard compatScope{*this};
        auto request = mDimensionTransitionRequest;
        if (!request) throw std::runtime_error("Replay dimension transition lost its server request");

        if (mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
            auto expected = DimensionTransitionStatus::Pending;
            if (request->status.compare_exchange_strong(
                    expected,
                    DimensionTransitionStatus::Cancelled,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire
                )) {
                mPendingSnapshotApply.reset();
                mPendingReplayDimension.reset();
                mDimensionTransitionPending.store(false, std::memory_order_release);
                mDimensionTransitionRequest.reset();
                mDimensionTransitionStartedAt      = {};
                mDimensionTransitionSettledUpdates = 0;
                mSeekTargetTick                    = -1;
                mExportSeekRequested               = false;
                mSnapMovementDuringSeek            = false;
                mDeferredSeekEntityMoves.clear();
                mSeekBulkCatchUpDirty = false;
                if (!mChunkInjectionPending) resetDimensionScopedReplayState();
                (void)refreshReplayPlayer();
                return;
            }
        }

        processPendingDimensionTransition();
    } catch (std::exception const& e) {
        getLogger().error("Replay control plane failed: {}", e.what());
        mReplayFailed = true;
        stop();
    } catch (...) {
        getLogger().error("Replay control plane failed");
        mReplayFailed = true;
        stop();
    }
}

bool ReplaySession::init(std::filesystem::path filePath) {
    auto path       = filePath.string();
    int  errorCode  = 0;
    auto rawArchive = zip_open(path.c_str(), ZIP_RDONLY, &errorCode);
    if (!rawArchive) {
        getLogger().error("Unable to open replay archive: {}", filePath);
        return false;
    }
    std::unique_ptr<zip_t, decltype(&zip_close)> archive(rawArchive, &zip_close);

    auto metadata = readArchiveEntry(archive.get(), "metadata.json");
    if (!metadata) {
        getLogger().error("Replay archive does not contain metadata.json");
        return false;
    }

    mMeta = PlaybackMeta::fromJson(*metadata);
    if (mMeta.chunks.empty()) {
        getLogger().error("Replay archive does not contain replay chunks");
        return false;
    }
    mReaders.clear();
    mSnapshotContexts.clear();
    mDimensionTransitionTicks.clear();
    mChunkPackets.clear();
    mChunkPacketMetaCache.clear();
    mMemorySoundCache.clear();
    mMemorySoundSlot = 0;
    mInlineLevelChunkPacketIndices.clear();
    mInlineSubChunkPacketIndices.clear();

    int64_t chunkStartTick = 0;
    for (auto const& [chunkName, chunkMeta] : mMeta.chunks) {
        auto chunk = readArchiveEntry(archive.get(), chunkName);
        if (!chunk) {
            getLogger().error("Replay archive does not contain {}", chunkName);
            return false;
        }
        auto reader           = std::make_unique<ReplayReader>(*chunk);
        auto context          = reader->readSnapshotContext();
        auto recordTransition = [&](int64_t transitionTick) {
            if (transitionTick >= 0 && transitionTick <= std::max(0, mMeta.totalTicks)
                && transitionTick <= std::numeric_limits<int>::max()) {
                mDimensionTransitionTicks.emplace_back(static_cast<int>(transitionTick));
            }
        };
        // A dimension change rotates the chunk instead of leaving a packet, so the contexts are the authority.
        if (!mSnapshotContexts.empty() && mSnapshotContexts.back().dimensionId != context.dimensionId) {
            recordTransition(chunkStartTick - 1);
        }
        for (int offset : reader->readDimensionTransitionTickOffsets()) {
            recordTransition(chunkStartTick + static_cast<int64_t>(offset));
        }
        mReaders.emplace_back(std::move(reader));
        mSnapshotContexts.emplace_back(context);
        chunkStartTick += std::max(0, chunkMeta.duration);
    }
    std::sort(mDimensionTransitionTicks.begin(), mDimensionTransitionTicks.end());
    mDimensionTransitionTicks.erase(
        std::unique(mDimensionTransitionTicks.begin(), mDimensionTransitionTicks.end()),
        mDimensionTransitionTicks.end()
    );
    for (int cacheIndex = 0;; ++cacheIndex) {
        auto entryName = "level_chunk_caches/" + std::to_string(cacheIndex) + ".bin";
        if (zip_name_locate(archive.get(), entryName.c_str(), 0) < 0) break;

        auto cache = readArchiveEntry(archive.get(), entryName);
        if (!cache || !appendChunkCache(*cache, mChunkPackets)) {
            getLogger().error("Unable to read replay chunk cache {}", entryName);
            return false;
        }
    }

    mReplayFilePath          = std::move(filePath);
    mClientThreadId.store(std::thread::id{}, std::memory_order_release);
    clearBlockPickState();
    mCurrentTick             = 0;
    mPreviewPlayheadTick       = 0;
    mResumeAfterFreezeSeek     = false;
    mReaderIndex             = 0;
    mSeekTargetTick          = -1;
    mExportSeekRequested     = false;
    mSnapMovementDuringSeek  = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Inactive;
    mExportTargetTick          = -1;
    mExportForceSnapshotOnSeek = false;
    mPlaybackSpeed             = 1.0f;
    mClipSpeedScale            = 1.0f;
    mPlaybackTickAccumulator   = 0.0f;
    mReplayTime.reset();
    mPendingReplayDimension.reset();
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mPendingSnapshotApply.reset();
    mDimensionTransitionRequest.reset();
    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionGeneration     = 0;
    mCompletedDimensionGeneration      = 0;
    mDimensionTransitionStartedAt      = {};
    mRequestedSeekTick.store(-1, std::memory_order_relaxed);
    mReplayWorldJoined.store(false, std::memory_order_release);
    mAllowedServerSubTicks.store(0, std::memory_order_release);
    mWorldReady                  = false;
    mReplayFailed                = false;
    mSkippedCustomPacketWarnings = 0;
    mIsPaused                    = true;
    mStopRequested.store(false, std::memory_order_relaxed);
    mInjectingPacket.store(nullptr, std::memory_order_release);
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mReplayDimension.store(nullptr, std::memory_order_release);
    mInitialSnapshotApplied = false;
    mChunkInjectionPending  = false;
    mDimensionEntryChunks   = false;
    clearSeekChunkDeferral();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty    = false;
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;
    restoreObserverSkin();
    mReplayPlayer = nullptr;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mAppliedSnapshotColumns.clear();
    mPendingSnapshotColumns.clear();
    mDirtySnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mAppliedConfigurationPackets.clear();
    mAppliedSnapshotConfigReaderIndex.reset();
    mSnapshotConfigDirty              = true;
    mSkipCurrentSnapshotConfigPackets = false;
    mFlushingSnapshotGamePackets      = false;
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mRecordedLocalPlayerId.reset();
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    clearReplayPlayers(true);
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mReplayObjectiveNames.clear();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mApplyingChunkSnapshot      = false;
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionStartedAt    = {};
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
    clearNetworkContext();
    return true;
}

bool ReplaySession::prepareReplayResourcePacks(std::vector<PlaybackSerializedGamePacket> const& packets) {
    mReplayResourcePacksInfo.store(nullptr, std::memory_order_release);
    mReplayResourcePackStack.store(nullptr, std::memory_order_release);
    mReplayCachedResourcePacksLoaded       = false;
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;

    auto client = ll::service::getClientInstance();
    if (!client) return false;

    auto findPacket = [&packets](MinecraftPacketIds packetId) -> PlaybackSerializedGamePacket const* {
        for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
            if (it->mPacketId == static_cast<int32_t>(packetId)) return &*it;
        }
        return nullptr;
    };
    auto decodePacket = [](PlaybackSerializedGamePacket const& serialized) {
        auto packet = MinecraftPackets::createPacket(static_cast<MinecraftPacketIds>(serialized.mPacketId));
        if (!packet) throw std::runtime_error("Unable to create a recorded resource-pack packet");

        ReadOnlyBinaryStream stream(serialized.mPayload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error(
                std::format("Unable to decode recorded resource-pack packet {}", serialized.mPacketId)
            );
        }
        return packet;
    };

    auto const* serializedInfo  = findPacket(MinecraftPacketIds::ResourcePacksInfo);
    auto const* serializedStack = findPacket(MinecraftPacketIds::ResourcePackStack);

    std::shared_ptr<ResourcePacksInfoPacket> info;
    if (serializedInfo) {
        info = std::static_pointer_cast<ResourcePacksInfoPacket>(decodePacket(*serializedInfo));
        if (!info->mResourcePacks->empty()) mReplayHasServerResourcePacks = true;
    }

    std::shared_ptr<ResourcePackStackPacket> stack;
    if (serializedStack) {
        stack = std::static_pointer_cast<ResourcePackStackPacket>(decodePacket(*serializedStack));
        if (!stack->mTexturePackIdsAndVersions->empty()) mReplayHasServerResourcePacks = true;
    }

    bool const disabled                    = Playback::getInstance().getConfig().replay.disableServerResourcePacks;
    mLoadedWithServerResourcePacksDisabled = disabled;
    if (disabled) {
        getLogger().debug(
            "Skipping recorded server resource packs (disabled by config, replayHasPacks={})",
            mReplayHasServerResourcePacks
        );
        return true;
    }

    auto& repository = client->getResourcePackRepository();
    if (info) {
        auto keys                        = info->toPacksInfoData().collectKeys();
        mReplayCachedResourcePacksLoaded = true;
        repository.addCachedResourcePacks(&keys);
        // Packs embedded in the replay take over from the local download cache; old replays keep using the cache.
        try {
            mMountedReplayPacks = io::packs::mountReplayPacks(repository, *info, mReplayFilePath);
        } catch (std::exception const& exception) {
            getLogger().warn("Unable to mount embedded resource packs, using the local cache: {}", exception.what());
        }
    }

    if (!stack || !info) return true;
    mReplayResourcePacksInfo.store(std::move(info), std::memory_order_release);
    mReplayResourcePackStack.store(std::move(stack), std::memory_order_release);
    return true;
}

void ReplaySession::prepareRecordedBlockRegistry(std::vector<PlaybackSerializedGamePacket> const& packets) {
    mReplayStartGame.reset();
    mRecordedBlockRegistryApplied = false;

    PlaybackSerializedGamePacket const* serialized = nullptr;
    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (it->mPacketId == static_cast<int32_t>(MinecraftPacketIds::StartGame)) {
            serialized = &*it;
            break;
        }
    }
    if (!serialized) {
        getLogger().debug("Replay contains no recorded StartGame packet; custom blocks stay unregistered");
        return;
    }

    try {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::StartGame);
        if (!packet) throw std::runtime_error("Unable to create a recorded StartGame packet");

        ReadOnlyBinaryStream stream(serialized->mPayload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error("Unable to decode the recorded StartGame packet");
        }

        auto startGame = std::static_pointer_cast<StartGamePacket>(packet);
        getLogger().debug("Replay carries {} recorded block properties", startGame->mBlockProperties->size());
        mReplayStartGame = std::move(startGame);
    } catch (std::exception const& exception) {
        getLogger().error("Unable to prepare the recorded block registry: {}", exception.what());
    } catch (...) {
        getLogger().error("Unable to prepare the recorded block registry");
    }
}

void ReplaySession::prepareRecordedItemRegistry(std::vector<PlaybackSerializedGamePacket> const& packets) {
    std::lock_guard lock(mReplayItemRegistryMutex);
    mReplayItemRegistryPayload.clear();
    mRecordedItemRegistryApplied.store(false, std::memory_order_release);

    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (it->mPacketId != static_cast<int32_t>(MinecraftPacketIds::ItemRegistryPacket)) continue;
        mReplayItemRegistryPayload = it->mPayload;
        return;
    }
    getLogger().warn("Replay has no item registry; custom items in this recording stay unresolved");
}

void ReplaySession::extractRecordedCustomDimensions(
    std::vector<PlaybackSerializedGamePacket> const& packets,
    ReplayDimensionProfile&                          profile,
    std::vector<RecordedDimensionDataPayload>&       outPayloads
) {
    for (auto const& packet : packets) {
        if (packet.mPacketId != static_cast<int32_t>(MinecraftPacketIds::DimensionDataPacket)) continue;

        auto pkt = MinecraftPackets::createPacket(MinecraftPacketIds::DimensionDataPacket);
        if (!pkt) {
            getLogger().warn("Unable to create DimensionDataPacket while inspecting recorded dimensions");
            continue;
        }
        ReadOnlyBinaryStream stream(packet.mPayload, false);
        if (!pkt->read(stream) || !stream.ensureReadCompleted()) {
            getLogger().warn("Unable to decode recorded DimensionDataPacket");
            continue;
        }

        if (std::ranges::none_of(outPayloads, [&](auto const& entry) { return entry.payload == packet.mPayload; })) {
            outPayloads.push_back(RecordedDimensionDataPayload{packet.mPayload, false});
        }

        auto const& dimensionPacket = static_cast<DimensionDataPacket const&>(*pkt);
        for (auto const& [name, def] : dimensionPacket.mDimensionDefinitionGroup->mDimensionDefinitions.get()) {
            int32_t const dimId = def.mDimensionType->mValue;
            if (dimId < kFirstCustomDimensionId || dimId >= std::numeric_limits<uint16_t>::max() || name.empty()) {
                continue;
            }

            auto const packetRange = extractDimensionDefinitionHeightRange(def);
            int32_t    resolvedMinHeight{};
            int32_t    resolvedMaxHeight{};
            if (auto const rangeIt = profile.heightRanges.find(dimId); rangeIt != profile.heightRanges.end()) {
                resolvedMinHeight = rangeIt->second.minimum;
                resolvedMaxHeight = rangeIt->second.maximum;
            } else if (packetRange) {
                resolvedMinHeight = packetRange->first;
                resolvedMaxHeight = packetRange->second;
                profile.heightRanges.emplace(dimId, RecordedDimensionHeightRange{resolvedMinHeight, resolvedMaxHeight});
            } else {
                getLogger()
                    .warn("Skipping recorded custom dimension '{}' (id={}) with invalid height range", name, dimId);
                continue;
            }

            auto& recorded       = profile.customDimensions[dimId];
            recorded.dimensionId = dimId;
            recorded.name        = name;
            recorded.minHeight   = resolvedMinHeight;
            recorded.maxHeight   = resolvedMaxHeight;
            copyDimensionDefinition(recorded.definition, def);
            applyDimensionDefinitionFields(
                recorded.definition,
                recorded.minHeight,
                recorded.maxHeight,
                DimensionType{dimId}
            );
            profile.names.insert_or_assign(dimId, name);
        }
    }
}

void ReplaySession::applyRecordedDimensionDataToClient() {
    if (!mNetworkHandler) return;

    constexpr auto packetId      = MinecraftPacketIds::DimensionDataPacket;
    constexpr auto packetIdValue = static_cast<int32_t>(packetId);
    for (auto& entry : mReplayDimensionDataPayloads) {
        if (entry.applied) continue;
        if (applyGamePacket(packetId, entry.payload)) {
            entry.applied = true;
            mAppliedConfigurationPackets.insert_or_assign(packetIdValue, entry.payload);
        } else {
            getLogger().warn("Unable to pre-apply recorded DimensionDataPacket to replay client");
        }
    }

    if (!mReplayPlayer) return;
    auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (!profile) return;

    auto& clientLevel = mReplayPlayer->getLevel();
    for (auto const& [dimId, custom] : profile->customDimensions) {
        registerCustomDimension(clientLevel, custom, "client");
    }
}

void ReplaySession::registerCustomDimension(
    Level&                                                 level,
    ReplayDimensionProfile::RecordedCustomDimension const& custom,
    std::string_view                                       side
) {
    if (custom.dimensionId < kFirstCustomDimensionId || custom.dimensionId >= std::numeric_limits<uint16_t>::max()
        || custom.name.empty()) {
        return;
    }

    auto&      dimMgr      = level.getDimensionManager();
    auto const targetType  = DimensionType{custom.dimensionId};
    auto const dimIdType   = DimensionIdType{static_cast<uint16_t>(custom.dimensionId)};
    auto*      nameIdStore = resolveDimensionNameIdStore(dimMgr.mDimensionNameIdStore.get().get());

    if (nameIdStore) {
        bool nameMatched = false;
        bool idMatched   = false;
        if (auto const nameIt = nameIdStore->mNameIdMap.mRight.find(custom.name);
            nameIt != nameIdStore->mNameIdMap.mRight.end()) {
            if (nameIt->second.mValue != dimIdType.mValue) {
                getLogger().warn(
                    "Skipping custom dimension '{}' (id={}) on replay {}: name already mapped to id={}",
                    custom.name,
                    custom.dimensionId,
                    side,
                    nameIt->second.mValue
                );
                return;
            }
            nameMatched = true;
        }
        if (auto const idIt = nameIdStore->mNameIdMap.mLeft.find(dimIdType);
            idIt != nameIdStore->mNameIdMap.mLeft.end()) {
            if (idIt->second != custom.name) {
                getLogger().warn(
                    "Skipping custom dimension '{}' (id={}) on replay {}: id already mapped to '{}'",
                    custom.name,
                    custom.dimensionId,
                    side,
                    idIt->second
                );
                return;
            }
            idMatched = true;
        }
        if (nameMatched && idMatched) {
            return;
        }
    }

    auto [it, inserted] = dimMgr.mDimensionDefinitionGroup->mDimensionDefinitions.get().try_emplace(custom.name);
    if (inserted) {
        copyDimensionDefinition(it->second, custom.definition);
        applyDimensionDefinitionFields(it->second, custom.minHeight, custom.maxHeight, targetType);
    } else {
        getLogger().debug(
            "Dimension definition for '{}' (id={}) was already present on replay {}",
            custom.name,
            custom.dimensionId,
            side
        );
    }

    if (nameIdStore && !nameIdStore->mNameIdMap.contains(custom.name) && !nameIdStore->mNameIdMap.contains(dimIdType)) {
        nameIdStore->mNameIdMap.emplace(custom.name, dimIdType);
        if (nameIdStore->mNextCustomId.mValue <= dimIdType.mValue && dimIdType.mValue < nameIdStore->mMaxId.mValue
            && dimIdType.mValue < std::numeric_limits<uint16_t>::max()) {
            nameIdStore->mNextCustomId = DimensionIdType{static_cast<uint16_t>(dimIdType.mValue + 1)};
        }
    }

    dimMgr._registerCustomDimensionWithFactory(custom.name, targetType);
    getLogger().info(
        "Registered replay custom dimension '{}' (id={}, height=[{}, {})) on replay {}",
        custom.name,
        custom.dimensionId,
        custom.minHeight,
        custom.maxHeight,
        side
    );
}

std::shared_ptr<ItemRegistryPacket const> ReplaySession::takeRecordedItemRegistry() {
    std::string payload;
    {
        std::lock_guard lock(mReplayItemRegistryMutex);
        payload.swap(mReplayItemRegistryPayload);
    }
    if (payload.empty()) return nullptr;

    auto restore = [&] {
        std::lock_guard lock(mReplayItemRegistryMutex);
        if (mReplayItemRegistryPayload.empty()) mReplayItemRegistryPayload = std::move(payload);
    };
    auto decode = [&]() -> std::shared_ptr<ItemRegistryPacket const> {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ItemRegistryPacket);
        if (!packet) throw std::runtime_error("Unable to create a recorded item registry packet");

        ReadOnlyBinaryStream stream(payload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error("Unable to decode the recorded item registry");
        }
        mRecordedItemRegistryApplied.store(true, std::memory_order_release);
        return std::static_pointer_cast<ItemRegistryPacket const>(std::move(packet));
    };

    // ItemRegistryPacket::read locks the thread-local item registry and asserts when that lock fails. Replay start
    // is still the main menu, so the bytes stay stored until this hook. The join dispatcher has already installed
    // that registry; if it has not, keep the bytes for a later packet instead of crashing.
    try {
        if (ItemRegistryManager::getItemRegistry().mWeakRegistry.expired()) {
            auto client = ll::service::getClientInstance();
            if (!client) {
                restore();
                getLogger().error("Unable to decode the recorded item registry because the client is unavailable");
                return nullptr;
            }
            auto registry = client->getItemRegistry();
            if (registry.mWeakRegistry.expired()) {
                restore();
                getLogger().error(
                    "Unable to decode the recorded item registry because the client item registry is not ready"
                );
                return nullptr;
            }
            ItemRegistryManager::ScopedItemRegistry scope(registry.mWeakRegistry);
            return decode();
        }
        return decode();
    } catch (std::exception const& exception) {
        getLogger().error("Unable to prepare the recorded item registry: {}", exception.what());
    } catch (...) {
        getLogger().error("Unable to prepare the recorded item registry");
    }
    return nullptr;
}

void ReplaySession::logRecordedItemRegistryApplied(ItemRegistryPacket const& packet) const {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto const registry = client->getItemRegistry();
    // lookupByName locks the ref and asserts when it is empty.
    if (registry.mWeakRegistry.expired()) return;

    int custom   = 0;
    int resolved = 0;
    for (auto const& item : *packet.mItems) {
        auto const& name = item.mName->getString();
        if (name.starts_with("minecraft:")) continue;
        ++custom;
        if (registry.lookupByName(HashedString{name})) ++resolved;
    }
    getLogger()
        .info("Registered recorded item ids items={} custom={} resolved={}", packet.mItems->size(), custom, resolved);
}

void ReplaySession::applyRecordedBlockRegistry() {
    // Two hooks land here while the replay world loads: the StartGame handler and the LevelRenderer constructor
    // (the only caller of finalizeBlockComponentStorageForRendering). The bare flag below is a check-then-act race
    // that lets both run the registration concurrently, so serialize them and re-check under the lock.
    std::lock_guard lock(mRecordedBlockRegistryMutex);

    auto const threadId = std::hash<std::thread::id>{}(std::this_thread::get_id());
    if (mRecordedBlockRegistryApplied) {
        getLogger().debug("Recorded block registry already applied (t{})", threadId);
        return;
    }
    auto startGame = mReplayStartGame;
    if (!startGame) return;
    getLogger().debug("Applying recorded block registry (t{})", threadId);
    mRecordedBlockRegistryApplied = true;

    auto& properties = *startGame->mBlockProperties;
    if (properties.empty()) {
        getLogger().debug("Recorded StartGame carries no block properties");
        return;
    }

    try {
        auto level = ll::service::getLevel();
        if (!level) throw std::runtime_error("Level is unavailable");
        level->initializeBlockDefinitionGroup();

        auto* definitions = level->getBlockDefinitions();
        if (!definitions) throw std::runtime_error("Block definitions are unavailable");

        auto& registry = BlockTypeRegistry::get();

        // The registry exposes no updater version accessor, so read it back from a vanilla permutation.
        std::optional<uint> updaterVersion;
        for (auto& [name, blockType] : *BlockTypeRegistry::get().mBlockLookupMap) {
            if (updaterVersion) break;
            for (auto const& permutation : *blockType->mBlockPermutations) {
                if (!permutation) continue;
                auto const& serializationId = permutation->mSerializationId;
                if (!serializationId->contains("version", Tag::Type::Int)) continue;
                updaterVersion = static_cast<uint>(serializationId->at("version").get<IntTag>().data);
                break;
            }
        }
        if (!updaterVersion) throw std::runtime_error("Unable to resolve the block updater version");

        auto const preloadedGeometry = preloadRecordedBlockGeometry(properties);
        definitions->digestServerBlockProperties(properties);

        size_t                              registered = 0;
        std::vector<BlockDefinition const*> newlyRegisteredDefinitions;
        for (auto const& [name, tag] : properties) {
            // The vanilla blocks have already been registered locally; only custom blocks from recorded resource packs
            // need to be registered here.
            if (registry.lookupByName(HashedString{name}, false)) continue;

            auto const* definition = definitions->tryGetBlockDefinition(name);
            if (!definition) continue;

            auto blockType = definitions->registerDataDrivenBlock(definition->mDescription);
            if (!blockType) continue;

            blockType->createBlockPermutations(*updaterVersion);
            definitions->initBlockTypeFromDefinition(*blockType, *definition);
            newlyRegisteredDefinitions.push_back(definition);
            ++registered;
        }

        auto const injectedVisuals = injectRecordedBlockMaterialComponents(properties);

        // Component descriptions require mAllowModifyingComponents == true, so initialize newly registered blocks
        // (and never already-finalized vanilla/prior blocks) before finalizeBlockComponentStorage() locks them.
        for (auto const* definition : newlyRegisteredDefinitions) {
            definitions->initializeBlockFromDefinition(*definition, *level);
        }

        // 26.51 no longer exports BlockTypeRegistry::setupDirectAccessBlocks; it is inlined into
        // VanillaWorldSystems::init, which already ran when this replay world was created, and it is the only
        // writer of mDirectAccessBlocks, so there is nothing left to refresh here.
        registry.finalizeBlockComponentStorage();

        auto& palette = level->getBlockPalette();
        palette.initFromBlockDefinitions();
        palette.cacheBlockComponentData();
        for (auto const& [name, tag] : properties) {
            auto blockType = registry.lookupByName(HashedString{name}, false);
            if (!blockType) continue;
            for (auto const& permutation : *blockType->mBlockPermutations) {
                if (permutation) permutation->cacheComponentData();
            }
        }

        getLogger().debug(
            "Registered {} recorded custom block types (geometry={}, visuals={})",
            registered,
            preloadedGeometry,
            injectedVisuals
        );
    } catch (std::exception const& exception) {
        getLogger().error("Unable to register recorded custom blocks: {}", exception.what());
    } catch (...) {
        getLogger().error("Unable to register recorded custom blocks");
    }
}

size_t ReplaySession::preloadRecordedBlockGeometry(std::vector<ServerBlockProperty> const& properties) {
    auto client = ll::service::getClientInstance();
    if (!client) return 0;

    auto                            geometry         = client->getGeometryGroup();
    auto&                           resourceManager  = client->getResourcePackManager();
    auto                            minEngineVersion = MinEngineVersion::fromString("0.0.0");
    std::unordered_set<std::string> geometryPaths;

    std::function<void(CompoundTagVariant const&)> collectGeometryNames;
    collectGeometryNames = [&](CompoundTagVariant const& value) {
        if (auto const* stringTag = std::get_if<StringTag>(&value.mTagStorage)) {
            auto const& geometryName = static_cast<std::string const&>(*stringTag);
            auto const  marker       = geometryName.find(".block.");
            if (!geometryName.starts_with("geometry.") || marker == std::string::npos) return;

            auto path  = std::string{"models/blocks/"};
            path      += geometryName.substr(9, marker - 9);
            path      += '/';
            path      += geometryName.substr(marker + 7);
            for (auto& character : path) {
                if (character == '.') character = '_';
            }
            path += ".geometry.json";
            geometryPaths.insert(std::move(path));
            return;
        }
        if (auto const* compound = std::get_if<CompoundTag>(&value.mTagStorage)) {
            for (auto const& [key, nested] : *compound) collectGeometryNames(nested);
        }
    };

    for (auto const& [name, tag] : properties) {
        for (auto const& [key, value] : *tag) collectGeometryNames(value);
    }

    size_t loaded = 0;
    for (auto const& path : geometryPaths) {
        std::string content;
        if (!resourceManager.load(ResourceLocation{Core::PathView{path}}, content)) continue;
        geometry->loadModelPackFromStringSync(path, content, minEngineVersion);
        ++loaded;
    }
    return loaded;
}

size_t ReplaySession::injectRecordedBlockMaterialComponents(std::vector<ServerBlockProperty> const& properties) {
    auto level = ll::service::getLevel();
    if (!level) return 0;

    auto* definitions = level->getBlockDefinitions();
    if (!definitions) return 0;

    auto& registry = BlockTypeRegistry::get();

    // Blocks without material_instances fall back to the legacy blocks.json texture aliases.
    std::unordered_map<std::string, std::string> legacyTextures;
    if (auto client = ll::service::getClientInstance()) {
        auto collectLegacyTextures = [&](std::string const& content) {
            auto root = nlohmann::ordered_json::parse(content, nullptr, false);
            if (root.is_object()) {
                for (auto const& [blockName, value] : root.items()) {
                    if (!value.is_object()) continue;
                    auto const textures = value.find("textures");
                    if (textures == value.end()) continue;

                    std::string texture;
                    if (textures->is_string()) {
                        texture = textures->get<std::string>();
                    } else if (textures->is_object()) {
                        for (auto const& face : {"north", "up", "south", "east", "west", "down"}) {
                            auto const faceTexture = textures->find(face);
                            if (faceTexture != textures->end() && faceTexture->is_string()) {
                                texture = faceTexture->get<std::string>();
                                break;
                            }
                        }
                    }
                    if (!texture.empty()) legacyTextures.emplace(blockName, std::move(texture));
                }
            }
        };
        client->getResourcePackManager().iteratePacks([&](PackInstance const& pack) {
            std::string content;
            if (pack.getResource(Core::Path{"blocks.json"}, content)) collectLegacyTextures(content);
        });
    }

    size_t modernInjected = 0;
    size_t legacyInjected = 0;
    for (auto const& [name, tag] : properties) {
        auto const* definition = definitions->tryGetBlockDefinition(name);
        if (!definition) continue;

        auto const* materialDescription =
            definition->mBaseComponents->getComponentDescription("minecraft:material_instances");
        auto const* geometryDescription = definition->mBaseComponents->getComponentDescription("minecraft:geometry");

        auto blockType = registry.lookupByName(HashedString{name}, false);
        if (!blockType) continue;
        auto& type = const_cast<BlockType&>(*blockType);

        // Init layer only: the engine's rendering pass skips blocks whose Rendering layer is already marked.
        auto inject = [&type](BlockComponentDescription const& description) {
            // 26.51 folds BlockGeometryDescription's storage overload into a stub; the context overload does the work
            // and the base class forwards it to the storage overload for other descriptions.
            auto initialize = [&](BlockComponentStorage& storage) {
                struct {
                    BlockComponentStorage* storage;
                    BlockType*             blockType;
                } layout{&storage, &type};
                static_assert(sizeof(layout) == sizeof(BlockComponentDescription::InitializationContext));
                description.initializeComponent(
                    *reinterpret_cast<BlockComponentDescription::InitializationContext*>(&layout)
                );
            };

            type.mComponents->allowComponentReplacement();
            initialize(*type.mComponents);
            BlockTypeComponentStorageFinalizer{}.finalizeComponentData(type);

            for (auto const& permutation : *type.mBlockPermutations) {
                if (!permutation) continue;
                permutation->mComponents->allowComponentReplacement();
                initialize(*permutation->mComponents);
                BlockComponentStorageFinalizer{}.finalizeComponentData(*permutation);
            }
        };

        if (materialDescription) {
            if (geometryDescription) {
                // The 26.51.6 headers stub NetworkedBlockComponentDescription, hiding the base; the call is virtual.
                inject(*geometryDescription);
            }
            inject(*reinterpret_cast<BlockMaterialInstancesDescription const*>(materialDescription));
            ++modernInjected;
            continue;
        }

        auto const legacy = legacyTextures.find(name);
        if (legacy == legacyTextures.end()) continue;

        BlockMaterialInstancesDescription const material{
            legacy->second,
            BlockRenderLayer::RenderlayerOpaque,
            1.0f,
            true,
            TintMethod::None,
            false,
            false,
            false,
            false
        };
        inject(material);
        ++legacyInjected;
    }
    getLogger().debug("Injected recorded block visuals: material={} legacy={}", modernInjected, legacyInjected);
    return modernInjected + legacyInjected;
}

void ReplaySession::releaseReplayResourcePacks() {
    mReplayResourcePacksInfo.store(nullptr, std::memory_order_release);
    mReplayResourcePackStack.store(nullptr, std::memory_order_release);
    if (!mReplayCachedResourcePacksLoaded) return;
    mReplayCachedResourcePacksLoaded = false;

    if (auto client = ll::service::getClientInstance()) {
        try {
            client->getResourcePackRepository().removePacksLoadedFromCache();
        } catch (std::exception const& exception) {
            getLogger().error("Unable to release replay resource packs loaded from cache: {}", exception.what());
        } catch (...) {
            getLogger().error("Unable to release replay resource packs loaded from cache");
        }
    }
    // The cache sources pointing at the mount are gone now, so its files can be deleted.
    if (mMountedReplayPacks) {
        io::packs::removeMountedPacks(*mMountedReplayPacks);
        mMountedReplayPacks.reset();
    }
}

void ReplaySession::onWorldReady() {
    if (!mInitialSnapshotApplied) {
        applyInitialSnapshot();
        mInitialSnapshotApplied = true;
        if (mReplayFailed) throw std::runtime_error("Unable to apply replay snapshot");
        return;
    }

    if (mChunkInjectionPending) {
        if (!tryFinishChunkInjection()) {
            if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
            return;
        }
    }
    if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");

    mWorldReady = true;
    getLogger().info("Replay ready at tick {} ({})", mCurrentTick, mIsPaused ? "paused" : "playing");
}

void ReplaySession::applyInitialSnapshot() {
    if (mReaders.empty()) throw std::runtime_error("Replay contains no chunks");

    applySnapshot(*mReaders.front(), true, true);
}

void ReplaySession::applySnapshot(ReplayReader& reader, bool followRecordedPlayer, bool serverPlayerRelocated) {
    if (mChunkInjectionPending) throw std::runtime_error("Previous replay snapshot is still being applied");

    if (!refreshReplayPlayer()) throw std::runtime_error("Replay player is unavailable while applying snapshot");
    auto* replayPlayer = mReplayPlayer;

    if (mReaderIndex >= mSnapshotContexts.size()) {
        throw std::runtime_error("Replay snapshot context index is out of range");
    }
    auto const&        snapshotContext = mSnapshotContexts[mReaderIndex];
    PlaybackView const snapshotView{
        snapshotContext.x,
        snapshotContext.y,
        snapshotContext.z,
        snapshotContext.yaw,
        snapshotContext.pitch
    };
    auto const   targetDimension  = DimensionType{snapshotContext.dimensionId};
    bool const   changesDimension = replayPlayer->getDimensionId() != targetDimension;
    bool const   useSnapshotView  = followRecordedPlayer || changesDimension || mTeleportToSubjectPending;
    PlaybackView transitionView   = snapshotView;
    if (!useSnapshotView) {
        auto const& position = replayPlayer->getPosition();
        auto const& rotation = replayPlayer->getRotation();
        transitionView       = PlaybackView{position.x, position.y, position.z, rotation.y, rotation.x};
    }
    // Actor::teleport lands one eye height above the request. Snapshot and observer positions are already eye height.
    transitionView.y                   -= kServerEyeHeight;
    bool const relocateWithinDimension  = useSnapshotView && !serverPlayerRelocated;
    if (!ensureReplayDimension(targetDimension, transitionView, relocateWithinDimension)) {
        if (!mReplayFailed) {
            auto const generation = mDimensionTransitionRequest ? mDimensionTransitionRequest->generation : 0;
            mPendingSnapshotApply = PendingSnapshotApply{
                mReaderIndex,
                followRecordedPlayer || changesDimension,
                serverPlayerRelocated || useSnapshotView,
                generation
            };
        }
        return;
    }

    // The snapshot resends every column it covers, which supersedes chunks a seek still holds.
    clearSeekChunkDeferral();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mRecordedDoDaylightCycle = mInitialRecordedDoDaylightCycle;
    if (!clearRecordedEntities()) {
        mReplayFailed = true;
        return;
    }
    if (!clearReplayObjectives()) {
        mReplayFailed = true;
        return;
    }

    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
    }
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;
    mChunkInjectionPending   = false;
    mApplyingChunkSnapshot   = true;
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
    mApplyingSnapshotChunks.clear();
    mPendingSnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mInjectedLevelChunks     = 0;
    mInjectedSubChunkPackets = 0;
    mInjectedSubChunkEntries = 0;
    mReusedSnapshotColumns   = 0;
    mDirectLevelChunks       = 0;
    mDirectSubChunkPackets   = 0;
    mDirectSubChunkEntries   = 0;

    mSkipCurrentSnapshotConfigPackets = !mSnapshotConfigDirty && !mExportForceSnapshotOnSeek
                                     && mAppliedSnapshotConfigReaderIndex
                                     && *mAppliedSnapshotConfigReaderIndex == mReaderIndex;
    mChunkModChannels.clear();
    integration::ModDataRegistry::instance().resetReplayChannels();
    reader.handleSnapshot(*this);
    mSkipCurrentSnapshotConfigPackets = false;
    reader.resetToStart();
    if (mReplayFailed) {
        mAppliedSnapshotConfigReaderIndex.reset();
        mSnapshotConfigDirty   = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    mAppliedSnapshotConfigReaderIndex = mReaderIndex;
    mSnapshotConfigDirty              = false;
    if (!mPendingSnapshotLocalPlayer) {
        getLogger().error("Replay snapshot {} is missing its CreateLocalPlayer action", mReaderIndex);
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    std::optional<visuals::EntityRenderPose> snapshotCameraView;
    if (snapshotContext.hasView) {
        snapshotCameraView = visuals::EntityRenderPose{
            {snapshotContext.viewX, snapshotContext.viewY, snapshotContext.viewZ},
            snapshotContext.viewPitch,
            snapshotContext.viewYaw,
            snapshotContext.viewYaw,
            snapshotContext.viewYaw
        };
    }
    visuals::queueReplaySubjectCameraOffset(
        {snapshotContext.cameraOffsetX, snapshotContext.cameraOffsetY, snapshotContext.cameraOffsetZ},
        snapshotContext.fov,
        snapshotCameraView
    );

    PlaybackView view;
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive && mExportCameraViewpoint) {
        auto const& position = *mExportCameraViewpoint;
        view                 = PlaybackView{position.x, position.y, position.z, position.yaw, position.pitch};
        replayPlayer->moveTo(Vec3{view.x, view.y, view.z}, Vec2{view.pitch, view.yaw});
    } else if (useSnapshotView) {
        view = snapshotView;
        replayPlayer->moveTo(Vec3{view.x, view.y, view.z}, Vec2{view.pitch, view.yaw});
    } else {
        auto const& position = replayPlayer->getPosition();
        auto const& rotation = replayPlayer->getRotation();
        view                 = PlaybackView{position.x, position.y, position.z, rotation.y, rotation.x};
    }
    mChunkInjectionStartedAt = std::chrono::steady_clock::now();
    if (!prepareChunkInjectionPlan(view)) {
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    mChunkPlanPreparationMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt).count();
    getLogger().debug(
        "Prepared replay snapshot {} around ({:.3f}, {:.3f}, {:.3f}) before chunk injection (centerSource={})",
        mReaderIndex,
        view.x,
        view.y,
        view.z,
        followRecordedPlayer ? "recorded-player"
                             : (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive && mExportCameraViewpoint
                                    ? "export-camera"
                                    : "operator-player")
    );

    mChunkInjectionPending = true;
    std::optional<size_t> const inFlightLimit = levelChunksInFlightLimit();
    getLogger().debug(
        "Starting distance-prioritized replay chunk streaming with {} columns, {} SubChunk packets, and a LevelChunk "
        "in-flight limit of {} (plan {:.3f} ms)",
        mPendingLevelChunkIndices.size(),
        mPendingSubChunkPackets.size(),
        inFlightLimit ? std::to_string(*inFlightLimit) : std::string("unlimited"),
        mChunkPlanPreparationMs
    );
}

bool ReplaySession::ensureReplayDimension(
    DimensionType       target,
    PlaybackView const& view,
    bool                relocateWithinDimension
) {
    if (!mReplayPlayer) return false;
    if (mPendingReplayDimension) {
        if (*mPendingReplayDimension == target) return false;
        getLogger().info(
            "Superseding pending replay dimension transition to {} with new target {}",
            mPendingReplayDimension->mValue,
            target.mValue
        );
        mDimensionTransitionGeneration.fetch_add(1, std::memory_order_acq_rel);
        if (mDimensionTransitionRequest) {
            mDimensionTransitionRequest->status.store(DimensionTransitionStatus::Cancelled, std::memory_order_release);
            mDimensionTransitionRequest.reset();
        }
        mPendingReplayDimension.reset();
        mDimensionTransitionPending.store(false, std::memory_order_release);
        mDimensionTransitionSettledUpdates = 0;
        mDimensionTransitionStartedAt      = {};
    }
    bool const changesDimension = mReplayPlayer->getDimensionId() != target;
    if (!changesDimension && !relocateWithinDimension) {
        mReplayDimension.store(&mReplayPlayer->getDimension(), std::memory_order_release);
        return true;
    }
    if (changesDimension && mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) {
        mExportCameraViewpoint.reset();
    }

    auto       request         = std::make_shared<DimensionTransitionRequest>();
    auto       playerUuid      = mReplayPlayer->getUuid();
    auto       replayLevelId   = mReplayLevelId;
    auto       sourceDimension = mReplayPlayer->getDimensionId();
    auto       position        = Vec3{view.x, view.y, view.z};
    auto       rotation        = Vec2{view.pitch, view.yaw};
    auto const generation      = mDimensionTransitionGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    request->generation        = generation;
    auto* generationCounter    = &mDimensionTransitionGeneration;
    invalidateObserverServerSync();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    mObserverPreviewInRange = false;

    if (!clearRecordedEntities()) {
        getLogger().error(
            "Unable to clear recorded entities before leaving replay dimension {}",
            sourceDimension.mValue
        );
        mReplayFailed = true;
        return false;
    }

    // Stop applying source-dimension protection before destination packets can arrive.
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mReplayDimension.store(nullptr, std::memory_order_release);

    mPendingReplayDimension            = target;
    mDimensionTransitionPending.store(true, std::memory_order_release);
    mDimensionTransitionRequest        = request;
    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionStartedAt      = std::chrono::steady_clock::now();
    getLogger().debug(
        "Replay dimension transition generation {} started at tick {} from dimension {} to {}",
        generation,
        mCurrentTick,
        sourceDimension.mValue,
        target.mValue
    );
    auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (target.mValue >= kFirstCustomDimensionId) {
        applyRecordedDimensionDataToClient();
    }

    std::string targetName;
    if (profile) {
        if (auto const it = profile->customDimensions.find(target.mValue); it != profile->customDimensions.end()) {
            targetName = it->second.name;
        } else if (auto const nameIt = profile->names.find(target.mValue); nameIt != profile->names.end()) {
            targetName = nameIt->second;
        }
    }

    ll::thread::ServerThreadExecutor::getDefault().execute([request,
                                                            generation,
                                                            generationCounter,
                                                            playerUuid,
                                                            replayLevelId = std::move(replayLevelId),
                                                            position,
                                                            rotation,
                                                            target,
                                                            profile,
                                                            targetName = std::move(targetName)] {
        if (generationCounter->load(std::memory_order_acquire) != generation) return;
        auto expected = DimensionTransitionStatus::Pending;
        if (!request->status.compare_exchange_strong(
                expected,
                DimensionTransitionStatus::Dispatching,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            )) {
            return;
        }

        auto fail = [&request] {
            auto expectedStatus = DimensionTransitionStatus::Dispatching;
            request->status.compare_exchange_strong(
                expectedStatus,
                DimensionTransitionStatus::Failed,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            );
        };

        try {
            if (generationCounter->load(std::memory_order_acquire) != generation) return;
            auto level = ll::service::getLevel();
            if (!level || level->getLevelId() != replayLevelId) {
                getLogger().error("Unable to change replay dimension: replay server level is unavailable");
                fail();
                return;
            }

            if (target.mValue >= kFirstCustomDimensionId && profile) {
                if (auto const it = profile->customDimensions.find(target.mValue);
                    it != profile->customDimensions.end()) {
                    registerCustomDimension(*level, it->second, "server");
                }
            }

            auto targetDimension = level->getOrCreateDimension(target).lock();
            // Custom dimension ids are absent from VanillaDimensions, so resolve them by name instead.
            if (!targetDimension && !targetName.empty()) {
                targetDimension = level->getDimensionManager().getOrCreateDimension(targetName).lock();
            }
            auto* player = level->getPlayer(playerUuid);
            if (!targetDimension || !player) {
                getLogger().error(
                    "Unable to change replay dimension to {}: target dimension or server player is unavailable",
                    target.mValue
                );
                fail();
                return;
            }

            if (generationCounter->load(std::memory_order_acquire) != generation) {
                fail();
                return;
            }

            // Revisited dimensions need a fresh native LevelChunk publication.
            auto const& chunkPublisher = player->mChunkPublisherView.get();
            if (chunkPublisher) chunkPublisher->clearRegion();
            auto const teleportDimension = targetDimension->getDimensionId();
            player->teleport(position, teleportDimension, rotation);
            if (generationCounter->load(std::memory_order_acquire) != generation) {
                fail();
                return;
            }
            auto expectedStatus = DimensionTransitionStatus::Dispatching;
            if (!request->status.compare_exchange_strong(
                    expectedStatus,
                    DimensionTransitionStatus::Succeeded,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire
                )) {
                return;
            }
        } catch (std::exception const& e) {
            getLogger().error("Unable to change replay dimension to {}: {}", target.mValue, e.what());
            fail();
        } catch (...) {
            getLogger().error("Unable to change replay dimension to {}", target.mValue);
            fail();
        }
    });
    return false;
}

void ReplaySession::processPendingDimensionTransition() {
    if (!mPendingReplayDimension) return;
    if (!mDimensionTransitionRequest) {
        mReplayFailed = true;
        throw std::runtime_error("Replay dimension transition lost its server request");
    }

    auto const status = mDimensionTransitionRequest->status.load(std::memory_order_acquire);
    if (status == DimensionTransitionStatus::Failed || status == DimensionTransitionStatus::Cancelled) {
        mReplayFailed = true;
        throw std::runtime_error("Replay server dimension transition failed");
    }

    auto const elapsed          = std::chrono::steady_clock::now() - mDimensionTransitionStartedAt;
    bool const playerAvailable  = refreshReplayPlayer();
    bool const dimensionMatches = playerAvailable && mReplayPlayer->getDimensionId() == *mPendingReplayDimension;
    auto const waitComponent =
        playerAvailable ? mReplayPlayer->getEntityContext().tryGetComponent<LocalPlayerDimensionWaitComponent>()
                        : nullptr;
    bool const waitingForAcknowledgment =
        waitComponent && waitComponent->mWaitingForServerDimensionChangeAcknowledgment;
    auto const client               = ll::service::getClientInstance();
    bool const loadingScreenVisible = client
                                   && (client->isShowingLoadingScreen() || client->isShowingProgressScreen()
                                       || client->isShowingWorldProgressScreen());
    bool const readyToRender        = client && client->isReadyToRender();

    if (elapsed >= DIMENSION_TRANSITION_TIMEOUT) {
        getLogger().error(
            "Replay dimension transition generation {} to {} timed out after {} ms with request status {}; "
            "playerAvailable={}, currentDimension={}, dimensionMatches={}, waitingForAck={}, loadingScreen={}, "
            "readyToRender={}",
            mDimensionTransitionRequest->generation,
            mPendingReplayDimension->mValue,
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
            static_cast<int>(status),
            playerAvailable,
            playerAvailable ? mReplayPlayer->getDimensionId().mValue : 0,
            dimensionMatches,
            waitingForAcknowledgment,
            loadingScreenVisible,
            readyToRender
        );
        mReplayFailed = true;
        throw std::runtime_error("Replay dimension transition timed out");
    }

    if (!playerAvailable) {
        mDimensionTransitionSettledUpdates = 0;
        return;
    }

    if (status == DimensionTransitionStatus::Succeeded && dimensionMatches && waitingForAcknowledgment
        && elapsed >= DIMENSION_ACK_FALLBACK_DELAY) {
        if (client) {
            bool expected = false;
            if (mDimensionTransitionRequest->acknowledgmentFallbackQueued
                    .compare_exchange_strong(expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
                PlayerActionPacket acknowledgment{};
                acknowledgment.mAction    = PlayerActionType::ChangeDimensionAck;
                acknowledgment.mRuntimeId = mReplayPlayer->getRuntimeID();
                client->getPacketSender().sendToServer(acknowledgment);
                getLogger().debug(
                    "Sent replay dimension acknowledgment fallback from the client for generation {}",
                    mDimensionTransitionRequest->generation
                );
            }
        }
    }

    bool const acknowledgmentGraceComplete =
        !waitingForAcknowledgment
        || mDimensionTransitionRequest->acknowledgmentFallbackQueued.load(std::memory_order_acquire);
    if (status != DimensionTransitionStatus::Succeeded || !dimensionMatches || !acknowledgmentGraceComplete) {
        mDimensionTransitionSettledUpdates = 0;
        return;
    }

    if (waitingForAcknowledgment && mDimensionTransitionSettledUpdates == 0) {
        getLogger().warn(
            "Replay dimension transition generation {} reached dimension {} but its client acknowledgment remains "
            "pending; continuing after the fallback grace period",
            mDimensionTransitionRequest->generation,
            mPendingReplayDimension->mValue
        );
    }

    if (!client) {
        mDimensionTransitionSettledUpdates = 0;
        return;
    }

    if (loadingScreenVisible && mDimensionTransitionSettledUpdates == 0) {
        getLogger().debug(
            "Replay dimension transition generation {} reached dimension {} behind the loading screen "
            "(readyToRender={})",
            mDimensionTransitionRequest->generation,
            mPendingReplayDimension->mValue,
            readyToRender
        );
    }

    if (++mDimensionTransitionSettledUpdates >= DIMENSION_TRANSITION_SETTLE_UPDATES) {
        completeReplayDimensionTransition();
    }
}

void ReplaySession::completeReplayDimensionTransition() {
    if (!refreshReplayPlayer()) return;
    auto const completedGeneration = mDimensionTransitionRequest->generation;
    auto const elapsed             = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - mDimensionTransitionStartedAt
    );
    getLogger().debug(
        "Replay dimension transition generation {} completed at tick {} in dimension {} after {} ms",
        completedGeneration,
        mCurrentTick,
        mReplayPlayer->getDimensionId().mValue,
        elapsed.count()
    );
    mReplayDimension.store(&mReplayPlayer->getDimension(), std::memory_order_release);
    mPendingReplayDimension.reset();
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mDimensionTransitionRequest.reset();
    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionStartedAt      = {};
    mCompletedDimensionGeneration      = completedGeneration;
    resetDimensionScopedReplayState();
    mDimensionEntryChunks    = true;
    mChunkIsolationDimension = mReplayPlayer->getDimensionId();
    // The observer keeps its old coordinates in the new dimension; bring it to the recorded player once that is known.
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) mTeleportToSubjectPending = true;
}

void ReplaySession::resetDimensionScopedReplayState() {
    clearSeekChunkDeferral();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty = false;
    mAppliedSnapshotConfigReaderIndex.reset();
    mSnapshotConfigDirty              = true;
    mSkipCurrentSnapshotConfigPackets = false;
    mFlushingSnapshotGamePackets      = false;
    mChunkInjectionPending            = false;
    mChunkInjectionPlanPrepared = false;
    mApplyingChunkSnapshot      = false;
    mCenterChunksReady          = false;
    mSnapshotGamePacketPhase    = SnapshotGamePacketPhase::StreamingChunks;
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mRemainingSubChunkPacketsByColumn.clear();
    mPendingSnapshotLocalPlayer.reset();
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mAppliedSnapshotColumns.clear();
    mPendingSnapshotColumns.clear();
    mDirtySnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mCenterChunkPositions.clear();
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    clearReplayPlayers(false);
    mRecordedLocalPlayerId.reset();
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
}

bool ReplaySession::refreshReplayPlayer() {
    auto  client = ll::service::getClientInstance();
    auto* player = client ? client->getLocalPlayer() : nullptr;
    if (!player || !isReplayLevel(player->getLevel())) {
        // Stale on failure: callers must not act on a player object the engine may have already destroyed.
        mReplayPlayer = nullptr;
        return false;
    }

    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    mReplayPlayer = player;
    if (mPendingReplayDimension && player->getDimensionId() != *mPendingReplayDimension) {
        mReplayDimension.store(nullptr, std::memory_order_release);
    } else {
        mReplayDimension.store(&player->getDimension(), std::memory_order_release);
    }
    return true;
}

static void noteSkippedReplayChunk(bool levelChunk, int packetDimension, int currentDimension, int tick) {
    struct Signature {
        bool levelChunk;
        int  packetDimension;
        int  currentDimension;
        int  tick;
    };
    static Signature last{};
    static int       suppressed = 0;
    static bool      haveLast   = false;
    Signature const  now{levelChunk, packetDimension, currentDimension, tick};
    if (haveLast && now.levelChunk == last.levelChunk && now.packetDimension == last.packetDimension
        && now.currentDimension == last.currentDimension && now.tick == last.tick) {
        ++suppressed;
        return;
    }
    int const repeatedBefore = haveLast ? suppressed : 0;
    getLogger().debug(
        "replay chunk skipped kind={} dimension={} current={} tick={} repeatedBefore={}",
        levelChunk ? "level" : "sub",
        packetDimension,
        currentDimension,
        tick,
        repeatedBefore
    );
    last       = now;
    suppressed = 0;
    haveLast   = true;
}

std::optional<ReplaySession::FollowedChunkCenter>
ReplaySession::followedPlayerChunkCenter(DimensionType const& snapshotDimension) {
    if (!visuals::isReplaySubjectViewDriven() || visuals::isReplaySubjectRecorder()) return std::nullopt;
    std::string const choice = replaySubjectChoice();
    if (choice.empty() || !mReplayPlayer) return std::nullopt;

    ActorUniqueID id;
    if (auto const raw = parseEntityChoice(choice)) {
        id = ActorUniqueID{*raw};
    } else {
        std::lock_guard lock(mReplayPlayersMutex);
        auto const      it = mReplayPlayers.find(choice);
        if (it == mReplayPlayers.end() || it->second.recorder || !it->second.present) return std::nullopt;
        id = it->second.id;
    }

    Actor* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor || actor == mReplayPlayer || actor->getDimensionId() != snapshotDimension) return std::nullopt;
    auto const position = actor->getPosition();
    if (!std::isfinite(position.x) || !std::isfinite(position.z)) return std::nullopt;
    return FollowedChunkCenter{choice, position.x, position.z};
}

ReplaySession::ChunkPacketMeta const* ReplaySession::getOrDecodeChunkPacketMeta(int index, bool levelChunk) {
    if (index < 0 || static_cast<size_t>(index) >= mChunkPackets.size()) return nullptr;
    size_t const idx = static_cast<size_t>(index);
    if (mChunkPacketMetaCache.size() < mChunkPackets.size()) {
        mChunkPacketMetaCache.resize(mChunkPackets.size());
    }
    auto& meta = mChunkPacketMetaCache[idx];
    if (meta.initialized) {
        return meta.isLevelChunk == levelChunk ? &meta : nullptr;
    }

    auto packet = MinecraftPackets::createPacket(
        levelChunk ? MinecraftPacketIds::FullChunkData : MinecraftPacketIds::SubChunkPacket
    );
    if (!packet || !packet->mHandler) return nullptr;

    ReadOnlyBinaryStream stream(mChunkPackets[idx], false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return nullptr;

    ChunkPacketMeta decoded;
    decoded.initialized  = true;
    decoded.isLevelChunk = levelChunk;
    if (levelChunk) {
        auto const& chunk                     = static_cast<LevelChunkPacket const&>(*packet);
        decoded.cacheEnabled                  = static_cast<bool>(chunk.mCacheEnabled);
        decoded.clientNeedsToRequestSubchunks = chunk.mClientRequestSubChunkLimit->has_value();
        decoded.dimensionId                   = static_cast<DimensionType const&>(chunk.mDimensionId);
        decoded.pos                           = *chunk.mPos;
    } else {
        auto const& subChunk         = static_cast<SubChunkPacket const&>(*packet);
        decoded.cacheEnabled         = static_cast<bool>(subChunk.mCacheEnabled);
        decoded.dimensionId          = static_cast<DimensionType const&>(subChunk.mDimensionType);
        auto const& entries          = *subChunk.mSubChunkData;
        decoded.totalSubChunkEntries = entries.size();
        auto const& center           = *subChunk.mCenterPos;
        decoded.subChunkEntries.reserve(entries.size());
        for (auto const& entry : entries) {
            auto const& offset     = *entry.mSubChunkPosOffset;
            auto const  result     = static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult);
            bool const  successful = isSuccessfulSubChunkResult(result);
            decoded.subChunkEntries.push_back(
                SubChunkEntryMeta{
                    ChunkPos{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)},
                    center.y + static_cast<int>(offset.mY),
                    successful,
            }
            );
        }
    }

    meta = std::move(decoded);
    return &meta;
}

bool ReplaySession::prepareChunkInjectionPlan(PlaybackView const& view) {
    struct PrioritizedLevelChunk {
        ChunkPos pos;
        int64_t  distanceSquared;
        int      index;
    };
    struct PrioritizedSubChunk {
        PendingSubChunkPacket packet;
        int64_t               distanceSquared;
        size_t                playableCount{};
        bool                  needsFiltering{};
    };

    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) {
        getLogger().error("Replay dimension disappeared while preparing chunk streaming");
        return false;
    }

    int const   snapshotChunkX = static_cast<int>(std::floor(view.x / 16.0f));
    int const   snapshotChunkZ = static_cast<int>(std::floor(view.z / 16.0f));
    int         centerX        = snapshotChunkX;
    int         centerZ        = snapshotChunkZ;
    bool        followCenter   = false;
    std::string followSubject;
    if (auto const followed = followedPlayerChunkCenter(replayDimension->getDimensionId())) {
        centerX       = static_cast<int>(std::floor(followed->x / 16.0f));
        centerZ       = static_cast<int>(std::floor(followed->z / 16.0f));
        followCenter  = true;
        followSubject = followed->subject;
    }
    auto const distanceSquared = [centerX, centerZ](ChunkPos const& pos) {
        int64_t const dx = static_cast<int64_t>(pos.x) - centerX;
        int64_t const dz = static_cast<int64_t>(pos.z) - centerZ;
        return dx * dx + dz * dz;
    };

    std::vector<PrioritizedLevelChunk>                    levelChunks;
    std::unordered_set<ChunkPos>                          levelChunkPositions;
    std::unordered_set<ChunkPos>                          requestModeLevelChunks;
    std::unordered_map<ChunkPos, SnapshotColumnIdentity>  targetColumns;
    std::unordered_map<ChunkPos, std::unordered_set<int>> subChunkIndicesByColumn;
    size_t                                                skippedBlobCachePackets = 0;
    size_t                                                skippedDimensionPackets = 0;
    levelChunks.reserve(mPendingLevelChunkIndices.size());
    levelChunkPositions.reserve(mPendingLevelChunkIndices.size());
    requestModeLevelChunks.reserve(mPendingLevelChunkIndices.size());

    for (int index : mPendingLevelChunkIndices) {
        auto const* meta = getOrDecodeChunkPacketMeta(index, true);
        if (!meta) {
            getLogger().error("Unable to decode replay LevelChunk packet {} while preparing streaming", index);
            return false;
        }
        if (meta->cacheEnabled) {
            ++skippedBlobCachePackets;
            continue;
        }
        auto const packetDimension = meta->dimensionId;
        if (packetDimension != replayDimension->getDimensionId()) {
            ++skippedDimensionPackets;
            noteSkippedReplayChunk(
                true,
                packetDimension.mValue,
                replayDimension->getDimensionId().mValue,
                mCurrentTick
            );
            continue;
        }

        ChunkPos const pos = meta->pos;
        if (!levelChunkPositions.emplace(pos).second) {
            auto const duplicate = std::find_if(levelChunks.begin(), levelChunks.end(), [&pos](auto const& existing) {
                return existing.pos == pos;
            });
            if (duplicate != levelChunks.end()) duplicate->index = index;
            if (meta->clientNeedsToRequestSubchunks) {
                requestModeLevelChunks.emplace(pos);
            } else {
                requestModeLevelChunks.erase(pos);
            }
            targetColumns[pos].levelChunkIndex = index;
            continue;
        }
        if (meta->clientNeedsToRequestSubchunks) {
            requestModeLevelChunks.emplace(pos);
        }
        targetColumns[pos].levelChunkIndex = index;
        levelChunks.push_back(PrioritizedLevelChunk{pos, distanceSquared(pos), index});
    }

    std::stable_sort(levelChunks.begin(), levelChunks.end(), [](auto const& left, auto const& right) {
        if (left.distanceSquared != right.distanceSquared) return left.distanceSquared < right.distanceSquared;
        if (left.pos.x != right.pos.x) return left.pos.x < right.pos.x;
        return left.pos.z < right.pos.z;
    });

    mCenterChunkPositions.clear();
    for (auto const& levelChunk : levelChunks) {
        if (std::abs(levelChunk.pos.x - centerX) <= 2 && std::abs(levelChunk.pos.z - centerZ) <= 2) {
            mCenterChunkPositions.emplace(levelChunk.pos);
        }
    }
    if (mCenterChunkPositions.empty() && !levelChunks.empty()) {
        mCenterChunkPositions.emplace(levelChunks.front().pos);
    }

    auto& protectedChunks = mApplyingChunkSnapshot ? mApplyingSnapshotChunks : mSnapshotChunks;
    protectedChunks.insert(levelChunkPositions.begin(), levelChunkPositions.end());

    auto& chunkSource = *replayDimension->mChunkSource;

    std::vector<PrioritizedSubChunk> subChunks;
    subChunks.reserve(mPendingSubChunkIndices.size());
    mRemainingSubChunkPacketsByColumn.clear();
    for (int index : mPendingSubChunkIndices) {
        auto const* meta = getOrDecodeChunkPacketMeta(index, false);
        if (!meta) {
            getLogger().error("Unable to decode replay SubChunk packet {} while preparing streaming", index);
            return false;
        }
        if (meta->cacheEnabled) {
            ++skippedBlobCachePackets;
            continue;
        }
        auto const packetDimension = meta->dimensionId;
        if (packetDimension != replayDimension->getDimensionId()) {
            ++skippedDimensionPackets;
            noteSkippedReplayChunk(
                false,
                packetDimension.mValue,
                replayDimension->getDimensionId().mValue,
                mCurrentTick
            );
            continue;
        }

        if (meta->totalSubChunkEntries == 0) {
            getLogger().error("Replay SubChunk packet {} contains no successful entries", index);
            return false;
        }
        if (meta->totalSubChunkEntries > MAX_SUB_CHUNK_ENTRIES_PER_PACKET) {
            getLogger().error(
                "Replay SubChunk packet {} has {} entries, exceeding the per-packet limit {}",
                index,
                meta->totalSubChunkEntries,
                MAX_SUB_CHUNK_ENTRIES_PER_PACKET
            );
            return false;
        }

        PendingSubChunkPacket pending;
        pending.index        = index;
        size_t playableCount = 0;
        for (auto const& entry : meta->subChunkEntries) {
            if (!entry.successful) continue;
            ChunkPos const target = entry.column;
            if (!levelChunkPositions.contains(target) && !mSnapshotChunks.contains(target)) {
                if (mApplyingChunkSnapshot) {
                    getLogger().error(
                        "Replay snapshot SubChunk packet {} targets column ({}, {}) without a LevelChunk",
                        index,
                        target.x,
                        target.z
                    );
                    return false;
                }
                auto existing = chunkSource.getExistingChunk(target);
                if (!existing || existing->mIsEmptyClientChunk
                    || existing->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                    continue;
                }
            }

            ++playableCount;
            subChunkIndicesByColumn[target].emplace(entry.subChunk);
            if (std::find(pending.targets.begin(), pending.targets.end(), target) == pending.targets.end()) {
                pending.targets.emplace_back(target);
            }
        }
        if (pending.targets.empty()) continue;
        bool const needsFiltering = playableCount != meta->totalSubChunkEntries;
        int64_t    priority       = std::numeric_limits<int64_t>::max();
        for (auto const& target : pending.targets) {
            targetColumns[target].subChunkIndices.emplace_back(index);
            priority = std::min(priority, distanceSquared(target));
        }
        subChunks.push_back(PrioritizedSubChunk{std::move(pending), priority, playableCount, needsFiltering});
    }

    for (auto& [_, identity] : targetColumns) {
        std::sort(identity.subChunkIndices.begin(), identity.subChunkIndices.end());
        identity.subChunkIndices.erase(
            std::unique(identity.subChunkIndices.begin(), identity.subChunkIndices.end()),
            identity.subChunkIndices.end()
        );
    }

    mReusableSnapshotColumns.clear();
    for (auto const& [pos, identity] : targetColumns) {
        auto applied = mAppliedSnapshotColumns.find(pos);
        if (identity.levelChunkIndex >= 0 && applied != mAppliedSnapshotColumns.end() && applied->second == identity
            && !mDirtySnapshotColumns.contains(pos)) {
            auto chunk = chunkSource.getExistingChunk(pos);
            if (!chunk || chunk->mIsEmptyClientChunk
                || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                continue;
            }
            {
                std::scoped_lock lock(mPendingLevelChunksMutex);
                auto const       retained = mRetainedReplayChunks.find(pos);
                if (retained == mRetainedReplayChunks.end() || retained->second != chunk) continue;
            }
            mReusableSnapshotColumns.emplace(pos);
        }
    }
    mReusedSnapshotColumns = mReusableSnapshotColumns.size();

    mChunkIsolationDimension = replayDimension->getDimensionId();

    int const    minimumSubChunk = static_cast<int>(replayDimension->mHeightRange->mMin) / 16;
    size_t const subChunkCount   = static_cast<size_t>(replayDimension->getHeightInSubchunks());
    if (subChunkCount == 0) {
        getLogger().error("Replay dimension has no subchunk slots");
        return false;
    }

    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    if (!mApplyingChunkSnapshot) {
        // Already-loaded columns with no LevelChunk in this batch do not reset subchunks to NeedsRequest, so vanilla
        // SubChunkPacket handling would ignore their updates; apply them directly instead.
        for (auto const& [pos, _] : subChunkIndicesByColumn) {
            if (levelChunkPositions.contains(pos)) continue;
            auto existing = chunkSource.getExistingChunk(pos);
            if (existing && !existing->mIsEmptyClientChunk
                && existing->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded) {
                mDirectSubChunkColumns.emplace(pos);
            }
        }
    }
    bool const seekFlushedBatch = mSeekFlushedBatch;
    for (auto const& [pos, identity] : targetColumns) {
        if (mReusableSnapshotColumns.contains(pos) || identity.levelChunkIndex < 0) continue;
        // Applied directly, a merged seek batch left the loaded columns of a dimension it just entered empty.
        if (seekFlushedBatch) continue;
        if (!requestModeLevelChunks.contains(pos)) {
            continue;
        }

        auto covered = subChunkIndicesByColumn.find(pos);
        if (covered == subChunkIndicesByColumn.end() || covered->second.size() != subChunkCount) {
            continue;
        }
        bool const coversCompleteHeight =
            std::all_of(covered->second.begin(), covered->second.end(), [minimumSubChunk, subChunkCount](int index) {
                return index >= minimumSubChunk && static_cast<size_t>(index - minimumSubChunk) < subChunkCount;
            });
        if (!coversCompleteHeight) {
            continue;
        }

        auto chunk = chunkSource.getExistingChunk(pos);
        if (!chunk || chunk->mIsEmptyClientChunk
            || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded
            || chunk->mSubChunks->size() != subChunkCount) {
            continue;
        }
        {
            // Use the native load path until this column belongs to the current replay dimension.
            std::scoped_lock lock(mPendingLevelChunksMutex);
            auto const       retained = mRetainedReplayChunks.find(pos);
            if (retained == mRetainedReplayChunks.end() || retained->second != chunk) continue;
        }

        mDirectSnapshotColumns.emplace(pos);
        mDirectLevelChunkIndices.emplace(identity.levelChunkIndex);
    }

    std::unordered_set<ChunkPos> queuedLevelChunkPositions;
    mPendingLevelChunkIndices.clear();
    mPendingLevelChunkIndices.reserve(levelChunks.size() - mReusedSnapshotColumns);
    for (auto const& levelChunk : levelChunks) {
        if (mReusableSnapshotColumns.contains(levelChunk.pos)) continue;
        mPendingLevelChunkIndices.emplace_back(levelChunk.index);
        queuedLevelChunkPositions.emplace(levelChunk.pos);
    }

    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mCompletedLevelChunkPositions.insert(mReusableSnapshotColumns.begin(), mReusableSnapshotColumns.end());
    }

    std::stable_sort(subChunks.begin(), subChunks.end(), [](auto const& left, auto const& right) {
        return left.distanceSquared < right.distanceSquared;
    });
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSubChunkPackets.reserve(subChunks.size());
    for (auto& subChunk : subChunks) {
        bool const reusable =
            std::all_of(subChunk.packet.targets.begin(), subChunk.packet.targets.end(), [this](ChunkPos const& pos) {
                return mReusableSnapshotColumns.contains(pos);
            });
        if (reusable) continue;

        if (subChunk.needsFiltering) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
            if (!packet) {
                getLogger().error("Unable to create a SubChunk packet while preparing replay streaming");
                return false;
            }
            ReadOnlyBinaryStream stream(mChunkPackets[static_cast<size_t>(subChunk.packet.index)], false);
            if (!packet->read(stream) || !stream.ensureReadCompleted() || !packet->mHandler) {
                getLogger().error(
                    "Unable to decode replay SubChunk packet {} while preparing streaming",
                    subChunk.packet.index
                );
                return false;
            }
            auto&                                           decoded = static_cast<SubChunkPacket&>(*packet);
            auto const&                                     entries = *decoded.mSubChunkData;
            auto const&                                     center  = *decoded.mCenterPos;
            std::vector<SubChunkPacket::SubChunkPacketData> playableEntries;
            playableEntries.reserve(subChunk.playableCount);
            for (auto const& entry : entries) {
                auto const result = static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult);
                if (!isSuccessfulSubChunkResult(result)) continue;
                auto const&    offset = *entry.mSubChunkPosOffset;
                ChunkPos const target{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)};
                if (std::find(subChunk.packet.targets.begin(), subChunk.packet.targets.end(), target)
                    == subChunk.packet.targets.end()) {
                    continue;
                }
                playableEntries.emplace_back(entry);
            }
            *decoded.mSubChunkData = std::move(playableEntries);
            PlaybackBuffer filteredPayload;
            decoded.write(filteredPayload);
            subChunk.packet.payload = std::move(filteredPayload.mBuffer);
        }

        for (auto const& target : subChunk.packet.targets) {
            if (queuedLevelChunkPositions.contains(target)) subChunk.packet.dependencies.emplace_back(target);
            ++mRemainingSubChunkPacketsByColumn[target];
        }
        mPendingSubChunkPackets.emplace_back(std::move(subChunk.packet));
    }
    prepareSubChunkReadiness();
    mPendingSubChunkIndices.clear();

    if (skippedBlobCachePackets != 0) {
        getLogger().warn(
            "Skipped {} replay chunk packets that depend on unavailable server blob-cache data",
            skippedBlobCachePackets
        );
    }

    mPendingSnapshotColumns = std::move(targetColumns);
    if (mApplyingChunkSnapshot || !levelChunks.empty()) {
        getLogger().debug(
            "Prepared replay {} chunk batch with {} target columns: {} reused, {} direct, {} native",
            mApplyingChunkSnapshot ? "snapshot" : "timeline",
            mPendingSnapshotColumns.size(),
            mReusedSnapshotColumns,
            mDirectSnapshotColumns.size(),
            levelChunks.size() - mReusedSnapshotColumns - mDirectSnapshotColumns.size()
        );
    }

    mPendingLevelChunkCursor    = 0;
    mPendingSubChunkCursor      = 0;
    std::string const centerKey = std::format(
        "{}|{}|{}|{}|{}|{}|{}",
        followCenter ? "follow" : "snapshot",
        followSubject,
        replayDimension->getDimensionId().mValue,
        centerX,
        centerZ,
        snapshotChunkX,
        snapshotChunkZ
    );
    if (centerKey != mChunkCenterLogKey) {
        mChunkCenterLogKey = centerKey;
        getLogger().debug(
            "replay chunk center center={} subject={} dimension={} centerChunk={},{} snapshotChunk={},{} planned={} "
            "injected={} skipped={}",
            followCenter ? "follow" : "snapshot",
            followSubject.empty() ? "-" : followSubject,
            replayDimension->getDimensionId().mValue,
            centerX,
            centerZ,
            snapshotChunkX,
            snapshotChunkZ,
            levelChunks.size(),
            mPendingLevelChunkIndices.size(),
            skippedBlobCachePackets + skippedDimensionPackets
        );
    }
    mChunkInjectionPlanPrepared = true;
    return true;
}

void ReplaySession::completeSnapshotChunkInjection() {
    for (auto const& [pos, _] : mPendingSnapshotColumns) {
        mDirtySnapshotColumns.erase(pos);
    }
    mAppliedSnapshotColumns = std::move(mPendingSnapshotColumns);
    mPendingSnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mChunkInjectionPending   = false;
}

bool ReplaySession::ensureChunkInjectionPlan() {
    if (mChunkInjectionPlanPrepared) return true;
    auto* player = mReplayPlayer;
    if (!player) {
        getLogger().error("Unable to finish replay chunk injection: replay player is unavailable");
        mReplayFailed = true;
        return false;
    }
    auto const&  rotation       = player->getRotation();
    auto const&  playerPosition = player->getPosition();
    auto const   position       = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive && mExportCameraViewpoint
                                    ? *mExportCameraViewpoint
                                    : ReplayCameraViewpoint{playerPosition.x, playerPosition.y, playerPosition.z};
    PlaybackView view{position.x, position.y, position.z, rotation.y, rotation.x};
    mChunkInjectionStartedAt = std::chrono::steady_clock::now();
    if (!prepareChunkInjectionPlan(view)) {
        getLogger().error("Unable to prepare the replay chunk injection plan");
        mReplayFailed = true;
        return false;
    }
    mChunkPlanPreparationMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt).count();
    return true;
}

// A timeline batch streams in while playback advances; anything that may reload the world or must show finished
// terrain waits for it.
bool ReplaySession::chunkInjectionHoldsReplay() const {
    if (!mChunkInjectionPending) return false;
    return !mTimelineChunksStreaming || mSeekTargetTick >= 0 || mRequestedSeekTick.load(std::memory_order_acquire) >= 0
        || mExportSeekRequested || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive
        || (hasPendingReplayReaderBoundary() && nextReaderForcesSnapshot());
}

bool ReplaySession::tryFinishChunkInjection(std::optional<std::chrono::steady_clock::time_point> catchUpDeadline) {
    if (!mChunkInjectionPending) return true;
    if (mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList) {
        // A seek is waiting on these, so it drains them in one pass instead of spreading them over client ticks.
        bool const seeking = mSeekTargetTick >= 0 && !mExportSeekRequested;
        auto const deadline =
            std::chrono::steady_clock::now() + (seeking ? SeekEntityPacketBudget : SnapshotGamePacketBudget);
        if (!flushPendingSnapshotGamePackets(
                false,
                seeking ? std::numeric_limits<size_t>::max() : SNAPSHOT_GAME_PACKETS_PER_TICK,
                deadline
            )) {
            mReplayFailed = true;
            return false;
        }
        if (!mPendingSnapshotGamePackets.empty()) {
            return false;
        }
        if (seeking) {
            completeSnapshotChunkInjection();
            return true;
        }
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::WaitingAfterEntities;
        return false;
    }
    if (mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterEntities) {
        completeSnapshotChunkInjection();
        return true;
    }
    if (!ensureChunkInjectionPlan()) return false;

    bool const   completionProgress = mChunkCompletionObserved.exchange(false, std::memory_order_acq_rel);
    size_t const levelCursorBefore  = mPendingLevelChunkCursor;
    size_t const subCursorBefore    = mPendingSubChunkCursor;
    bool const   newTick            = mChunkInjectionTicks == 0 || mChunkInjectionCountedSerial != mSessionTickSerial;
    if (newTick) {
        ++mChunkInjectionTicks;
        mChunkInjectionCountedSerial = mSessionTickSerial;
    }
    auto const injectionStarted = std::chrono::steady_clock::now();
    // A seek shares one deadline across its whole catch-up; normal playback keeps the per-tick frame budget.
    auto const perTickBudget           = mCenterChunksReady ? OuterChunkInjectionBudget : CenterChunkInjectionBudget;
    auto const deadline                = catchUpDeadline ? *catchUpDeadline : injectionStarted + perTickBudget;
    size_t     injectedSubChunkPackets = 0;
    if (!injectReadySubChunkPackets(injectedSubChunkPackets, deadline) || !injectPendingLevelChunks(deadline)) {
        return false;
    }
    // LevelChunks injected just above can complete synchronously and unblock SubChunk packets.
    if (!injectReadySubChunkPackets(injectedSubChunkPackets, deadline)) {
        return false;
    }
    updateCenterChunkReadiness();
    mChunkInjectionDurationsMs.emplace_back(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - injectionStarted).count()
    );

    size_t completedAfter;
    size_t inFlight;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        completedAfter = mCompletedLevelChunkPositions.size();
        inFlight       = mPendingLevelChunks.size();
    }

    bool const allLevelsInjected    = mPendingLevelChunkCursor >= mPendingLevelChunkIndices.size();
    bool const allSubChunksInjected = mPendingSubChunkCursor >= mPendingSubChunkPackets.size();
    if (allLevelsInjected && inFlight == 0 && allSubChunksInjected) return finishChunkInjection();

    bool const madeProgress = completionProgress || mPendingLevelChunkCursor != levelCursorBefore
                           || mPendingSubChunkCursor != subCursorBefore;
    if (madeProgress) mChunkInjectionIdleTicks = 0;
    else if (newTick) ++mChunkInjectionIdleTicks;

    if (newTick && (mChunkInjectionTicks == 1 || mChunkInjectionTicks % 20 == 0)) {
        getLogger().debug(
            "Streaming replay chunks: LevelChunk {}/{} queued, {} completed, {} in flight; SubChunk {}/{} injected",
            mPendingLevelChunkCursor,
            mPendingLevelChunkIndices.size(),
            completedAfter,
            inFlight,
            mPendingSubChunkCursor,
            mPendingSubChunkPackets.size()
        );
        getLogger().flush();
    }
    if (mChunkInjectionIdleTicks >= CHUNK_INJECTION_STALL_TIMEOUT_TICKS) {
        getLogger().error(
            "Replay chunk streaming made no progress for {} ticks ({} LevelChunks in flight, SubChunk {}/{}, {} "
            "waiting for native subchunk processing)",
            mChunkInjectionIdleTicks,
            inFlight,
            mPendingSubChunkCursor,
            mPendingSubChunkPackets.size(),
            mBusySubChunkPackets
        );
        mReplayFailed = true;
    }
    return false;
}

std::optional<size_t> ReplaySession::levelChunksInFlightLimit() const {
    if (mSeekTargetTick >= 0 && !mExportSeekRequested) {
        return std::nullopt;
    }
    return MAX_LEVEL_CHUNKS_IN_FLIGHT;
}

bool ReplaySession::injectPendingLevelChunks(std::chrono::steady_clock::time_point deadline) {
    size_t                      processed     = 0;
    std::optional<size_t> const inFlightLimit = levelChunksInFlightLimit();
    while (mPendingLevelChunkCursor < mPendingLevelChunkIndices.size()) {
        if (processed != 0 && std::chrono::steady_clock::now() >= deadline) {
            break;
        }

        int const  index  = mPendingLevelChunkIndices[mPendingLevelChunkCursor];
        bool const direct = mDirectLevelChunkIndices.contains(index);
        if (!direct && inFlightLimit) {
            std::scoped_lock lock(mPendingLevelChunksMutex);
            if (mPendingLevelChunks.size() >= *inFlightLimit) {
                break;
            }
        }

        bool applied = false;
        if (direct) {
            applied = applyRequestModeLevelChunkDirect(mChunkPackets[static_cast<size_t>(index)]);
            if (!applied) {
                getLogger().debug("Direct replay LevelChunk update unavailable; using native loading");
                mDirectLevelChunkIndices.erase(index);
                continue;
            }
        } else {
            applied = injectChunkPacket(mChunkPackets[static_cast<size_t>(index)], MinecraftPacketIds::FullChunkData);
        }
        if (!applied) {
            getLogger().error(
                "Unable to {} replay LevelChunk packet {} of {}",
                direct ? "apply directly" : "inject",
                mPendingLevelChunkCursor,
                mPendingLevelChunkIndices.size()
            );
            mReplayFailed = true;
            return false;
        }
        ++mPendingLevelChunkCursor;
        ++processed;
    }
    return true;
}

bool ReplaySession::injectReadySubChunkPackets(
    size_t&                               injectedPackets,
    std::chrono::steady_clock::time_point deadline
) {
    std::vector<ChunkPos> completed;
    for (;;) {
        {
            std::scoped_lock lock(mPendingLevelChunksMutex);
            completed.swap(mNewlyCompletedLevelChunkPositions);
        }
        for (auto const& pos : completed) {
            auto waiting = mSubChunkPacketsAwaitingColumn.find(pos);
            if (waiting == mSubChunkPacketsAwaitingColumn.end()) continue;
            for (size_t const index : waiting->second) {
                if (--mUnmetSubChunkDependencies[index] == 0) mReadySubChunkPackets.push(index);
            }
            mSubChunkPacketsAwaitingColumn.erase(waiting);
        }
        completed.clear();
        if (mReadySubChunkPackets.empty()) return true;

        // Packets whose subchunks are still being processed natively wait for a later injection pass. Later packets
        // for the same columns wait with them so the updates keep their recorded order.
        std::vector<size_t>          busy;
        std::unordered_set<ChunkPos> busyColumns;
        auto const                   requeueBusy = [&] {
            for (size_t const index : busy) mReadySubChunkPackets.push(index);
            mBusySubChunkPackets = busy.size();
        };
        // Injection completes columns synchronously, so new completions are collected again once these are drained.
        while (!mReadySubChunkPackets.empty()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                requeueBusy();
                return true;
            }
            size_t const index = mReadySubChunkPackets.top();
            mReadySubChunkPackets.pop();
            auto&      pending  = mPendingSubChunkPackets[index];
            bool const waitsFor = std::any_of(pending.targets.begin(), pending.targets.end(), [&](ChunkPos const& pos) {
                return busyColumns.contains(pos);
            });
            auto const result =
                waitsFor ? SubChunkApplyResult::TargetBusy : injectReadySubChunkPacket(pending, injectedPackets);
            if (result == SubChunkApplyResult::Failed) {
                requeueBusy();
                return false;
            }
            if (result == SubChunkApplyResult::TargetBusy) {
                busy.emplace_back(index);
                busyColumns.insert(pending.targets.begin(), pending.targets.end());
            }
        }
        if (!busy.empty()) {
            requeueBusy();
            return true;
        }
        mBusySubChunkPackets = 0;
    }
}

void ReplaySession::prepareSubChunkReadiness() {
    clearSubChunkReadiness();
    mUnmetSubChunkDependencies.assign(mPendingSubChunkPackets.size(), 0);
    std::scoped_lock lock(mPendingLevelChunksMutex);
    // Completions after this point are reported through mNewlyCompletedLevelChunkPositions.
    mNewlyCompletedLevelChunkPositions.clear();
    for (size_t index = 0; index < mPendingSubChunkPackets.size(); ++index) {
        for (auto const& dependency : mPendingSubChunkPackets[index].dependencies) {
            if (mCompletedLevelChunkPositions.contains(dependency)) continue;
            ++mUnmetSubChunkDependencies[index];
            mSubChunkPacketsAwaitingColumn[dependency].emplace_back(index);
        }
        if (mUnmetSubChunkDependencies[index] == 0) mReadySubChunkPackets.push(index);
    }
}

void ReplaySession::clearSubChunkReadiness() {
    mReadySubChunkPackets = {};
    mSubChunkPacketsAwaitingColumn.clear();
    mUnmetSubChunkDependencies.clear();
}

ReplaySession::SubChunkApplyResult
ReplaySession::injectReadySubChunkPacket(PendingSubChunkPacket& pending, size_t& injectedPackets) {
    bool const       direct  = std::all_of(pending.targets.begin(), pending.targets.end(), [this](ChunkPos const& pos) {
        return mDirectSubChunkColumns.contains(pos) || mDirectSnapshotColumns.contains(pos)
            || mReusableSnapshotColumns.contains(pos);
    });
    std::string_view payload = pending.payload.empty()
                                 ? std::string_view{mChunkPackets[static_cast<size_t>(pending.index)]}
                                 : std::string_view{pending.payload};
    bool             applied = false;
    if (direct) {
        auto const result = applySubChunkDirect(payload);
        if (result == SubChunkApplyResult::TargetBusy) return result;
        applied = result == SubChunkApplyResult::Applied;
    } else {
        applied = injectChunkPacket(payload, MinecraftPacketIds::SubChunkPacket);
    }
    // Native SubChunk handling only accepts subchunks waiting for a response, so it cannot disturb a subchunk that
    // is still being processed.
    if (direct && !applied) {
        getLogger().debug("Direct replay SubChunk update unavailable; using native loading");
        for (auto const& target : pending.targets) {
            mDirectSubChunkColumns.erase(target);
            mDirectSnapshotColumns.erase(target);
        }
        applied = injectChunkPacket(payload, MinecraftPacketIds::SubChunkPacket);
    }
    if (!applied) {
        getLogger()
            .error("Unable to {} replay SubChunk packet {}", direct ? "apply directly" : "inject", pending.index);
        mReplayFailed = true;
        return SubChunkApplyResult::Failed;
    }

    pending.injected = true;
    ++mPendingSubChunkCursor;
    ++injectedPackets;
    for (auto const& target : pending.targets) {
        auto remaining = mRemainingSubChunkPacketsByColumn.find(target);
        if (remaining != mRemainingSubChunkPacketsByColumn.end() && remaining->second != 0) {
            --remaining->second;
        }
    }
    return SubChunkApplyResult::Applied;
}

void ReplaySession::updateCenterChunkReadiness() {
    if (mCenterChunksReady || mCenterChunkPositions.empty()) return;

    std::unordered_set<ChunkPos> completed;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        completed = mCompletedLevelChunkPositions;
    }
    for (auto const& pos : mCenterChunkPositions) {
        if (!completed.contains(pos)) return;
        auto remaining = mRemainingSubChunkPacketsByColumn.find(pos);
        if (remaining != mRemainingSubChunkPacketsByColumn.end() && remaining->second != 0) return;
    }

    mCenterChunksReady = true;
    auto const elapsed =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt);
    size_t const queuedCenterColumns = static_cast<size_t>(
        std::count_if(mCenterChunkPositions.begin(), mCenterChunkPositions.end(), [this](ChunkPos const& pos) {
            return !mReusableSnapshotColumns.contains(pos);
        })
    );
    size_t const queuedOuterColumns = mPendingLevelChunkIndices.size() - queuedCenterColumns;
    getLogger().debug(
        "Replay center ready with {} columns in {:.3f} ms after {} ticks; streaming {} outer columns",
        mCenterChunkPositions.size(),
        elapsed.count(),
        mChunkInjectionTicks,
        queuedOuterColumns
    );
}

bool ReplaySession::finishChunkInjection() {
    // Native request-mode loading can reuse a column without replacing its biomes.
    // Apply only the last packet per column, after all native work has finished.
    for (int index : mPendingLevelChunkIndices) {
        if (mDirectLevelChunkIndices.contains(index)) continue;
        if (auto const* meta = getOrDecodeChunkPacketMeta(index, true); meta && !meta->clientNeedsToRequestSubchunks) {
            continue;
        }
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
        if (!packet) {
            mReplayFailed = true;
            return false;
        }
        ReadOnlyBinaryStream stream(mChunkPackets[static_cast<size_t>(index)], false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            mReplayFailed = true;
            return false;
        }
        auto const& levelChunk = static_cast<LevelChunkPacket const&>(*packet);
        if (levelChunk.mClientRequestSubChunkLimit->has_value() && !applyRequestModeLevelChunkData(levelChunk)) {
            auto const& pos = *levelChunk.mPos;
            getLogger().error("Unable to restore replay chunk metadata at ({}, {})", pos.x, pos.z);
            mReplayFailed = true;
            return false;
        }
    }
    updateCenterChunkReadiness();
    bool const applyingSnapshot = mApplyingChunkSnapshot;
    mDimensionEntryChunks       = false;

    size_t completedLevelChunks;
    size_t retainedReplayChunks;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        completedLevelChunks = mCompletedLevelChunkPositions.size();
        retainedReplayChunks = mRetainedReplayChunks.size();
    }
    auto const elapsed =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt);
    double injectionP95Ms = 0.0;
    double injectionMaxMs = 0.0;
    if (!mChunkInjectionDurationsMs.empty()) {
        auto sortedDurations = mChunkInjectionDurationsMs;
        std::sort(sortedDurations.begin(), sortedDurations.end());
        size_t const p95Index = (sortedDurations.size() * 95 + 99) / 100 - 1;
        injectionP95Ms        = sortedDurations[p95Index];
        injectionMaxMs        = sortedDurations.back();
    }

    if (applyingSnapshot) {
        mSnapshotChunks        = std::move(mApplyingSnapshotChunks);
        mApplyingChunkSnapshot = false;
    }

    if (applyingSnapshot
        && !flushPendingSnapshotGamePackets(
            true,
            std::numeric_limits<size_t>::max(),
            std::chrono::steady_clock::time_point::max()
        )) {
        mReplayFailed = true;
        return false;
    }
    if (applyingSnapshot && !applyPendingSnapshotLocalPlayer()) {
        mReplayFailed = true;
        return false;
    }

    if (applyingSnapshot) {
        getLogger().debug(
            "Applied replay snapshot in {:.3f} ms after {} ticks with {} reused columns, {} direct and {} native "
            "LevelChunks ({} completed), and {} direct SubChunk packets ({} entries) plus {} native packets ({} "
            "entries); plan {:.3f} ms, injection tick p95 {:.3f} ms, max {:.3f} ms",
            elapsed.count(),
            mChunkInjectionTicks,
            mReusedSnapshotColumns,
            mDirectLevelChunks,
            mInjectedLevelChunks,
            completedLevelChunks,
            mDirectSubChunkPackets,
            mDirectSubChunkEntries,
            mInjectedSubChunkPackets,
            mInjectedSubChunkEntries,
            mChunkPlanPreparationMs,
            injectionP95Ms,
            injectionMaxMs
        );
    } else if (mInjectedLevelChunks != 0 || mDirectLevelChunks != 0) {
        getLogger().debug(
            "Applied replay timeline chunks in {:.3f} ms after {} ticks with {} LevelChunks and {} SubChunk "
            "packets ({} entries); {} replay columns retained",
            elapsed.count(),
            mChunkInjectionTicks,
            mInjectedLevelChunks,
            mInjectedSubChunkPackets,
            mInjectedSubChunkEntries,
            retainedReplayChunks
        );
    } else {
        getLogger().debug(
            "Applied replay timeline SubChunks in {:.3f} ms after {} ticks with {} packets ({} entries)",
            elapsed.count(),
            mChunkInjectionTicks,
            mInjectedSubChunkPackets,
            mInjectedSubChunkEntries
        );
    }

    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mSeekFlushedBatch = false;
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
    }
    mPendingLevelChunkCursor    = 0;
    mPendingSubChunkCursor      = 0;
    mChunkInjectionTicks        = 0;
    mChunkInjectionIdleTicks    = 0;
    mChunkInjectionPlanPrepared = false;
    mSnapshotGamePacketPhase =
        applyingSnapshot ? SnapshotGamePacketPhase::WaitingAfterPlayerList : SnapshotGamePacketPhase::StreamingChunks;
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;

    if (!applyingSnapshot) {
        // A seek re-sends the same columns repeatedly, so record what landed; dirty marks must survive for replay.
        for (auto& [pos, identity] : mPendingSnapshotColumns) {
            if (identity.levelChunkIndex < 0) mDirtySnapshotColumns.emplace(pos);
            else mAppliedSnapshotColumns.insert_or_assign(pos, std::move(identity));
        }
        mPendingSnapshotColumns.clear();
        mReusableSnapshotColumns.clear();
        mDirectSnapshotColumns.clear();
        mDirectSubChunkColumns.clear();
        mDirectLevelChunkIndices.clear();
        mInjectedLevelChunks     = 0;
        mInjectedSubChunkPackets = 0;
        mInjectedSubChunkEntries = 0;
        mReusedSnapshotColumns   = 0;
        mDirectLevelChunks       = 0;
        mDirectSubChunkPackets   = 0;
        mDirectSubChunkEntries   = 0;
        mChunkInjectionPending   = false;
        if (std::exchange(mTimelineChunksStreaming, false)) {
            queueHeldBlockPacketsForRelease();
            mSeekLatestLevelChunks.clear();
            mSeekLatestBlockLevelChunks.clear();
            mSeekLatestSubChunks.clear();
            mSeekHeldBlockPackets.clear();
        }
        // Block updates held behind a merged seek or streaming batch go on top of the data that just landed.
        if (!mSeekReleasedPackets.empty() && !releaseSeekPackets()) {
            mReplayFailed = true;
            return false;
        }
        return true;
    }

    // Preserve the 1-tick PlayerList -> remote AddPlayer skin timing when remote players are queued;
    // when an interactive seek has no remote AddPlayer packets left, drain non-player snapshot packets now.
    bool const seeking = mSeekTargetTick >= 0 && !mExportSeekRequested;
    bool const hasPendingRemotePlayers =
        std::any_of(mPendingSnapshotGamePackets.begin(), mPendingSnapshotGamePackets.end(), [](auto const& entry) {
            return entry.first == MinecraftPacketIds::AddPlayer;
        });
    if (seeking && !hasPendingRemotePlayers) {
        if (!mPendingSnapshotGamePackets.empty()) {
            auto const deadline = std::chrono::steady_clock::now() + SeekEntityPacketBudget;
            if (!flushPendingSnapshotGamePackets(false, std::numeric_limits<size_t>::max(), deadline)) {
                mReplayFailed = true;
                return false;
            }
        }
        if (mPendingSnapshotGamePackets.empty()) {
            completeSnapshotChunkInjection();
            return true;
        }
    }

    return false;
}

void ReplaySession::handleNextTick() {
    if (mIsProcessingSnapshot) {
        throw std::runtime_error("Can't go to next tick while processing snapshot");
    }
    if (isInSeekBulkCatchUp()) {
        mCurrentTick += 1;
        if (mReplayTime && mRecordedDoDaylightCycle) {
            ++*mReplayTime;
        }
        mSeekBulkCatchUpDirty = true;
        return;
    }
    // A tick a player did not move still has to settle that player's map bob; the last step would otherwise stick.
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto& [rawId, bobTick] : gReplayHandBobTick) {
            if (bobTick == mCurrentTick) continue;
            ActorUniqueID const id{rawId};
            if (!mRecordedEntityIds.contains(id)) continue;
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            updateReplayHandBob(*actor, 0.0f);
            bobTick = mCurrentTick;
        }
        decayIdleReplayWalkAnimation(level, mReplayPlayer, mRecordedEntityIds, mEntityRenderKeys, mCurrentTick);
        level.forEachPlayer([&](Player& player) {
            if (&player == mReplayPlayer) return true;
            if (!mRecordedEntityIds.contains(player.getOrCreateUniqueID())) return true;
            updateReplayGlidingTicks(player, false);
            return true;
        });
    }
    visuals::commitReplayEntityPoses(static_cast<int64_t>(mCurrentTick) + 1);
    if (mReplayPlayer) {
        visuals::refreshReplayRidingAttachments(
            collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys)
        );
    }
    mCurrentTick += 1;
    integration::setCompatReplayClock(mCurrentTick, false);
    if (mReplayTime && mRecordedDoDaylightCycle) {
        ++*mReplayTime;
    }
    enforceReplayWorldTime();
    updateReplaySubjectPosture(false);
}

void ReplaySession::handleSnapshotContext(PlaybackSnapshotContext const& context) {
    if (!mIsProcessingSnapshot) {
        throw std::runtime_error("Snapshot context appeared outside a replay snapshot");
    }
    if (mReaderIndex >= mSnapshotContexts.size() || context != mSnapshotContexts[mReaderIndex]) {
        throw std::runtime_error("Replay snapshot context changed after preflight");
    }
}

void ReplaySession::handleCreateLocalPlayer(PlaybackBuffer& data) {
    auto const       remaining = data.getWritePointer() - data.mReadPointer;
    std::string_view payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (mIsProcessingSnapshot) {
        if (mPendingSnapshotLocalPlayer) {
            getLogger().error("Replay snapshot {} contains more than one CreateLocalPlayer action", mReaderIndex);
            mReplayFailed = true;
            return;
        }
        mPendingSnapshotLocalPlayer = std::string(payload);
        return;
    }

    if (!applyGamePacket(MinecraftPacketIds::AddPlayer, payload, true)) mReplayFailed = true;
}

bool ReplaySession::sendRecordedTickPacket() {
    if (!mActive || !mWorldReady || mIsPaused) return false;

    return advanceReplayTick(true);
}

bool ReplaySession::hasPendingReplayReaderBoundary() const {
    return mReaderIndex < mReaders.size() && !mReaders[mReaderIndex]->hasRemainingActions();
}

bool ReplaySession::nextReaderForcesSnapshot() const {
    if (mReaderIndex + 1 >= mReaders.size()) return false;
    auto chunkMeta = mMeta.chunks.begin();
    std::advance(chunkMeta, static_cast<std::ptrdiff_t>(mReaderIndex + 1));
    return chunkMeta->second.forcePlaySnapshot;
}

void ReplaySession::compactPendingChunkInjectionQueue() {
    if (!mChunkInjectionPlanPrepared) return;

    if (mPendingLevelChunkCursor > 0) {
        auto const eraseCount = std::min(mPendingLevelChunkCursor, mPendingLevelChunkIndices.size());
        mPendingLevelChunkIndices.erase(
            mPendingLevelChunkIndices.begin(),
            mPendingLevelChunkIndices.begin() + static_cast<std::ptrdiff_t>(eraseCount)
        );
        mPendingLevelChunkCursor = 0;
    }

    std::vector<int> remainingSubChunkIndices;
    remainingSubChunkIndices.reserve(mPendingSubChunkPackets.size());
    for (auto const& pending : mPendingSubChunkPackets) {
        if (!pending.injected && pending.index >= 0) {
            remainingSubChunkIndices.push_back(pending.index);
        }
    }
    if (!remainingSubChunkIndices.empty()) {
        remainingSubChunkIndices
            .insert(remainingSubChunkIndices.end(), mPendingSubChunkIndices.begin(), mPendingSubChunkIndices.end());
        mPendingSubChunkIndices = std::move(remainingSubChunkIndices);
    }
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSubChunkCursor      = 0;
    mChunkInjectionPlanPrepared = false;
}

bool ReplaySession::advanceReplayReader(bool stopAtEnd) {
    ++mReaderIndex;
    if (mReaderIndex >= mReaders.size()) {
        if (stopAtEnd) {
            mIsPaused                = true;
            mPlaybackTickAccumulator = 0.0f;
            getLogger().debug("Replay finished and paused at tick {}", mCurrentTick);
        }
        return false;
    }

    auto chunkMeta = mMeta.chunks.begin();
    std::advance(chunkMeta, static_cast<std::ptrdiff_t>(mReaderIndex));
    if (chunkMeta->second.forcePlaySnapshot) {
        applySnapshot(*mReaders[mReaderIndex], false);
    } else {
        mReaders[mReaderIndex]->resetToStart();
        mChunkModChannels.clear();
        for (auto& entry : mReaders[mReaderIndex]->readSnapshotModChannelDict()) {
            uint16_t const id = entry.channelId;
            mChunkModChannels.insert_or_assign(id, std::move(entry));
        }
    }
    if (mReplayFailed) throw std::runtime_error("Unable to apply a replay action");
    return true;
}

bool ReplaySession::advanceReplayTick(bool stopAtEnd) {
    if (!mActive || !mWorldReady) return false;

    int const startingTick = mCurrentTick;
    while (mActive && mCurrentTick == startingTick) {
        if (mReaderIndex >= mReaders.size()) {
            if (stopAtEnd) {
                mIsPaused                = true;
                mPlaybackTickAccumulator = 0.0f;
                getLogger().debug("Replay finished and paused at tick {}", mCurrentTick);
            }
            return false;
        }

        auto& reader = mReaders[mReaderIndex];
        if (!reader->handleNextAction(*this)) {
            if (nextReaderForcesSnapshot()
                && (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)
                && !ensureReplayScreenClosedForMutation("snapshot")) {
                return true;
            }
            return advanceReplayReader(stopAtEnd);
        }

        if (mPendingReplayDimension) return true;
        // The rest of the tick resumes from the same action once the batch an entity needs has landed.
        if (mSeekTickInterrupted) return true;

        if (mReplayFailed) throw std::runtime_error("Unable to apply a replay action");
    }
    if (mActive && mReplayPlayer) {
        auto&      level       = mReplayPlayer->getLevel();
        bool const bulkCatchUp = isInSeekBulkCatchUp();
        if (!mHeldItemUse.empty()) mHeldItemUse.clear();
        for (auto const& id : mRecordedPlayerIds) {
            auto* actor = level.fetchEntity(id, false);
            if (!actor || !actor->isPlayer()) continue;
            tickReplayItemUse(*actor);
            if (bulkCatchUp) continue;
            if (auto inUse = actor->getEntityContext().tryGetComponent<ItemInUseComponent>()) {
                int const duration = inUse->mDuration;
                mHeldItemUse[id]   = {static_cast<void const*>(inUse->mItem.get().get()), duration};
            }
        }
    }
    return true;
}

// The native pause flag stops animation and particle updates; the replay drives entity state itself.
void ReplaySession::syncLevelSimPause(bool freeze) {
    if (mLevelSimFrozen == freeze || !mReplayPlayer) return;
    mReplayPlayer->getLevel().setSimPaused(freeze);
    mLevelSimFrozen = freeze;
}

// The native pause flag leaves item-use ticking alone, which runs the use animation on between replay ticks.
void ReplaySession::holdItemUseBetweenTicks() {
    if (!mReplayPlayer) return;
    auto& level = mReplayPlayer->getLevel();
    for (auto const& id : mRecordedPlayerIds) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor || !actor->isPlayer()) continue;
        auto inUse = actor->getEntityContext().tryGetComponent<ItemInUseComponent>();
        if (!inUse) {
            mHeldItemUse.erase(id);
            continue;
        }
        int&        duration = inUse->mDuration;
        void const* item     = static_cast<void const*>(inUse->mItem.get().get());
        auto const  held     = mHeldItemUse.find(id);
        // A new item or a snapshot-reloaded use has no tick to hold yet; take its current state as the baseline.
        if (held == mHeldItemUse.end() || held->second.item != item || duration > held->second.duration) {
            mHeldItemUse[id] = {item, duration};
            continue;
        }
        if (duration < held->second.duration) duration = held->second.duration;
    }
}

void ReplaySession::handleLevelChunkCached(int index) {
    if (index < 0 || static_cast<size_t>(index) >= mChunkPackets.size()) {
        mReplayFailed = true;
        return;
    }
    if (deferSeekChunk(index, true)) return;
    if (!mChunkInjectionPending) {
        mChunkInjectionTicks     = 0;
        mChunkInjectionIdleTicks = 0;
        mCenterChunksReady       = false;
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
        mTimelineChunksStreaming = canStreamTimelineChunks();
    } else {
        compactPendingChunkInjectionQueue();
    }
    if (mTimelineChunksStreaming) trackStreamingChunk(index, true);
    mPendingLevelChunkIndices.emplace_back(index);
    mChunkInjectionPending      = true;
    mChunkInjectionPlanPrepared = false;
}

void ReplaySession::handleSubChunkCached(int index) {
    if (index < 0 || static_cast<size_t>(index) >= mChunkPackets.size()) {
        mReplayFailed = true;
        return;
    }
    if (deferSeekChunk(index, false)) return;
    if (!mChunkInjectionPending) {
        mChunkInjectionTicks     = 0;
        mChunkInjectionIdleTicks = 0;
        mCenterChunksReady       = false;
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
        mTimelineChunksStreaming = canStreamTimelineChunks();
    } else {
        compactPendingChunkInjectionQueue();
    }
    if (mTimelineChunksStreaming) trackStreamingChunk(index, false);
    mPendingSubChunkIndices.emplace_back(index);
    mChunkInjectionPending      = true;
    mChunkInjectionPlanPrepared = false;
}

// Each timeline batch stops catch-up until the client finishes loading it, and a seek crosses many batches that
// re-send the same columns. Held back, they load as one batch with only the latest data per column.
bool ReplaySession::seekChunkDeferralOpen() const {
    if (mSeekTargetTick < 0 || mExportSeekRequested || mIsProcessingSnapshot || mApplyingChunkSnapshot
        || mPendingReplayDimension) {
        return false;
    }
    // A batch already loading is left to finish; holding starts again once it lands.
    return mSeekChunksDeferred || !mChunkInjectionPending;
}

bool ReplaySession::deferSeekChunk(int index, bool levelChunk) {
    // A deferral cannot outlive the conditions that close it, or the held data would land over newer packets.
    if (mSeekChunksDeferred
        && (mExportSeekRequested || mIsProcessingSnapshot || mApplyingChunkSnapshot || mPendingReplayDimension)) {
        flushSeekChunks();
        if (mReplayFailed) return false;
    }
    if (!seekChunkDeferralOpen()) return false;
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return false;

    auto const* meta = getOrDecodeChunkPacketMeta(index, levelChunk);
    // The normal path reports packets that do not decode.
    if (!meta) return false;

    auto const sequence = ++mSeekDeferredSequence;
    if (levelChunk) {
        bool const     skipped = meta->cacheEnabled || meta->dimensionId != replayDimension->getDimensionId();
        ChunkPos const pos     = meta->pos;
        mSeekDeferredLevelChunkPackets.push_back(SeekDeferredLevelChunk{index, sequence, pos, skipped});
        if (!skipped) {
            mSeekLatestLevelChunks.insert_or_assign(pos, sequence);
            if (!meta->clientNeedsToRequestSubchunks) {
                mSeekLatestBlockLevelChunks.insert_or_assign(pos, sequence);
            }
        }
    } else {
        bool const           skipped = meta->cacheEnabled || meta->dimensionId != replayDimension->getDimensionId();
        SeekDeferredSubChunk deferred{index, sequence, skipped, {}};
        if (!skipped) {
            deferred.entries.reserve(meta->subChunkEntries.size());
            for (auto const& entry : meta->subChunkEntries) {
                deferred.entries.push_back(SeekDeferredSubChunkEntry{entry.column, entry.subChunk, entry.successful});
                if (entry.successful) mSeekLatestSubChunks[entry.column].insert_or_assign(entry.subChunk, sequence);
            }
        }
        mSeekDeferredSubChunkPackets.push_back(std::move(deferred));
    }
    mSeekChunksDeferred = true;
    return true;
}

// A block update for a held column would land under the older chunk data, so it waits for that data.
bool ReplaySession::holdSeekBlockPacket(Packet const& packet, std::string_view payload) {
    std::optional<BlockPos> target;
    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        target = *static_cast<UpdateBlockPacket const&>(packet).mPos;
        break;
    case MinecraftPacketIds::UpdateBlockSynced:
        target = *static_cast<UpdateBlockSyncedPacket const&>(packet).mPos;
        break;
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        // The entries carry block positions of one sub chunk; the header position is not guaranteed to be one.
        auto const& subChunk = static_cast<UpdateSubChunkBlocksPacket const&>(packet);
        auto const& changed  = *subChunk.mBlocksChanged;
        if (!changed.mStandards->empty()) target = *changed.mStandards->front().mPos;
        else if (!changed.mExtras->empty()) target = *changed.mExtras->front().mPos;
        else target = *subChunk.mSubChunkBlockPosition;
        break;
    }
    case MinecraftPacketIds::BlockActorData:
        target = *static_cast<BlockActorDataPacket const&>(packet).mPos;
        break;
    case MinecraftPacketIds::TileEvent:
        target = *static_cast<BlockEventPacket const&>(packet).mPos;
        break;
    default:
        break;
    }
    if (!target) return false;

    ChunkPos const column{target->x >> 4, target->z >> 4};
    int const      y    = target->y >> 4;
    bool           held = mSeekLatestLevelChunks.contains(column);
    if (!held) {
        auto const subChunks = mSeekLatestSubChunks.find(column);
        held                 = subChunks != mSeekLatestSubChunks.end() && subChunks->second.contains(y);
    }
    if (!held) return false;

    // A dropped update still leaves the column changed since the snapshot that a later seek may reuse.
    invalidateSnapshotColumns(packet);
    mSeekHeldBlockPackets.push_back(
        SeekHeldBlockPacket{packet.getId(), std::string(payload), column, y, ++mSeekDeferredSequence}
    );
    return true;
}

bool ReplaySession::canStreamTimelineChunks() const {
    return !mIsProcessingSnapshot && !mApplyingChunkSnapshot && mSeekTargetTick < 0 && !mExportSeekRequested
        && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && !mPendingReplayDimension
        && !mDimensionEntryChunks;
}

// Records the places a streaming batch rewrites, the same way a seek records the chunks it holds back.
void ReplaySession::trackStreamingChunk(int index, bool levelChunk) {
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return;
    auto const* meta = getOrDecodeChunkPacketMeta(index, levelChunk);
    if (!meta || meta->cacheEnabled || meta->dimensionId != replayDimension->getDimensionId()) return;

    auto const sequence = ++mSeekDeferredSequence;
    if (levelChunk) {
        mSeekLatestLevelChunks.insert_or_assign(meta->pos, sequence);
        if (!meta->clientNeedsToRequestSubchunks) mSeekLatestBlockLevelChunks.insert_or_assign(meta->pos, sequence);
        return;
    }
    for (auto const& entry : meta->subChunkEntries) {
        if (entry.successful) mSeekLatestSubChunks[entry.column].insert_or_assign(entry.subChunk, sequence);
    }
}

// The recording sends a column before the entities in it. A column still queued in the streaming batch goes to the
// client ahead of the entity, as it did when recorded, instead of stopping playback until the batch lands.
bool ReplaySession::injectStreamingLevelChunk(ChunkPos const& column) {
    if (!mSeekLatestLevelChunks.contains(column)) return true;
    if (!ensureChunkInjectionPlan()) return false;

    auto const queuedBegin = mPendingLevelChunkIndices.begin() + static_cast<std::ptrdiff_t>(mPendingLevelChunkCursor);
    auto const queued      = std::find_if(queuedBegin, mPendingLevelChunkIndices.end(), [&](int index) {
        auto const* meta = getOrDecodeChunkPacketMeta(index, true);
        return meta && meta->pos == column;
    });
    if (queued == mPendingLevelChunkIndices.end()) return true;
    std::rotate(queuedBegin, queued, queued + 1);

    int const index  = mPendingLevelChunkIndices[mPendingLevelChunkCursor];
    bool      direct = mDirectLevelChunkIndices.contains(index);
    if (direct && !applyRequestModeLevelChunkDirect(mChunkPackets[static_cast<size_t>(index)])) {
        getLogger().debug("Direct replay LevelChunk update unavailable; using native loading");
        mDirectLevelChunkIndices.erase(index);
        direct = false;
    }
    if (!direct && !injectChunkPacket(mChunkPackets[static_cast<size_t>(index)], MinecraftPacketIds::FullChunkData)) {
        getLogger().error("Unable to inject replay LevelChunk at ({}, {}) ahead of its entity", column.x, column.z);
        mReplayFailed = true;
        return false;
    }
    ++mPendingLevelChunkCursor;
    return true;
}

// Held updates already covered by later data for their place are dropped; the rest apply in recorded order.
void ReplaySession::queueHeldBlockPacketsForRelease() {
    for (auto& held : mSeekHeldBlockPackets) {
        auto const blockLevelChunk = mSeekLatestBlockLevelChunks.find(held.column);
        if (blockLevelChunk != mSeekLatestBlockLevelChunks.end() && blockLevelChunk->second > held.sequence) continue;
        auto const subChunks = mSeekLatestSubChunks.find(held.column);
        if (subChunks != mSeekLatestSubChunks.end()) {
            auto const latest = subChunks->second.find(held.subChunk);
            if (latest != subChunks->second.end() && latest->second > held.sequence) continue;
        }
        mSeekReleasedPackets.push_back(SeekReleasedPacket{held.id, std::move(held.payload), false});
    }
}

void ReplaySession::flushSeekChunks() {
    if (!mSeekChunksDeferred) return;

    // Data older than a later packet for the same place is what the client would have overwritten anyway.
    auto const levelChunkAfter = [this](ChunkPos const& column, uint64_t sequence) {
        auto const latest = mSeekLatestLevelChunks.find(column);
        return latest != mSeekLatestLevelChunks.end() && latest->second > sequence;
    };
    auto const blockLevelChunkAfter = [this](ChunkPos const& column, uint64_t sequence) {
        auto const latest = mSeekLatestBlockLevelChunks.find(column);
        return latest != mSeekLatestBlockLevelChunks.end() && latest->second > sequence;
    };
    auto const subChunkAfter = [this](ChunkPos const& column, int y, uint64_t sequence) {
        auto const subChunks = mSeekLatestSubChunks.find(column);
        if (subChunks == mSeekLatestSubChunks.end()) return false;
        auto const latest = subChunks->second.find(y);
        return latest != subChunks->second.end() && latest->second > sequence;
    };

    std::vector<int> levelIndices;
    levelIndices.reserve(mSeekDeferredLevelChunkPackets.size());
    for (auto const& deferred : mSeekDeferredLevelChunkPackets) {
        if (!deferred.passthrough && levelChunkAfter(deferred.pos, deferred.sequence)) continue;
        levelIndices.push_back(deferred.index);
    }

    std::vector<int> subIndices;
    subIndices.reserve(mSeekDeferredSubChunkPackets.size());
    for (auto const& deferred : mSeekDeferredSubChunkPackets) {
        if (deferred.passthrough) {
            subIndices.push_back(deferred.index);
            continue;
        }
        // Most packets are either fully current or fully replaced, so only a partial overlap is decoded again.
        size_t successful = 0;
        size_t superseded = 0;
        for (auto const& place : deferred.entries) {
            if (!place.successful) continue;
            ++successful;
            if (blockLevelChunkAfter(place.column, deferred.sequence)
                || subChunkAfter(place.column, place.subChunk, deferred.sequence)) {
                ++superseded;
            }
        }
        if (superseded == 0 && successful > 0) {
            subIndices.push_back(deferred.index);
            continue;
        }
        if (superseded == successful) continue;
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
        if (!packet) {
            mReplayFailed = true;
            return;
        }
        ReadOnlyBinaryStream stream(mChunkPackets[static_cast<size_t>(deferred.index)], false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            mReplayFailed = true;
            return;
        }
        auto& subChunk = static_cast<SubChunkPacket&>(*packet);
        auto& entries  = *subChunk.mSubChunkData;
        if (entries.size() != deferred.entries.size()) {
            mReplayFailed = true;
            return;
        }
        std::vector<SubChunkPacket::SubChunkPacketData> kept;
        kept.reserve(entries.size() - superseded);
        for (size_t i = 0; i < entries.size(); ++i) {
            auto const& place = deferred.entries[i];
            if (place.successful
                && (blockLevelChunkAfter(place.column, deferred.sequence)
                    || subChunkAfter(place.column, place.subChunk, deferred.sequence))) {
                continue;
            }
            kept.push_back(entries[i]);
        }
        entries = std::move(kept);
        PlaybackBuffer filtered;
        subChunk.write(filtered);
        subIndices.push_back(cacheInlineChunkPacket(MinecraftPacketIds::SubChunkPacket, std::move(filtered.mBuffer)));
    }

    queueHeldBlockPacketsForRelease();

    mSeekChunksDeferred = false;
    mSeekDeferredLevelChunkPackets.clear();
    mSeekDeferredSubChunkPackets.clear();
    mSeekLatestLevelChunks.clear();
    mSeekLatestBlockLevelChunks.clear();
    mSeekLatestSubChunks.clear();
    mSeekHeldBlockPackets.clear();

    if (levelIndices.empty() && subIndices.empty()) {
        if (!releaseSeekPackets()) mReplayFailed = true;
        return;
    }
    if (!mChunkInjectionPending) {
        mChunkInjectionTicks     = 0;
        mChunkInjectionIdleTicks = 0;
        mCenterChunksReady       = false;
        mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    } else {
        compactPendingChunkInjectionQueue();
    }
    // The plan lets a later index win per column, and anything already queued arrived after these were held.
    mPendingLevelChunkIndices.insert(mPendingLevelChunkIndices.begin(), levelIndices.begin(), levelIndices.end());
    mPendingSubChunkIndices.insert(mPendingSubChunkIndices.begin(), subIndices.begin(), subIndices.end());
    mSeekFlushedBatch           = true;
    mChunkInjectionPending      = true;
    mChunkInjectionPlanPrepared = false;
}

bool ReplaySession::releaseSeekPackets() {
    mSeekTickResuming    = mSeekTickInterrupted;
    mSeekTickInterrupted = false;
    auto packets         = std::move(mSeekReleasedPackets);
    mSeekReleasedPackets.clear();
    for (auto const& packet : packets) {
        if (!applyGamePacket(packet.id, packet.payload, packet.recordedLocalPlayer)) return false;
    }
    return true;
}

void ReplaySession::clearSeekChunkDeferral() {
    mSeekChunksDeferred   = false;
    mSeekDeferredSequence = 0;
    mSeekDeferredLevelChunkPackets.clear();
    mSeekDeferredSubChunkPackets.clear();
    mSeekLatestLevelChunks.clear();
    mSeekLatestBlockLevelChunks.clear();
    mSeekLatestSubChunks.clear();
    mSeekHeldBlockPackets.clear();
    mSeekReleasedPackets.clear();
    mSeekTickInterrupted = false;
    mSeekTickResuming    = false;
    mSeekWindowEntered   = false;
    mSeekFlushedBatch    = false;
    mTimelineChunksStreaming = false;
}

int ReplaySession::cacheInlineChunkPacket(MinecraftPacketIds packetId, std::string payload) {
    auto& packetIndices =
        packetId == MinecraftPacketIds::FullChunkData ? mInlineLevelChunkPacketIndices : mInlineSubChunkPacketIndices;
    auto const hash    = std::hash<std::string_view>{}(payload);
    auto&      indices = packetIndices[hash];
    for (int index : indices) {
        if (index >= 0 && static_cast<size_t>(index) < mChunkPackets.size()
            && mChunkPackets[static_cast<size_t>(index)] == payload) {
            return index;
        }
    }

    auto const index = static_cast<int>(mChunkPackets.size());
    mChunkPackets.emplace_back(std::move(payload));
    indices.emplace_back(index);
    return index;
}

void ReplaySession::handleConfigurationPacket(PlaybackBuffer& data) {
    if (!mIsProcessingSnapshot) {
        throw std::runtime_error("Configuration packet appeared outside a replay snapshot");
    }

    auto const       packetIdValue = data.getVarInt().value();
    auto const       packetId      = static_cast<MinecraftPacketIds>(packetIdValue);
    auto const       remaining     = data.getWritePointer() - data.mReadPointer;
    std::string_view payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (mSkipCurrentSnapshotConfigPackets) {
        return;
    }

    // A newer recorder may classify as configuration a packet this build still treats as timeline; skip it.
    auto const semantics = describePacketLifecycle(packetId);
    if (!semantics.isConfiguration()) {
        if (mUnknownConfigurationPackets.insert(packetIdValue).second) {
            getLogger().warn(
                "Skipping configuration packet {} recorded with an unknown lifecycle ({} in this build)",
                packetIdValue,
                packetLifecycleName(semantics.lifecycle)
            );
        }
        return;
    }

    auto const applied = mAppliedConfigurationPackets.find(packetIdValue);
    if (!semantics.shouldReplayEverySnapshot() && applied != mAppliedConfigurationPackets.end()
        && applied->second == payload) {
        return;
    }

    if (semantics.lifecycle == PacketLifecycle::PreWorldHandshake) {
        mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::string(payload));
        return;
    }

    if (!applyGamePacket(packetId, payload)) {
        getLogger().error("Unable to apply replay configuration packet {}", packetIdValue);
        mReplayFailed = true;
        return;
    }
    mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::string(payload));
}

void ReplaySession::handleGamePacket(PlaybackBuffer& data) {

    auto const       packetId  = static_cast<MinecraftPacketIds>(data.getVarInt().value());
    auto const       remaining = data.getWritePointer() - data.mReadPointer;
    std::string_view payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (packetId == MinecraftPacketIds::FullChunkData || packetId == MinecraftPacketIds::SubChunkPacket) {
        int const index = cacheInlineChunkPacket(packetId, std::string(payload));
        if (packetId == MinecraftPacketIds::FullChunkData) handleLevelChunkCached(index);
        else handleSubChunkCached(index);
        return;
    }

    if (mIsProcessingSnapshot) {
        bool applyImmediately = packetId == MinecraftPacketIds::DimensionDataPacket
                             || packetId == MinecraftPacketIds::SetTime
                             || packetId == MinecraftPacketIds::GameRulesChanged;
        if (!applyImmediately && packetId == MinecraftPacketIds::LevelEvent) {
            ReadOnlyBinaryStream peek(payload, false);
            if (auto const eventId = peek.getVarInt()) {
                auto const event = static_cast<SharedTypes::Legacy::LevelEvent>(*eventId);
                applyImmediately = event == SharedTypes::Legacy::LevelEvent::StartRaining
                                || event == SharedTypes::Legacy::LevelEvent::StopRaining
                                || event == SharedTypes::Legacy::LevelEvent::StartThunderstorm
                                || event == SharedTypes::Legacy::LevelEvent::StopThunderstorm;
            }
        }
        if (applyImmediately) {
            if (!applyGamePacket(packetId, payload)) mReplayFailed = true;
            return;
        }
        mPendingSnapshotGamePackets.emplace_back(packetId, std::string(payload));
        return;
    }
    if (!applyGamePacket(packetId, payload)) mReplayFailed = true;
}

void ReplaySession::handleLocalCameraOffset(PlaybackBuffer& data) {
    float const                              x         = data.getFloat().value();
    float const                              y         = data.getFloat().value();
    float const                              z         = data.getFloat().value();
    float const                              fov       = data.getFloat().value();
    bool const                               hasView   = data.getBool().value();
    float const                              viewX     = data.getFloat().value();
    float const                              viewY     = data.getFloat().value();
    float const                              viewZ     = data.getFloat().value();
    float const                              viewYaw   = data.getFloat().value();
    float const                              viewPitch = data.getFloat().value();
    std::optional<visuals::EntityRenderPose> view;
    if (hasView)
        view = visuals::EntityRenderPose{
            {viewX, viewY, viewZ},
            viewPitch,
            viewYaw,
            viewYaw,
            viewYaw
        };
    visuals::queueReplaySubjectCameraOffset({x, y, z}, fov, view);
}
void ReplaySession::handleLocalViewSamples(PlaybackBuffer& data) {
    // The recorder writes at most 32; anything far larger is a corrupt stream.
    constexpr int MaxSamples = 1024;
    auto const    count      = data.getVarInt().value();
    if (count < 0 || count > MaxSamples) throw std::runtime_error("Local view sample count is out of range");
    if (isInSeekBulkCatchUp()) {
        for (int index = 0; index < count; ++index) {
            (void)data.getFloat().value();
            (void)data.getFloat().value();
            (void)data.getFloat().value();
        }
        return;
    }
    std::vector<visuals::LocalViewSample> samples;
    samples.reserve(static_cast<size_t>(count));
    for (int index = 0; index < count; ++index) {
        float const fraction = data.getFloat().value();
        float const pitch    = data.getFloat().value();
        float const yaw      = data.getFloat().value();
        samples.push_back({fraction, pitch, yaw});
    }

    if (!mRecordedLocalPlayerId || !mReplayPlayer) return;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false);
    // The observer is the free camera; its view is not the recording's.
    if (!actor || (!mIsPaused && actor == mReplayPlayer)) return;
    auto const renderKey = replayEntityRenderKey(actor->getLevel(), *mRecordedLocalPlayerId);
    if (!renderKey) return;
    visuals::queueReplayLocalViewSamples(*renderKey, std::move(samples));
}

void ReplaySession::handleMemorySound(PlaybackBuffer& data) {
    constexpr uint64 MaxMemorySoundNameLength = 65536;

    uint64_t const    contentHash          = data.getUnsignedInt64().value();
    std::string const soundName            = data.getString(MaxMemorySoundNameLength).value();
    bool const        is3D                 = data.getBool().value();
    float const       minDistance          = data.getFloat().value();
    float const       maxDistance          = data.getFloat().value();
    float const       volume               = data.getFloat().value();
    float const       pitch                = data.getFloat().value();
    bool const        useLegacyMaxDistance = data.getBool().value();
    bool const        isTTS                = data.getBool().value();
    (void)soundName;

    bool const pausedNonExport = isPaused() && mExportTimelinePhase != ReplayExportTimelinePhase::Continuous;
    if (isSeekPending() || mIsProcessingSnapshot || pausedNonExport || audio::preview::shouldDropNewSounds()) {
        return;
    }

    float      effectiveVolume             = volume;
    auto const compatCamera                = resolveEffectiveCompatCamera();
    bool const isFirstPersonRecorderFollow = compatCamera.firstPersonFollow && compatCamera.followedSubject.has_value()
                                          && mRecordedLocalPlayerId.has_value()
                                          && resolveReplaySubjectId(*compatCamera.followedSubject) == mRecordedLocalPlayerId;
    if (!isFirstPersonRecorderFollow && !is3D) {
        std::optional<Vec3> recorderPos;
        if (auto const sampleTime = getCameraRenderSampleTime()) {
            if (auto const anchor = sampleEntityAnchor(*sampleTime, "")) {
                recorderPos = Vec3{anchor->x, anchor->y, anchor->z};
            }
        }
        if (!recorderPos && mReplayPlayer && mRecordedLocalPlayerId) {
            if (auto* recordedActor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
                recorderPos = recordedActor->getPosition();
            }
        }
        std::optional<Vec3> cameraPos;
        if (auto const cam = editor::graphics::currentRendererCameraState()) {
            cameraPos = Vec3{cam->x, cam->y, cam->z};
        } else if (mReplayPlayer) {
            cameraPos = mReplayPlayer->getPosition();
        }
        float distanceToRecorder = -1.0f;
        if (recorderPos && cameraPos) {
            float const dx     = cameraPos->x - recorderPos->x;
            float const dy     = cameraPos->y - recorderPos->y;
            float const dz     = cameraPos->z - recorderPos->z;
            distanceToRecorder = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        effectiveVolume = audio::computeMemorySoundVolume(
            volume,
            isFirstPersonRecorderFollow,
            is3D,
            minDistance,
            maxDistance,
            distanceToRecorder
        );
        if (effectiveVolume < 0.005f) return;
    }

    auto it = mMemorySoundCache.find(contentHash);
    if (it == mMemorySoundCache.end()) {
        std::shared_ptr<std::string> loaded;
        if (!mReplayFilePath.empty()) {
            auto const archivePath = mReplayFilePath.string();
            int        errorCode   = 0;
            if (auto* rawArchive = zip_open(archivePath.c_str(), ZIP_RDONLY, &errorCode)) {
                std::unique_ptr<zip_t, decltype(&zip_close)> archive(rawArchive, &zip_close);
                auto const entryName = std::format("sounds/{:016x}.bin", contentHash);
                if (auto dataBytes = readArchiveEntry(archive.get(), entryName); dataBytes && !dataBytes->empty()) {
                    loaded = std::make_shared<std::string>(std::move(*dataBytes));
                }
            }
        }
        it = mMemorySoundCache.emplace(contentHash, std::move(loaded)).first;
    }

    auto const& clip = it->second;
    if (!clip || clip->empty()) return;

    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto const soundEngine = client->getSoundEngine().get();
    if (!soundEngine) return;

    uint8_t const slot  = mMemorySoundSlot;
    mMemorySoundSlot    = static_cast<uint8_t>((mMemorySoundSlot + 1) & 7);
    auto const    alias = std::format("playback_mem/{:016x}#{}", contentHash, slot);

    audio::MemorySoundReplayScope const replayScope;
    (void)soundEngine->playFromMemory(
        Core::Path(alias),
        clip->data(),
        static_cast<uint64>(clip->size()),
        is3D,
        minDistance,
        maxDistance,
        effectiveVolume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

void ReplaySession::handleModChannelDict(PlaybackBuffer& data) {
    uint64_t const writePos = data.getWritePointer();
    if (data.mReadPointer > writePos || writePos > data.mView.size()) {
        data.mReadPointer = writePos;
        return;
    }
    std::span<uint8_t const> const slice{
        reinterpret_cast<uint8_t const*>(data.mView.data() + data.mReadPointer),
        static_cast<size_t>(writePos - data.mReadPointer)
    };
    size_t offset     = 0;
    auto   entries    = integration::readModChannelDict(slice, offset);
    data.mReadPointer = writePos;
    if (!entries || offset != slice.size()) {
        getLogger().debug("Ignoring malformed ModChannelDict action ({} bytes)", slice.size());
        return;
    }
    for (auto& entry : *entries) {
        uint16_t const id = entry.channelId;
        mChunkModChannels.insert_or_assign(id, std::move(entry));
    }
}

void ReplaySession::handleModStateBaseline(PlaybackBuffer& data) {
    uint64_t const writePos = data.getWritePointer();
    if (data.mReadPointer > writePos || writePos > data.mView.size()) {
        data.mReadPointer = writePos;
        return;
    }
    std::span<uint8_t const> const slice{
        reinterpret_cast<uint8_t const*>(data.mView.data() + data.mReadPointer),
        static_cast<size_t>(writePos - data.mReadPointer)
    };
    size_t offset     = 0;
    auto   entries    = integration::readModStateBaseline(slice, offset);
    data.mReadPointer = writePos;
    if (!entries || offset != slice.size()) {
        getLogger().debug("Ignoring malformed ModStateBaseline action ({} bytes)", slice.size());
        return;
    }

    uint32_t const flags = PLAYBACK_RECORD_BASELINE | (isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : 0u);
    int64_t const  liveRecordedPlayerId = getRecordedPlayerRuntimeId();
    int64_t const  localActorId =
        liveRecordedPlayerId != 0 ? liveRecordedPlayerId : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
    auto& registry = integration::ModDataRegistry::instance();
    for (auto const& entry : *entries) {
        auto const it = mChunkModChannels.find(entry.channelId);
        if (it == mChunkModChannels.end()) continue;
        auto const&   channel = it->second;
        int64_t const actorId = entry.isLocalPlayer ? localActorId : entry.actorRuntimeId;
        registry.deliverModRecord(
            channel.name,
            channel.kind,
            channel.version,
            static_cast<int64_t>(mCurrentTick),
            actorId,
            flags,
            entry.payload
        );
    }
}

void ReplaySession::handleModData(PlaybackBuffer& data) {
    uint64_t const writePos = data.getWritePointer();
    if (data.mReadPointer > writePos || writePos > data.mView.size()) {
        data.mReadPointer = writePos;
        return;
    }
    std::span<uint8_t const> const slice{
        reinterpret_cast<uint8_t const*>(data.mView.data() + data.mReadPointer),
        static_cast<size_t>(writePos - data.mReadPointer)
    };
    size_t offset     = 0;
    auto   entry      = integration::readModData(slice, offset);
    data.mReadPointer = writePos;
    if (!entry || offset != slice.size()) {
        getLogger().debug("Ignoring malformed ModData action ({} bytes)", slice.size());
        return;
    }

    auto const it = mChunkModChannels.find(entry->channelId);
    if (it == mChunkModChannels.end()) return;
    auto const& channel = it->second;
    int64_t     actorId = entry->actorRuntimeId;
    if (entry->isLocalPlayer) {
        int64_t const liveRecordedPlayerId = getRecordedPlayerRuntimeId();
        actorId = liveRecordedPlayerId != 0 ? liveRecordedPlayerId
                                            : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
    }
    uint32_t const flags = isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : PLAYBACK_RECORD_NONE;
    integration::ModDataRegistry::instance().deliverModRecord(
        channel.name,
        channel.kind,
        channel.version,
        static_cast<int64_t>(mCurrentTick),
        actorId,
        flags,
        entry->payload
    );
}


void ReplaySession::handleMoveEntities(PlaybackBuffer& data) {

    auto dispatchMovementPacket = [this](std::shared_ptr<Packet>& packet) {
        if (!packet || !mNetworkHandler || !packet->mHandler) {
            mReplayFailed = true;
            return false;
        }
        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
        return true;
    };

    bool const observerIsFree = !mIsPaused;
    bool const bulkCatchUp    = isInSeekBulkCatchUp();

    auto const markerOrCount = data.getVarInt().value();
    if (markerOrCount == 0) {
        auto const count = data.getVarInt().value();
        if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

        if (bulkCatchUp) {
            for (int index = 0; index < count; ++index) {
                ActorUniqueID const id{data.getVarInt64().value()};
                Vec3 const          position{data.getFloat().value(), data.getFloat().value(), data.getFloat().value()};
                Vec2 const          rotation{data.getFloat().value(), data.getFloat().value()};
                float const         headYaw  = data.getFloat().value();
                float const         bodyYaw  = data.getFloat().value();
                bool const          onGround = data.getBool().value();
                if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
                mDeferredSeekEntityMoves.insert_or_assign(
                    id,
                    DeferredSeekEntityMove{position, rotation, headYaw, bodyYaw, onGround, false, false, false}
                );
                mSeekBulkCatchUpDirty = true;
            }
            return;
        }

        bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
        for (int index = 0; index < count; ++index) {
            ActorUniqueID const id{data.getVarInt64().value()};
            Vec3 const          position{data.getFloat().value(), data.getFloat().value(), data.getFloat().value()};
            Vec2 const          rotation{data.getFloat().value(), data.getFloat().value()};
            float const         headYaw  = data.getFloat().value();
            float const         bodyYaw  = data.getFloat().value();
            bool const          onGround = data.getBool().value();

            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            auto* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
            if (!actor) continue;
            // The observer is the free camera; skip its recorded movement.
            if (observerIsFree && actor == mReplayPlayer) {
                continue;
            }

            auto const previousPose = replayRenderPose(*actor);
            auto const renderKey    = replayEntityRenderKey(actor->getLevel(), id);
            auto const currentPose  = visuals::EntityRenderPose{
                replayRenderPosition(position),
                rotation.x,
                rotation.y,
                headYaw,
                bodyYaw,
            };

            if (renderKey) {
                mEntityRenderKeys.insert_or_assign(id, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
            }

            if (actor->getVehicle() != nullptr) {
                applyReplayRidingMovement(
                    *actor,
                    position,
                    rotation,
                    headYaw,
                    bodyYaw,
                    onGround,
                    snapMovement,
                    mCurrentTick,
                    renderKey
                );
                continue;
            }

            std::shared_ptr<Packet> packet;
            if (actor->isPlayer()) {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
                if (packet) {
                    auto& move          = static_cast<MovePlayerPacket&>(*packet);
                    move.mPlayerID      = actor->getRuntimeID();
                    move.mPos           = position;
                    move.mRot           = rotation;
                    move.mYHeadRot      = headYaw;
                    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                    move.mTeleportData  = MovePlayerTeleportData{0, -1};
                    move.mOnGround      = onGround;
                }
            } else {
                auto quantizeRotation = [](float degrees) {
                    return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f));
                };

                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                if (packet) {
                    auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                    move.mRuntimeId    = actor->getRuntimeID();
                    move.mHeader->mRaw = static_cast<uchar>((onGround ? 1 : 0) | 2);
                    move.mPos          = position;
                    move.mRotX         = quantizeRotation(rotation.x);
                    move.mRotY         = quantizeRotation(rotation.y);
                    move.mRotYHead     = quantizeRotation(headYaw);
                    move.mRotYBody     = quantizeRotation(bodyYaw);
                }
            }

            if (!dispatchMovementPacket(packet)) return;

            pinReplayEntityHeadRotation(*actor, headYaw, bodyYaw);
            if (snapMovement) {
                cancelNativeMovementInterpolation(*actor, position, rotation, headYaw);
                if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
            } else {
                applyReplayEntityMovement(
                    *actor,
                    position,
                    previousPose,
                    rotation,
                    headYaw,
                    onGround,
                    mCurrentTick,
                    renderKey
                );
            }
        }
        return;
    }

    auto const count = markerOrCount;
    if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

    if (bulkCatchUp) {
        for (int index = 0; index < count; ++index) {
            ActorUniqueID const id{data.getVarInt64().value()};
            bool const          isPlayer = data.getBool().value();
            auto const          x        = data.getFloat().value();
            auto const          y        = data.getFloat().value();
            auto const          z        = data.getFloat().value();
            Vec3 const          targetPosition{x, y, z};
            if (isPlayer) {
                auto const pitch    = data.getFloat().value();
                auto const yaw      = data.getFloat().value();
                auto const headYaw  = data.getFloat().value();
                bool const onGround = data.getBool().value();
                if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
                mDeferredSeekEntityMoves.insert_or_assign(
                    id,
                    DeferredSeekEntityMove{
                        targetPosition,
                        Vec2{pitch, yaw},
                        headYaw,
                        yaw,
                        onGround,
                        false,
                        true,
                        false
                }
                );
                mSeekBulkCatchUpDirty = true;
            } else {
                auto const header   = data.getByte().value();
                auto const rotX     = data.getByte().value();
                auto const rotY     = data.getByte().value();
                auto const headRotY = data.getByte().value();
                auto const bodyRotY = data.getByte().value();
                bool const onGround = (header & 1) != 0;
                if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
                mDeferredSeekEntityMoves.insert_or_assign(
                    id,
                    DeferredSeekEntityMove{
                        targetPosition,
                        Vec2{decodeRotationByte(rotX), decodeRotationByte(rotY)},
                        decodeRotationByte(headRotY),
                        decodeRotationByte(bodyRotY),
                        onGround,
                        true,
                        false,
                        true,
                        header,
                        rotX,
                        rotY,
                        headRotY,
                        bodyRotY
                }
                );
                mSeekBulkCatchUpDirty = true;
            }
        }
        return;
    }

    bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
    for (int index = 0; index < count; ++index) {
        ActorUniqueID const id{data.getVarInt64().value()};
        bool const          isPlayer = data.getBool().value();
        auto const          x        = data.getFloat().value();
        auto const          y        = data.getFloat().value();
        auto const          z        = data.getFloat().value();

        Vec3 const                              targetPosition{x, y, z};
        visuals::EntityRenderPose               previousPose{};
        visuals::EntityRenderPose               currentPose{};
        std::optional<visuals::EntityRenderKey> renderKey;
        std::shared_ptr<Packet>                 packet;
        Actor*                                  actor{};
        bool                                    onGround = false;
        if (isPlayer) {
            auto const pitch   = data.getFloat().value();
            auto const yaw     = data.getFloat().value();
            auto const headYaw = data.getFloat().value();
            onGround           = data.getBool().value();

            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            actor = mReplayPlayer->getLevel().fetchEntity(id, false);
            if (!actor || !actor->isPlayer()) continue;
            // The observer is the free camera; skip its recorded movement.
            if (observerIsFree && actor == mReplayPlayer) {
                continue;
            }

            previousPose = replayRenderPose(*actor);
            renderKey    = replayEntityRenderKey(actor->getLevel(), id);
            Vec2 const rotation{pitch, yaw};
            currentPose = {
                replayRenderPosition(targetPosition),
                pitch,
                yaw,
                headYaw,
                yaw,
            };

            if (actor->getVehicle() == nullptr) {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
                if (!packet) {
                    mReplayFailed = true;
                    return;
                }
                auto& move          = static_cast<MovePlayerPacket&>(*packet);
                move.mPlayerID      = actor->getRuntimeID();
                move.mPos           = targetPosition;
                move.mRot           = rotation;
                move.mYHeadRot      = headYaw;
                move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                move.mTeleportData  = MovePlayerTeleportData{0, -1};
                move.mOnGround      = onGround;
            }
        } else {
            auto const header   = data.getByte().value();
            auto const rotX     = data.getByte().value();
            auto const rotY     = data.getByte().value();
            auto const headRotY = data.getByte().value();
            auto const bodyRotY = data.getByte().value();
            onGround            = (header & 1) != 0;

            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            actor = mReplayPlayer->getLevel().fetchEntity(id, false);
            if (!actor || actor->isPlayer()) continue;

            previousPose = replayRenderPose(*actor);
            renderKey    = replayEntityRenderKey(actor->getLevel(), id);
            Vec2 const rotation{decodeRotationByte(rotX), decodeRotationByte(rotY)};
            currentPose = {
                replayRenderPosition(targetPosition),
                rotation.x,
                rotation.y,
                decodeRotationByte(headRotY),
                decodeRotationByte(bodyRotY),
            };

            if (actor->getVehicle() == nullptr) {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                if (!packet) {
                    mReplayFailed = true;
                    return;
                }
                auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                move.mRuntimeId    = actor->getRuntimeID();
                move.mHeader->mRaw = static_cast<uchar>(header | 2);
                move.mPos          = targetPosition;
                move.mRotX         = static_cast<schar>(rotX);
                move.mRotY         = static_cast<schar>(rotY);
                move.mRotYHead     = static_cast<schar>(headRotY);
                move.mRotYBody     = static_cast<schar>(bodyRotY);
            }
        }

        if (actor && actor->getVehicle() != nullptr) {
            if (renderKey) {
                mEntityRenderKeys.insert_or_assign(id, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
            }
            applyReplayRidingMovement(
                *actor,
                targetPosition,
                Vec2{currentPose.pitch, currentPose.yaw},
                currentPose.headYaw,
                currentPose.bodyYaw,
                onGround,
                snapMovement,
                mCurrentTick,
                renderKey
            );
            continue;
        }

        if (!dispatchMovementPacket(packet)) return;
        if (renderKey) {
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
        }
        if (actor) {
            Vec2 const rotation{currentPose.pitch, currentPose.yaw};
            pinReplayEntityHeadRotation(*actor, currentPose.headYaw, currentPose.bodyYaw);
            if (snapMovement) {
                cancelNativeMovementInterpolation(*actor, targetPosition, rotation, currentPose.headYaw);
                if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
            } else {
                applyReplayEntityMovement(
                    *actor,
                    targetPosition,
                    previousPose,
                    rotation,
                    currentPose.headYaw,
                    onGround,
                    mCurrentTick,
                    renderKey
                );
            }
        }
    }
}

bool ReplaySession::applyPendingSnapshotLocalPlayer() {
    if (!mPendingSnapshotLocalPlayer) {
        getLogger().error("Replay snapshot {} has no pending local player to create", mReaderIndex);
        return false;
    }

    auto payload = std::move(*mPendingSnapshotLocalPlayer);
    mPendingSnapshotLocalPlayer.reset();
    if (!applyGamePacket(MinecraftPacketIds::AddPlayer, payload, true)) {
        getLogger().error("Unable to apply the CreateLocalPlayer action for replay snapshot {}", mReaderIndex);
        return false;
    }
    return true;
}

bool ReplaySession::dispatchUiPacket(std::shared_ptr<Packet> packet) {
    if (!packet || !mNetworkHandler || !packet->mHandler) return false;
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    return true;
}

bool ReplaySession::hasPoppableReplayScreenOpen() const {
    auto client = ll::service::getClientInstance();
    return client && isReplayPoppableScreen(client->getTopScreenName());
}

bool ReplaySession::ensureReplayScreenClosedForMutation(char const* reason) {
    if (mScreenPreview) closeScreenPreview(reason);
    if (hasPoppableReplayScreenOpen()) {
        popReplayScreen();
        if (mScreenCloseWaitTicks < 20) {
            ++mScreenCloseWaitTicks;
            mWaitingForScreenClose.store(true, std::memory_order_release);
            return false;
        }
        getLogger().warn(
            "Timed out waiting for replay screen to close before {}; proceeding after {} ticks",
            reason,
            mScreenCloseWaitTicks
        );
    }
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    return true;
}

// Container screens and server forms are only previewed for a followed, settled replay; every other case skips.
bool ReplaySession::trackScreenPacket(MinecraftPacketIds packetId, std::string_view payload) {
    bool const isOpener = isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ShowModalForm;
    if (!isOpener) {
        int closeId = static_cast<int>(ContainerID::None);
        if (packetId == MinecraftPacketIds::ContainerClose) {
            if (auto packet = MinecraftPackets::createPacket(packetId)) {
                ReadOnlyBinaryStream stream(payload, false);
                if (packet->read(stream) && stream.ensureReadCompleted()) {
                    closeId = static_cast<int>(static_cast<ContainerClosePacket const&>(*packet).mContainerId);
                }
            }
        }
        // ContainerClose leaves a form alone and matches its container ID (unless None); ClientboundCloseScreen closes
        // whichever screen is open.
        auto const closes = [&](MinecraftPacketIds opener, int openId) {
            if (packetId != MinecraftPacketIds::ContainerClose) return true;
            if (!isContainerScreenOpener(opener)) return false;
            return closeId == static_cast<int>(ContainerID::None) || openId == closeId;
        };
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->openTick > mCurrentTick || !closes(it->packetId, it->id)) continue;
            if (it->closeTick < 0) it->closeTick = mCurrentTick;
            break;
        }
        // A seek records every packet it crosses and decides the screen once, at the landing tick.
        if (mSeekTargetTick < 0 && mScreenPreview && closes(mScreenPreview->packetId, mScreenPreview->id)) {
            closeScreenPreview(packetId == MinecraftPacketIds::ContainerClose ? "recordedClose" : "closeScreen");
            popReplayScreen();
        }
        return true;
    }

    int                     id = 0;
    std::shared_ptr<Packet> decodedPacket;
    if (isContainerScreenOpener(packetId)) {
        decodedPacket = MinecraftPackets::createPacket(packetId);
        if (!decodedPacket) return true;
        ReadOnlyBinaryStream stream(payload, false);
        if (!decodedPacket->read(stream) || !stream.ensureReadCompleted()) return true;
        if (packetId == MinecraftPacketIds::ContainerOpen) {
            auto const& open = static_cast<ContainerOpenPacket const&>(*decodedPacket);
            // The player inventory screen is not previewed and must not enter mRecordedScreens or close active ones.
            if (open.mType == SharedTypes::Legacy::ContainerType::Inventory) return true;
            id = static_cast<int>(open.mContainerId);
        } else if (packetId == MinecraftPacketIds::UpdateTrade) {
            id = static_cast<int>(static_cast<UpdateTradePacket const&>(*decodedPacket).mContainerId);
        } else if (packetId == MinecraftPacketIds::UpdateEquip) {
            id = static_cast<int>(static_cast<UpdateEquipPacket const&>(*decodedPacket).mContainerId);
        }
    }

    if (packetId == MinecraftPacketIds::UpdateTrade) {
        // Trade offer refreshes arrive as additional UpdateTrade packets on the same container ID; update in place
        // instead of creating duplicate intervals or reopening the screen.
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->packetId == MinecraftPacketIds::UpdateTrade && it->id == id && it->openTick <= mCurrentTick
                && (it->closeTick < 0 || it->closeTick > mCurrentTick)) {
                it->payload = std::string(payload);
                if (mSeekTargetTick < 0) {
                    if (mScreenPreview && mScreenPreview->packetId == MinecraftPacketIds::UpdateTrade
                        && mScreenPreview->id == id) {
                        (void)dispatchUiPacket(std::move(decodedPacket));
                    } else {
                        if (mScreenPreview) {
                            closeScreenPreview("replaced");
                            popReplayScreen();
                        }
                        openScreenPreview(*it);
                    }
                }
                return true;
            }
        }
    }

    // Reads repeat after a backward seek, so an interval is only recorded once.
    RecordedScreen const* screen = nullptr;
    for (auto& record : mRecordedScreens) {
        if (record.closeTick < 0 && record.openTick < mCurrentTick) record.closeTick = mCurrentTick;
        if (record.packetId == packetId && record.id == id && record.openTick == mCurrentTick) screen = &record;
    }
    if (!screen) screen = &mRecordedScreens.emplace_back(packetId, id, mCurrentTick, -1, std::string(payload));

    if (mSeekTargetTick >= 0) return true;
    if (mScreenPreview && !mScreenPreview->shows(*screen)) {
        closeScreenPreview("replaced");
        popReplayScreen();
    }
    openScreenPreview(*screen);
    return true;
}

void ReplaySession::openScreenPreview(RecordedScreen const& screen) {
    auto packet = MinecraftPackets::createPacket(screen.packetId);
    if (!packet) return;
    ReadOnlyBinaryStream stream(screen.payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return;

    auto* const open =
        screen.packetId == MinecraftPacketIds::ContainerOpen ? &static_cast<ContainerOpenPacket&>(*packet) : nullptr;
    auto* const trade =
        screen.packetId == MinecraftPacketIds::UpdateTrade ? &static_cast<UpdateTradePacket&>(*packet) : nullptr;
    auto* const equip =
        screen.packetId == MinecraftPacketIds::UpdateEquip ? &static_cast<UpdateEquipPacket&>(*packet) : nullptr;
    bool const container = isContainerScreenOpener(screen.packetId);
    int const  type      = open  ? static_cast<int>(open->mType)
                         : trade ? static_cast<int>(trade->mType)
                         : equip ? static_cast<int>(equip->mType)
                                 : -1;
    auto const entityId  = open  ? open->mEntityUniqueID.get()
                         : trade ? trade->mEntityUniqueID.get()
                         : equip ? equip->mEntityUniqueID.get()
                                 : ActorUniqueID{-1};
    auto const entityRaw = entityId.rawID;
    bool const following = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();

    char const* action      = "inject";
    int         blockEntity = -1;
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) action = "skip:noWorld";
    else if (!following) action = "skip:notFollowing";
    else if (mSeekTargetTick >= 0 || mIsProcessingSnapshot || mPendingSnapshotApply || mPendingReplayDimension)
        action = "skip:seeking";
    // The export waits for a menu-free scene while it initializes; finishExportTimelineInitialization reopens it.
    else if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) action = "skip:exportInit";
    else if (mScreenPreview) action = "skip:alreadyOpen";
    else if (open) {
        if (auto const skip = containerPreviewSkip(*mReplayPlayer, *open, blockEntity)) action = skip;
    } else if (trade || equip) {
        if (entityRaw != -1 && entityRaw != 0 && !mReplayPlayer->getLevel().fetchEntity(entityId, false)) {
            action = "skip:entityMissing";
        }
    }

    char const* const screenKind = open ? "container" : trade ? "trade" : equip ? "equip" : "form";
    bool const        injecting  = std::string_view(action) == "inject";
    if (injecting || screen.openTick != mLastScreenSkipTick || action != mLastScreenSkipAction) {
        getLogger().info(
            "screenPreview open action={} screen={} id={} type={} entity={} blockEntity={} following={} tick={} "
            "openTick={}",
            action,
            screenKind,
            screen.id,
            type,
            entityRaw,
            blockEntity,
            following,
            mCurrentTick,
            screen.openTick
        );
    }
    if (!injecting) {
        if (std::string_view(action) == "skip:inventory") mTriedScreenOpenTick = screen.openTick;
        mLastScreenSkipTick   = screen.openTick;
        mLastScreenSkipAction = action;
        return;
    }

    mTriedScreenOpenTick = screen.openTick;
    mLastScreenSkipTick  = -1;
    mLastScreenSkipAction.clear();
    mScreenPreview      = ScreenPreview{screen.packetId, screen.id, type, screen.openTick, entityRaw};
    mScreenPreviewTicks = 0;
    if (container) visuals::setReplayContainerKeepOpen(true);
    (void)dispatchUiPacket(std::move(packet));
}

void ReplaySession::closeScreenPreview(char const* reason) {
    if (!mScreenPreview) return;
    auto const preview   = *mScreenPreview;
    bool const container = isContainerScreenOpener(preview.packetId);
    if (container) visuals::setReplayContainerKeepOpen(false);
    char const* const screenKind = preview.packetId == MinecraftPacketIds::ContainerOpen ? "container"
                                 : preview.packetId == MinecraftPacketIds::UpdateTrade   ? "trade"
                                 : preview.packetId == MinecraftPacketIds::UpdateEquip   ? "equip"
                                                                                         : "form";
    getLogger().info(
        "screenPreview close reason={} screen={} id={} type={} openTick={} tick={} keepOpenOverrides={}",
        reason,
        screenKind,
        preview.id,
        preview.type,
        preview.openTick,
        mCurrentTick,
        visuals::replayContainerKeepOpenOverrides()
    );
    if (mReplayPlayer && mReplayWorldJoined && mNetworkHandler) {
        if (!container) {
            if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ClientboundCloseScreen)) {
                (void)dispatchUiPacket(std::move(packet));
            }
        } else if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ContainerClose)) {
            auto& close                 = static_cast<ContainerClosePacket&>(*packet);
            close.mContainerId          = static_cast<ContainerID>(preview.id);
            close.mContainerType        = static_cast<SharedTypes::Legacy::ContainerType>(preview.type);
            close.mServerInitiatedClose = true;
            (void)dispatchUiPacket(std::move(packet));
        }
    }
    mScreenPreview.reset();
    mScreenPreviewTicks = 0;
}

void ReplaySession::updateScreenPreview() {
    bool const following = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();
    if (!mScreenPreview) {
        // Following the recorder again shows the screen it still has open, tried once per interval.
        if (!following) mTriedScreenOpenTick = -1;
        else if (auto const* wanted = recordedScreenOpenAt(mCurrentTick);
                 wanted && wanted->openTick != mTriedScreenOpenTick && mSeekTargetTick < 0
                 && mRequestedSeekTick.load(std::memory_order_acquire) < 0 && mScreenCloseWaitTicks == 0) {
            openScreenPreview(*wanted);
        }
        return;
    }
    ++mScreenPreviewTicks;
    // A native screen would keep the dimension loading screen from clearing, so it closes before the transition.
    if (!following) closeScreenPreview("followEnded");
    else if (mPendingReplayDimension) closeScreenPreview("dimension");
    else if (mSeekTargetTick < 0 && mScreenPreviewTicks >= 4) {
        if (auto client = ll::service::getClientInstance(); client && client->getTopScreenName() == "hud_screen") {
            auto const preview = *mScreenPreview;
            visuals::setReplayContainerKeepOpen(false);
            mScreenPreview.reset();
            mScreenPreviewTicks = 0;
            getLogger().info(
                "screenPreview closed natively id={} type={} openTick={} tick={}",
                preview.id,
                preview.type,
                preview.openTick,
                mCurrentTick
            );
            return;
        }
    }
    if (!mScreenPreview) popReplayScreen();
}

// The landing tick has applied every action before it, so a screen opened earlier and not yet closed is the one to
// show.
ReplaySession::RecordedScreen const* ReplaySession::recordedScreenOpenAt(int tick) const {
    RecordedScreen const* wanted = nullptr;
    for (auto const& record : mRecordedScreens) {
        if (record.openTick < tick && (record.closeTick < 0 || record.closeTick >= tick)) wanted = &record;
    }
    return wanted;
}

void ReplaySession::syncScreenPreviewAfterSeek() {
    auto const* wanted = recordedScreenOpenAt(mCurrentTick);
    if (mScreenPreview && wanted && mScreenPreview->shows(*wanted)) return;
    closeScreenPreview("seek");
    if (wanted) openScreenPreview(*wanted);
    else popReplayScreen();
}

void ReplaySession::warnSkippedCustomPacket(std::string_view reason) {
    if (mSkippedCustomPacketWarnings >= MaxSkippedCustomPacketWarnings) return;
    ++mSkippedCustomPacketWarnings;
    if (mSkippedCustomPacketWarnings == MaxSkippedCustomPacketWarnings) {
        getLogger().warn(
            "Skipping replay custom runtime packet ({}); further occurrences in this session will be suppressed",
            reason
        );
    } else {
        getLogger().warn("Skipping replay custom runtime packet ({})", reason);
    }
}

static bool isTransientLevelEventId(int eventId) noexcept {
    // Only skip known transient sound/particle/FX ranges; preserve weather (3001-3004),
    // pause/sim-time (3005-3007), block cracking (3600-3602), music (1900-1903), sleeping (9800-9801), etc.
    return (eventId >= 1000 && eventId <= 1067) || (eventId >= 2000 && eventId <= 2040)
        || (eventId >= 3500 && eventId <= 3515) || (eventId >= 3603 && eventId <= 3616)
        || (eventId >= 9810 && eventId <= 9816) || eventId >= 16384;
}

bool ReplaySession::applyGamePacket(MinecraftPacketIds packetId, std::string_view payload, bool recordedLocalPlayer) {
    if (isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ContainerClose
        || packetId == MinecraftPacketIds::ShowModalForm || packetId == MinecraftPacketIds::ClientboundCloseScreen) {
        return trackScreenPacket(packetId, payload);
    }
    // An older recording may still carry packets the recorder now ignores.
    auto const semantics = describePacketLifecycle(packetId);
    if (semantics.lifecycle == PacketLifecycle::Ignore) return true;
    if (!mIsProcessingSnapshot && !mFlushingSnapshotGamePackets && semantics.isConfiguration()) {
        mSnapshotConfigDirty = true;
        mAppliedConfigurationPackets.erase(static_cast<int32_t>(packetId));
    }
    // Registration handshakes belong only to the live peer connection and must not mutate PacketPeers during replay.
    if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket
        && (playback::packet::isLeviLaminaRegisterPacket(payload)
            || playback::packet::isIgnoredCustomPacket(payload))) {
        return true;
    }
    // The client registry is built once; the recorded table already went in at login in place of the local one.
    if (packetId == MinecraftPacketIds::ItemRegistryPacket
        && mRecordedItemRegistryApplied.load(std::memory_order_acquire)) {
        return true;
    }
    if (isInSeekBulkCatchUp()) {
        switch (packetId) {
        case MinecraftPacketIds::LevelSoundEvent:
        case MinecraftPacketIds::LevelSoundEventV2Deprecated:
        case MinecraftPacketIds::LevelSoundEventV1Deprecated:
        case MinecraftPacketIds::PlaySound:
        case MinecraftPacketIds::SpawnParticleEffect:
        case MinecraftPacketIds::HurtArmor:
        case MinecraftPacketIds::PlayerArmorDamage:
        case MinecraftPacketIds::CameraShake:
        case MinecraftPacketIds::OnScreenTextureAnimation:
        case MinecraftPacketIds::ToastRequest:
        case MinecraftPacketIds::MotionPredictionHints:
        case MinecraftPacketIds::SetActorMotion:
            return true;
        case MinecraftPacketIds::LevelEvent:
        case MinecraftPacketIds::LevelEventGeneric: {
            ReadOnlyBinaryStream peek(payload, false);
            if (auto const eventId = peek.getVarInt(); eventId && isTransientLevelEventId(*eventId)) {
                return true;
            }
            break;
        }
        default:
            break;
        }
    }

    auto packet = MinecraftPackets::createPacket(packetId);
    if (!packet || !mNetworkHandler || !packet->mHandler) {
        if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
            warnSkippedCustomPacket("unable to create or bind handler");
            return true;
        }
        getLogger().error("Unable to create or bind replay game packet {}", static_cast<int>(packetId));
        return false;
    }

    // MobArmorEquipmentPacket has no custom ctor initializing mSerializationMode, so the factory's
    // default (network-context dependent) can disagree with the mode the recorder used to write it.
    if (packetId == MinecraftPacketIds::MobArmorEquipment) {
        packet->setSerializationMode(SerializationMode::SemanticSideBySideLogOnMismatch);
    }

    ReadOnlyBinaryStream stream(payload, false);
    bool const           readOk    = static_cast<bool>(packet->read(stream));
    bool const           completed = readOk && static_cast<bool>(stream.ensureReadCompleted());
    if (!readOk || !completed) {
        if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
            warnSkippedCustomPacket("unable to read or deserialize payload");
            return true;
        }
        getLogger().error("Unable to read or deserialize replay game packet {}", static_cast<int>(packetId));
        return false;
    }

    if (packetId == MinecraftPacketIds::SetTime) {
        mReplayTime = static_cast<SetTimePacket const&>(*packet).mTime;
    }

    if (packetId == MinecraftPacketIds::GameRulesChanged) {
        auto&       rulesPacket          = static_cast<GameRulesChangedPacket&>(*packet);
        auto const& rules                = *rulesPacket.mRuleData->mRules;
        bool        hasTimeOrWeatherRule = false;
        for (auto const& rule : rules) {
            if (equalsIgnoreCase(*rule.mName, "dodaylightcycle")) {
                if (rule.mType == GameRule::Type::Bool) {
                    if (auto const* value = std::get_if<bool>(&rule.mValue.get())) {
                        bool const nextValue = *value;
                        // Earlier recordings emitted raw dodaylightcycle=true in snapshots for Always Day worlds.
                        if (!(nextValue && mStartGameDaylightLocked
                              && (mIsProcessingSnapshot || (mChunkInjectionPending && !mTimelineChunksStreaming)))) {
                            mRecordedDoDaylightCycle = nextValue;
                        }
                    }
                }
                hasTimeOrWeatherRule = true;
            } else if (equalsIgnoreCase(*rule.mName, "doweathercycle")) {
                if (rule.mType == GameRule::Type::Bool) {
                    if (auto const* value = std::get_if<bool>(&rule.mValue.get())) mRecordedDoWeatherCycle = *value;
                }
                hasTimeOrWeatherRule = true;
            }
        }
        if (hasTimeOrWeatherRule) {
            std::vector<GameRule> filtered;
            filtered.reserve(rules.size());
            for (auto const& rule : rules) {
                if (equalsIgnoreCase(*rule.mName, "dodaylightcycle")
                    || equalsIgnoreCase(*rule.mName, "doweathercycle")) {
                    continue;
                }
                filtered.push_back(rule);
            }
            enforceReplayWorldTime();
            if (filtered.empty()) return true;
            *rulesPacket.mRuleData->mRules = std::move(filtered);
        }
    }

    bool weatherEventChanged = false;
    if (packetId == MinecraftPacketIds::LevelEvent) {
        auto const& levelEvent = static_cast<LevelEventPacket const&>(*packet);
        auto const  eventId    = static_cast<SharedTypes::Legacy::LevelEvent>(static_cast<int>(levelEvent.mEventId));
        switch (eventId) {
        case SharedTypes::Legacy::LevelEvent::StartRaining:
            mRecordedRainLevel  = std::clamp(static_cast<float>(levelEvent.mData) / 65535.0f, 0.0f, 1.0f);
            weatherEventChanged = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StopRaining:
            mRecordedRainLevel  = 0.0f;
            weatherEventChanged = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StartThunderstorm:
            mRecordedLightningLevel = std::clamp(static_cast<float>(levelEvent.mData) / 65535.0f, 0.0f, 1.0f);
            weatherEventChanged     = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StopThunderstorm:
            mRecordedLightningLevel = 0.0f;
            weatherEventChanged     = true;
            break;
        default:
            break;
        }
    }

    if (packetId == MinecraftPacketIds::PlayerList) {
        auto& playerList = static_cast<PlayerListPacket&>(*packet);
        auto& entries    = *playerList.mEntries;
        // Leaving the tab list means the player left the server; the view goes back to the recorder. A player
        // who is only out of range or in another dimension keeps the choice and binds again on the next AddPlayer.
        // A camera track's subject leaving only unbinds it; the track itself still names that player.
        std::string const choice      = userReplaySubjectChoice();
        bool              removedAny  = false;
        bool              subjectLeft = false;
        for (auto& entry : entries) {
            if (auto const* removeEntry = std::get_if<PlayerListPacketPayload::RemoveEntry>(&entry)) {
                auto const uuid = removeEntry->mUUID->asString();
                if (uuid.empty()) continue;
                removedAny = true;
                if (!choice.empty() && uuid == choice) subjectLeft = true;
                forgetReplayIdentity(uuid);
                continue;
            }
            auto* addEntry = std::get_if<PlayerListPacketPayload::AddEntry>(&entry);
            if (!addEntry) continue;
            if (std::string uuid = addEntry->mUUID->asString(); !uuid.empty()) {
                bool const recorder = mRecordedLocalPlayerId && addEntry->mId->rawID == mRecordedLocalPlayerId->rawID;
                noteReplayIdentity(std::move(uuid), *addEntry->mName, ActorUniqueID{addEntry->mId->rawID}, recorder);
            }
            // Servers may withhold a player's skin or leave a default-constructed empty skin; substitute the default
            // skin instead of dropping the player, and mark valid recorded skins trusted inside the offline replay.
            if (!hasUsableReplaySkin(*addEntry->mSkin)) {
                getLogger().debug(
                    "Replay player-list entry '{}' has no usable skin data; using the default skin",
                    *addEntry->mName
                );
                *addEntry->mSkin = SerializedSkinRef::createTrustedDefaultSerializedSkin();
                if (!addEntry->mSkin->mSkinImpl) continue;
            }
            addEntry->mSkin->mSkinImpl->mObject.mIsPrimaryUser = false;
            addEntry->mSkin->mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
        }
        if (subjectLeft) {
            getLogger().debug("replay subject left uuid={} tick={} fallback=recorder", choice, mCurrentTick);
            setReplaySubjectChoice({});
        } else if (removedAny) {
            rebindReplaySubject();
        }
    }

    if (packetId == MinecraftPacketIds::PlayerSkin) {
        // Same rule as the player list: a recorded skin must never be treated as the viewer's own.
        auto& skin = *static_cast<PlayerSkinPacket&>(*packet).mSkin;
        if (!hasUsableReplaySkin(skin)) {
            getLogger().debug("Skipping a replay player skin packet without usable skin data");
            return true;
        }
        skin.mSkinImpl->mObject.mIsPrimaryUser = false;
        skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
    }

    if (packetId == MinecraftPacketIds::ChangeDimension) {
        if (!mReplayPlayer) return false;
        auto const&        change   = static_cast<ChangeDimensionPacket const&>(*packet);
        auto const&        position = *change.mPos;
        auto const&        rotation = mReplayPlayer->getRotation();
        PlaybackView const view{position.x, position.y, position.z, rotation.y, rotation.x};
        (void)ensureReplayDimension(*change.mDimensionId, view);
        return !mReplayFailed;
    }

    ActorUniqueID  entityId{};
    ActorRuntimeID runtimeId{};
    Vec3           entityPosition{};
    bool           addsEntity = true;
    switch (packetId) {
    case MinecraftPacketIds::AddActor: {
        auto const& addActor = static_cast<AddActorPacket const&>(*packet);
        entityId             = *addActor.mEntityId;
        runtimeId            = *addActor.mRuntimeId;
        entityPosition       = *addActor.mPos;
        break;
    }
    case MinecraftPacketIds::AddItemActor: {
        auto const& addItem = static_cast<AddItemActorPacket const&>(*packet);
        entityId            = *addItem.mId;
        runtimeId           = *addItem.mRuntimeId;
        entityPosition      = *addItem.mPos;
        break;
    }
    case MinecraftPacketIds::AddPainting: {
        auto const& addPainting = static_cast<AddPaintingPacket const&>(*packet);
        entityId                = *addPainting.mEntityId;
        runtimeId               = *addPainting.mRuntimeId;
        entityPosition          = *addPainting.mPos;
        break;
    }
    case MinecraftPacketIds::AddPlayer: {
        auto& addPlayer = static_cast<AddPlayerPacket&>(*packet);
        entityPosition  = *addPlayer.mPos;
        // Older CreateLocalPlayer snapshots retained the recording world's live player ID.
        std::optional<ActorUniqueID> sourceId;
        if (recordedLocalPlayer) {
            sourceId = *addPlayer.mAbilitiesData->mTargetPlayer;
        } else if (auto client = ll::service::getClientInstance(); client && client->getLocalPlayer()) {
            sourceId = client->getLocalPlayer()->getOrCreateUniqueID();
        }
        if (sourceId) {
            if (addPlayer.mAbilitiesData->mTargetPlayer->rawID == sourceId->rawID) {
                addPlayer.mAbilitiesData->mTargetPlayer = RecordedPlayerUniqueId;
            }
            for (auto& link : *addPlayer.mLinks) {
                if (link.A->rawID == sourceId->rawID) link.A = RecordedPlayerUniqueId;
                if (link.B->rawID == sourceId->rawID) link.B = RecordedPlayerUniqueId;
            }
        }
        // 26.40 carries the player's unique ID inside the abilities payload.
        entityId  = *addPlayer.mAbilitiesData->mTargetPlayer;
        runtimeId = *addPlayer.mRuntimeId;
        if (mReplayPlayer && *addPlayer.mUuid == mce::UUID{}) {
            // Older snapshots built from AddPlayerPacketPayload left other players' UUIDs all-zero; recover them from
            // the player list so the spawned RemotePlayer resolves its recorded skin.
            auto const& entries = mReplayPlayer->getLevel().getPlayerList();
            mce::UUID   byName{};
            for (auto const& [uuid, listed] : entries) {
                if (uuid == mce::UUID{}) continue;
                if (listed.mId->rawID == entityId.rawID) {
                    addPlayer.mUuid = uuid;
                    byName          = mce::UUID{};
                    break;
                }
                if (byName == mce::UUID{} && !addPlayer.mName->empty() && *listed.mName == *addPlayer.mName) {
                    byName = uuid;
                }
            }
            if (*addPlayer.mUuid == mce::UUID{} && byName != mce::UUID{}) {
                addPlayer.mUuid = byName;
            }
        }
        if (recordedLocalPlayer && mReplayPlayer && *addPlayer.mName == "__playback_" + addPlayer.mUuid->asString()) {
            // Older snapshots kept the original name in the player list under the synthetic UUID.
            auto const& entries = mReplayPlayer->getLevel().getPlayerList();
            auto const  entry   = entries.find(*addPlayer.mUuid);
            if (entry != entries.end() && !entry->second.mName->empty()) {
                *addPlayer.mName = *entry->second.mName;
            }
        }
        if (addPlayer.mPlayerGameType == GameType::Default || addPlayer.mPlayerGameType == GameType::Undefined) {
            LayeredAbilities abilities;
            addPlayer.mAbilitiesData->fillIn(abilities);
            if (abilities.getBool(AbilitiesIndex::NoClip)) {
                addPlayer.mPlayerGameType = GameType::Spectator;
            } else if (abilities.getBool(AbilitiesIndex::Instabuild)) {
                addPlayer.mPlayerGameType = GameType::Creative;
            } else if (abilities.getBool(AbilitiesIndex::Build) || abilities.getBool(AbilitiesIndex::Mine)) {
                addPlayer.mPlayerGameType = GameType::Survival;
            } else {
                addPlayer.mPlayerGameType = GameType::Adventure;
            }
        }
        break;
    }
    default:
        addsEntity = false;
        break;
    }

    if (addsEntity && mReplayPlayer) {
        auto& level            = mReplayPlayer->getLevel();
        auto* uniqueCollision  = level.fetchEntity(entityId, false);
        auto* runtimeCollision = level.getRuntimeEntity(runtimeId, false);
        if (uniqueCollision || runtimeCollision) {
            getLogger().warn(
                "Skipping conflicting replay entity packet {} (unique={}, runtime={})",
                packet->getName(),
                entityId.rawID,
                runtimeId.rawID
            );
            return true;
        }

        // Recorded IDs never raise the runtime-id allocator: that made native code drop the real local player.
    }

    if (mSeekChunksDeferred && !mIsProcessingSnapshot) {
        if (holdSeekBlockPacket(*packet, payload)) return true;
        if (addsEntity) {
            // An entity added to a column the client has not loaded may never be placed, so its chunk lands first.
            ChunkPos const column{
                static_cast<int>(std::floor(entityPosition.x)) >> 4,
                static_cast<int>(std::floor(entityPosition.z)) >> 4
            };
            auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
            if (replayDimension && mSeekLatestLevelChunks.contains(column)) {
                auto chunk = replayDimension->mChunkSource->getExistingChunk(column);
                if (!chunk || chunk->mIsEmptyClientChunk
                    || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                    flushSeekChunks();
                    if (mReplayFailed) return false;
                    mSeekReleasedPackets.push_back(
                        SeekReleasedPacket{packetId, std::string(payload), recordedLocalPlayer}
                    );
                    mSeekTickInterrupted = mChunkInjectionPending;
                    if (!mChunkInjectionPending) return releaseSeekPackets();
                    return true;
                }
            }
        }
    }
    if (mTimelineChunksStreaming && !mIsProcessingSnapshot) {
        if (holdSeekBlockPacket(*packet, payload)) return true;
        if (addsEntity) {
            ChunkPos const column{
                static_cast<int>(std::floor(entityPosition.x)) >> 4,
                static_cast<int>(std::floor(entityPosition.z)) >> 4
            };
            if (!injectStreamingLevelChunk(column)) return false;
        }
    }

    // Must also run while chunks are streaming: a seek keeps applying block updates between batches.
    if (!mIsProcessingSnapshot) invalidateSnapshotColumns(*packet);

    // Texture updates do not create the map. A recording that started after the map was created never carries the
    // creation packet, so the level has to own the map before the native handler will keep its pixels.
    if (packetId == MinecraftPacketIds::MapData && mReplayPlayer) {
        auto& mapPacket = static_cast<ClientboundMapItemDataPacket&>(*packet);
        if (!mapPacket.mMapPixels->empty()) {
            auto&                      level = mReplayPlayer->getLevel();
            std::vector<ActorUniqueID> ids{*mapPacket.mMapId};
            ids.insert(ids.end(), mapPacket.mCreationMapIds->begin(), mapPacket.mCreationMapIds->end());
            for (auto const& id : ids) {
                if (level.getMapSavedData(id)) continue;
                (void)level.createMapSavedData(
                    id,
                    mapPacket.mMapOrigin,
                    DimensionType{static_cast<int>(mapPacket.mDimension)},
                    static_cast<int>(mapPacket.mScale)
                );
            }
        }
    }

    if (packetId == MinecraftPacketIds::RemoveActor && mScreenPreview && mScreenPreview->entityRaw != -1) {
        auto const id = *static_cast<RemoveActorPacket const&>(*packet).mEntityId;
        if (mScreenPreview->entityRaw == id.rawID) {
            closeScreenPreview("entityRemoved");
            popReplayScreen();
        }
    }

    if (!mDeferredSeekEntityMoves.empty()) {
        if (packetId == MinecraftPacketIds::SetActorLink) {
            auto const& link = *static_cast<SetActorLinkPacket const&>(*packet).mLink;
            if (!flushDeferredSeekEntityMove(*link.A) || !flushDeferredSeekEntityMove(*link.B)) {
                return false;
            }
        } else if (packetId == MinecraftPacketIds::AddActor) {
            for (auto const& link : *static_cast<AddActorPacket const&>(*packet).mLinks) {
                if (!flushDeferredSeekEntityMove(*link.A) || !flushDeferredSeekEntityMove(*link.B)) {
                    return false;
                }
            }
        } else if (packetId == MinecraftPacketIds::AddPlayer) {
            for (auto const& link : *static_cast<AddPlayerPacket const&>(*packet).mLinks) {
                if (!flushDeferredSeekEntityMove(*link.A) || !flushDeferredSeekEntityMove(*link.B)) {
                    return false;
                }
            }
        }
    }

    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};

    // The recorded local player's inventory packets land on the observer, which is what the HUD draws. While another
    // player's HUD is shown they would overwrite it, so they update the saved slots the restore puts back instead.
    if (mFollowedHudMirror && mFollowedHudMirror->active && divertRecordedHudPacket(*packet, *mFollowedHudMirror)) {
        return true;
    }

    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);

    if (packetId == MinecraftPacketIds::SetTime || weatherEventChanged) {
        enforceReplayWorldTime();
    }

    if (mReplayPlayer && (packetId == MinecraftPacketIds::PlayerSkin || packetId == MinecraftPacketIds::PlayerList)) {
        std::string const subject = [&]() -> std::string {
            std::string const choice = replaySubjectChoice();
            if (!choice.empty()) return choice;
            if (!mRecordedLocalPlayerId) return {};
            std::lock_guard lock(mReplayPlayersMutex);
            for (auto const& [uuid, record] : mReplayPlayers) {
                if (record.id == *mRecordedLocalPlayerId) return uuid;
            }
            return {};
        }();
        if (!subject.empty() && packetId == MinecraftPacketIds::PlayerSkin) {
            auto const& skinPacket = static_cast<PlayerSkinPacket const&>(*packet);
            if (skinPacket.mUUID->asString() == subject && hasUsableReplaySkin(*skinPacket.mSkin)) {
                applyObserverSkin(*skinPacket.mSkin);
                getLogger().debug("replay observer skin refreshed uuid={}", subject);
            }
        } else if (!subject.empty() && packetId == MinecraftPacketIds::PlayerList) {
            auto const& playerList = static_cast<PlayerListPacket const&>(*packet);
            for (auto const& entry : *playerList.mEntries) {
                auto const* addEntry = std::get_if<PlayerListPacketPayload::AddEntry>(&entry);
                if (!addEntry || addEntry->mUUID->asString() != subject || !hasUsableReplaySkin(*addEntry->mSkin)) {
                    continue;
                }
                applyObserverSkin(*addEntry->mSkin);
                getLogger().debug("replay observer skin refreshed uuid={}", subject);
                break;
            }
        }
    }

    if (packetId == MinecraftPacketIds::MapData && mReplayPlayer) {
        auto& map   = static_cast<ClientboundMapItemDataPacket&>(*packet);
        auto& level = mReplayPlayer->getLevel();
        if (!map.mMapPixels->empty()) {
            std::vector<ActorUniqueID> ids{*map.mMapId};
            ids.insert(ids.end(), map.mCreationMapIds->begin(), map.mCreationMapIds->end());
            for (auto const& id : ids) {
                auto* saved = level.getMapSavedData(id);
                if (!saved) {
                    saved = &level.createMapSavedData(
                        id,
                        map.mMapOrigin,
                        DimensionType{static_cast<int>(map.mDimension)},
                        static_cast<int>(map.mScale)
                    );
                }
                if (saved->mPixels->empty()) map.applyToMap(*saved, false);
            }
        }
    }

    if (addsEntity) {
        mRecordedEntityIds.emplace(entityId);
        mDeferredSeekEntityMoves.erase(entityId);
        if (packetId == MinecraftPacketIds::AddPlayer) mRecordedPlayerIds.emplace(entityId);
    }

    if ((packetId == MinecraftPacketIds::AddActor || packetId == MinecraftPacketIds::AddItemActor
         || packetId == MinecraftPacketIds::AddPainting)
        && mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        if (auto* actor = level.fetchEntity(entityId, false)) {
            auto const position = actor->getPosition();
            auto const rotation = actor->getRotation();
            if (mSeekTargetTick >= 0 && mSnapMovementDuringSeek) {
                cancelNativeMovementInterpolation(*actor, position, rotation, rotation.y);
            } else {
                syncReplayRenderTransform(*actor, position, rotation);
            }
            if (auto const renderKey = replayEntityRenderKey(level, entityId)) {
                auto const pose = replayRenderPose(*actor);
                mEntityRenderKeys.insert_or_assign(entityId, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, pose, pose);
            }
        }
    }

    if (packetId == MinecraftPacketIds::AddPlayer && mReplayPlayer) {
        auto const& addPlayer = static_cast<AddPlayerPacket const&>(*packet);
        if (recordedLocalPlayer) mRecordedLocalPlayerId = entityId;
        std::string uuid = addPlayer.mUuid->asString();
        std::string name = *addPlayer.mName;
        if (!uuid.empty()) rememberReplayPlayer(std::move(uuid), std::move(name), entityId, recordedLocalPlayer);
        // A player who never moves again has no movement action to seed the pose history a first-person view reads.
        auto& level = mReplayPlayer->getLevel();
        if (auto* actor = level.fetchEntity(entityId, false)) {
            if (actor->isPlayer()) {
                auto&       player  = static_cast<Player&>(*actor);
                auto const& entries = level.getPlayerList();
                auto const  entry   = entries.find(*addPlayer.mUuid);
                if (entry != entries.end() && hasUsableReplaySkin(*entry->second.mSkin)) {
                    player.updateSkin(*entry->second.mSkin, static_cast<int>(player.getClientSubId()));
                    player.mFirstPersonAnimationComponent.reset();
                    getLogger()
                        .debug("replay skin applied name={} uuid={}", *addPlayer.mName, addPlayer.mUuid->asString());
                }
                if (player.getStatusFlag(ActorFlags::Gliding)) {
                    updateReplayGlidingTicks(player, true);
                }
            }
            if (auto const renderKey = replayEntityRenderKey(level, entityId)) {
                auto const pose = replayRenderPose(*actor);
                mEntityRenderKeys.insert_or_assign(entityId, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, pose, pose);
            }
        }
        rebindReplaySubject();
    }

    switch (packetId) {
    case MinecraftPacketIds::RemoveActor: {
        auto const id = *static_cast<RemoveActorPacket const&>(*packet).mEntityId;
        mRecordedEntityIds.erase(id);
        mRecordedPlayerIds.erase(id);
        mDeferredSeekEntityMoves.erase(id);
        std::optional<visuals::EntityRenderKey> removedKey;
        if (auto const renderKey = mEntityRenderKeys.find(id); renderKey != mEntityRenderKeys.end()) {
            removedKey = renderKey->second;
            visuals::removeReplayEntityPose(renderKey->second);
            mEntityRenderKeys.erase(renderKey);
        }
        gReplayHandBobTick.erase(id.rawID);
        gReplayWalkAnimState.erase(id.rawID);
        markReplayPlayerAbsent(id);
        if (removedKey && visuals::isReplaySubject(*removedKey)) visuals::setReplaySubject(std::nullopt);
        rebindReplaySubject();
        break;
    }
    case MinecraftPacketIds::SetDisplayObjective: {
        auto const& objectiveName = *static_cast<SetDisplayObjectivePacket const&>(*packet).mObjectiveName;
        if (!objectiveName.empty()) mReplayObjectiveNames.emplace(objectiveName);
        break;
    }
    case MinecraftPacketIds::RemoveObjective:
        mReplayObjectiveNames.erase(*static_cast<RemoveObjectivePacket const&>(*packet).mObjectiveName);
        break;
    case MinecraftPacketIds::PlayerEquipment: {
        auto const& equipment = static_cast<MobEquipmentPacket const&>(*packet);
        if (equipment.mContainerId != ContainerID::Inventory) break;
        if (equipment.mRuntimeId->rawID == record::RecordedPlayerRuntimeIdValue) break;
        auto const level = ll::service::getMultiPlayerLevel();
        if (!level) break;
        int const slot = equipment.mSlot;
        if (slot < 0 || slot >= 9) break;
        auto& hotbar = gReplayHotbars[equipment.mRuntimeId->rawID];
        hotbar.items[static_cast<size_t>(slot)] = itemFromDescriptor(*equipment.mItem, level->getBlockPalette());
        hotbar.selected = std::clamp(static_cast<int>(equipment.mSelectedSlot), 0, 8);
        break;
    }
    case MinecraftPacketIds::UpdateAttributes: {
        auto& attributes = static_cast<UpdateAttributesPacket&>(*packet);
        if (mReplayPlayer && attributes.mRuntimeId->rawID == record::RecordedPlayerRuntimeIdValue) {
            if (mFollowedHudMirror && mFollowedHudMirror->active) {
                keepRecordedAttributes(*mFollowedHudMirror, attributes);
            } else {
                mirrorRecordedAttributes(*mReplayPlayer, attributes);
            }
        }
        break;
    }
    case MinecraftPacketIds::UpdatePlayerGameType: {
        auto const& gameType = static_cast<UpdatePlayerGameTypePacket const&>(*packet);
        if (gameType.mTargetPlayer->rawID == record::RecordedPlayerUniqueIdValue) {
            visuals::setReplayHudGameType(static_cast<int>(gameType.mPlayerGameType));
        }
        break;
    }
    default:
        break;
    }
    return true;
}

void ReplaySession::invalidateSnapshotColumns(Packet const& packet) {
    auto invalidate = [this](BlockPos const& pos) { mDirtySnapshotColumns.emplace(ChunkPos{pos}); };

    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        invalidate(*static_cast<UpdateBlockPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateBlockSynced:
        invalidate(*static_cast<UpdateBlockSyncedPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto const& subChunk = static_cast<UpdateSubChunkBlocksPacket const&>(packet);
        auto const& changed  = *subChunk.mBlocksChanged;
        invalidate(*subChunk.mSubChunkBlockPosition);
        for (auto const* blocks : {&*changed.mStandards, &*changed.mExtras}) {
            for (auto const& info : *blocks) invalidate(*info.mPos);
        }
        break;
    }
    case MinecraftPacketIds::BlockActorData:
        invalidate(*static_cast<BlockActorDataPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::TileEvent: {
        auto const& pos    = *static_cast<BlockEventPacket const&>(packet).mPos;
        auto const  column = ChunkPos{pos};
        mDirtySnapshotColumns.emplace(column);
        mDirtySnapshotColumns.emplace(column.x - 1, column.z);
        mDirtySnapshotColumns.emplace(column.x + 1, column.z);
        mDirtySnapshotColumns.emplace(column.x, column.z - 1);
        mDirtySnapshotColumns.emplace(column.x, column.z + 1);
        break;
    }
    default:
        break;
    }
}

bool ReplaySession::flushPendingSnapshotGamePackets(
    bool                                         playerListOnly,
    size_t                                       maxPackets,
    std::chrono::steady_clock::time_point const& deadline
) {
    struct SnapshotFlushGuard {
        bool& active;
        bool  previous;
        explicit SnapshotFlushGuard(bool& flag) : active(flag), previous(flag) { active = true; }
        ~SnapshotFlushGuard() { active = previous; }
    } flushGuard{mFlushingSnapshotGamePackets};

    auto pending = std::move(mPendingSnapshotGamePackets);
    mPendingSnapshotGamePackets.clear();

    size_t applied = 0;
    for (auto& [packetId, payload] : pending) {
        if (playerListOnly != (packetId == MinecraftPacketIds::PlayerList)) {
            mPendingSnapshotGamePackets.emplace_back(packetId, std::move(payload));
            continue;
        }
        if (applied >= maxPackets || (applied != 0 && std::chrono::steady_clock::now() >= deadline)) {
            mPendingSnapshotGamePackets.emplace_back(packetId, std::move(payload));
            continue;
        }

        if (!applyGamePacket(packetId, payload)) {
            getLogger().error(
                "Unable to apply replay snapshot game packet {} (playerListOnly={})",
                static_cast<int>(packetId),
                playerListOnly
            );
            return false;
        }
        ++applied;
    }
    if (applied != 0) {
        getLogger().debug(
            "Applied {} replay snapshot game packets in {} phase",
            applied,
            playerListOnly ? "player-list" : "entity"
        );
    }
    return true;
}

bool ReplaySession::clearRecordedEntities() {
    visuals::setReplaySubject(std::nullopt);
    clearReplayPlayers(false);
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mRecordedPlayerIds.clear();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty = false;
    if (mRecordedEntityIds.empty()) return true;
    if (!mNetworkHandler) return false;

    auto ids = std::move(mRecordedEntityIds);
    mRecordedEntityIds.clear();
    mHeldItemUse.clear();
    for (auto const& id : ids) {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::RemoveActor);
        if (!packet || !packet->mHandler) return false;
        static_cast<RemoveActorPacket&>(*packet).mEntityId = id;

        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

bool ReplaySession::applyRequestModeLevelChunkDirect(std::string_view payload) {
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    if (!packet) return false;

    ReadOnlyBinaryStream packetStream(payload, false);
    if (!packet->read(packetStream) || !packetStream.ensureReadCompleted()) {
        return false;
    }

    auto const& levelChunk = static_cast<LevelChunkPacket const&>(*packet);
    if (!applyRequestModeLevelChunkData(levelChunk)) return false;

    mDirectSubChunkColumns.emplace(*levelChunk.mPos);
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        if (mCompletedLevelChunkPositions.emplace(*levelChunk.mPos).second) {
            mNewlyCompletedLevelChunkPositions.emplace_back(*levelChunk.mPos);
        }
    }
    mChunkCompletionObserved.store(true, std::memory_order_release);
    ++mDirectLevelChunks;
    return true;
}

bool ReplaySession::applyRequestModeLevelChunkData(LevelChunkPacket const& levelChunk) {
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return false;

    // 26.40 folded the request-mode flag into the limit: a value means the client must request subchunks.
    if (static_cast<bool>(levelChunk.mCacheEnabled) || !levelChunk.mClientRequestSubChunkLimit->has_value()
        || static_cast<DimensionType const&>(levelChunk.mDimensionId) != replayDimension->getDimensionId()) {
        return false;
    }

    auto const& pos   = *levelChunk.mPos;
    auto        chunk = replayDimension->mChunkSource->getExistingChunk(pos);
    if (!chunk || chunk->mIsEmptyClientChunk
        || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return false;
    }

    try {
        ReadOnlyBinaryStream levelStream(*levelChunk.mSerializedChunk, false);
        VarIntDataInput      levelInput(levelStream);
        chunk->deserializeBiomes(levelInput, true);
        chunk->deserializeBorderBlocks(levelInput);
        if (!levelStream.ensureReadCompleted()) return false;
    } catch (std::exception const& exception) {
        getLogger()
            .error("Unable to apply replay LevelChunk data directly at ({}, {}): {}", pos.x, pos.z, exception.what());
        return false;
    } catch (...) {
        getLogger().error("Unable to apply replay LevelChunk data directly at ({}, {})", pos.x, pos.z);
        return false;
    }

    return true;
}

namespace {

void clearBlockEntitiesInSubChunk(LevelChunk& chunk, short absY, BlockSource& region) {
    int const                                minY = static_cast<int>(absY) * 16;
    int const                                maxY = minY + 15;
    std::vector<std::shared_ptr<BlockActor>> removedBlockEntities;
    {
        std::lock_guard lock(*chunk.mBlockEntityAccessLock);
        auto const&     blockEntities = chunk.mBlockEntities->mMap.get();
        if (!blockEntities.empty()) {
            BlockPos const        chunkMin = *chunk.mMin;
            std::vector<BlockPos> positions;
            for (auto const& [localPos, actor] : blockEntities) {
                BlockPos const worldPos = actor ? actor->getPosition()
                                                : BlockPos{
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
}

void resetSubChunkToAir(SubChunk* sc, Block const* airBlock) {
    if (!sc || !airBlock) return;
    using ll::memory_literals::operator""_sig;
    using SubChunkResetFn                = void (*)(SubChunk*, Block const*, bool, bool);
    static SubChunkResetFn const resetFn = reinterpret_cast<SubChunkResetFn>(
        "55 41 57 41 56 41 55 41 54 56 57 53 48 83 EC 48 48 8D 6C 24 40 48 C7 45 00 FE FF FF FF 44 89 CB 44 89 C7"_sig
            .resolve(true)
    );
    if (resetFn != nullptr) {
        resetFn(sc, airBlock, true, false);
    } else {
        sc->setBlocksToUniform(*airBlock, true, false);
    }
}

} // namespace

ReplaySession::SubChunkApplyResult ReplaySession::applySubChunkDirect(std::string_view payload) {
    if (!mNetworkHandler) return SubChunkApplyResult::Failed;
    if (!refreshReplayPlayer()) return SubChunkApplyResult::Failed;
    auto*       localPlayer     = static_cast<LocalPlayer*>(mReplayPlayer);
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return SubChunkApplyResult::Failed;

    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!packet) return SubChunkApplyResult::Failed;

    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return SubChunkApplyResult::Failed;

    auto const& subChunk = static_cast<SubChunkPacket const&>(*packet);
    if (static_cast<bool>(subChunk.mCacheEnabled)
        || static_cast<DimensionType const&>(subChunk.mDimensionType) != replayDimension->getDimensionId()) {
        return SubChunkApplyResult::Failed;
    }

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
    // Handling a subchunk again while an earlier response for it is still processed makes that processing discard its
    // result and wait for a new response, which a replay never sends.
    for (auto const& entry : *subChunk.mSubChunkData) {
        if (!isSuccessfulSubChunkResult(static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult))) {
            continue;
        }
        auto const      scPos = subChunkPos(entry);
        SubChunk const* sc =
            loadedSubChunk(chunkSource.getExistingChunk(ChunkPos{scPos.x, scPos.z}), static_cast<short>(scPos.y));
        if (!sc) continue;
        switch (static_cast<SubChunk::SubChunkState>(sc->mSubChunkState)) {
        case SubChunk::SubChunkState::ReceivedResponseFromServer:
        case SubChunk::SubChunkState::ProcessingSubChunk:
        case SubChunk::SubChunkState::WaitingForCacheResponse:
        case SubChunk::SubChunkState::ProcessedSubChunk:
            return SubChunkApplyResult::TargetBusy;
        default:
            break;
        }
    }

    size_t appliedEntries = 0;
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
            auto const result = static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult);
            if (!isSuccessfulSubChunkResult(result)) {
                continue;
            }

            SubChunkPos const scPos = subChunkPos(entry);
            ChunkPos const    chunkPos{scPos.x, scPos.z};
            short const       absY  = static_cast<short>(scPos.y);
            auto              chunk = chunkSource.getExistingChunk(chunkPos);
            SubChunk*         sc    = loadedSubChunk(chunk, absY);
            bool const        serializedEmpty =
                !entry.mSerializedSubChunk->has_value() || (*entry.mSerializedSubChunk)->empty();
            if (chunk && sc && result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir && serializedEmpty
                && airBlock) {
                clearBlockEntitiesInSubChunk(*chunk, absY, region);
                if (sc->mBlocksReadPtr[0] == nullptr || !sc->isUniform(*airBlock) || sc->mBlocksReadPtr[1] != nullptr) {
                    resetSubChunkToAir(sc, airBlock);
                    sc->mHashDirty     = true;
                    sc->mSubChunkState = SubChunk::SubChunkState::RequestFinished;
                    auto& dt           = *sc->mDirtyTicksCounter;
                    if (dt.totalTime < 0) dt.totalTime = 0;
                    dt.lastChange = dt.totalTime;
                    sc->mRenderChunkTrackingVersionNumber =
                        static_cast<uchar>(static_cast<uchar>(sc->mRenderChunkTrackingVersionNumber) + 1);
                    if (dirtyChunkPos.emplace(chunkPos).second) {
                        dirtyChunks.emplace_back(chunk);
                    }
                    dirtyAirSubChunks.emplace_back(std::move(chunk), scPos);
                }
                ++appliedEntries;
                continue;
            }

            if (chunk && sc) {
                clearBlockEntitiesInSubChunk(*chunk, absY, region);
                if (result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir && airBlock) {
                    resetSubChunkToAir(sc, airBlock);
                    sc->mHashDirty = true;
                }
                auto const state = static_cast<SubChunk::SubChunkState>(sc->mSubChunkState);
                if (state == SubChunk::SubChunkState::Normal || state == SubChunk::SubChunkState::RequestFinished) {
                    sc->mSubChunkState = SubChunk::SubChunkState::NeedsRequest;
                }
                if (dirtyChunkPos.emplace(chunkPos).second) {
                    dirtyChunks.emplace_back(std::move(chunk));
                }
            }

            mNetworkHandler
                ->_handleSubChunkData(mNetworkHandler->mServerGuid.get(), subChunk, entry, localPlayer, true);
            ++appliedEntries;
        }

        for (auto const& chunk : dirtyChunks) {
            chunk->recomputeHeightMap(false);
        }
        auto&                                  level = localPlayer->getLevel();
        StackRefResult<RenderChunkCoordinator> coordinator{};
        if (!dirtyAirSubChunks.empty()) {
            if (auto client = ll::service::getClientInstance()) {
                if (auto* renderer = client->getLevelRenderer()) {
                    coordinator = renderer->getRenderChunkCoordinator(replayDimension->getDimensionId());
                }
            }
        }
        for (auto const& [chunk, scPos] : dirtyAirSubChunks) {
            level.onSubChunkLoaded(chunkSource, *chunk, static_cast<short>(scPos.y), true);
            BlockPos const minPos{scPos.x * 16, scPos.y * 16, scPos.z * 16};
            BlockPos const maxPos{minPos.x + 15, minPos.y + 15, minPos.z + 15};
            for (auto* listener : *region.mListeners) {
                if (listener) {
                    listener->onAreaChanged(region, minPos, maxPos);
                }
            }
            if (coordinator) {
                coordinator->_setDirty(minPos, maxPos, true, true, false);
            }
        }
    } catch (std::exception const& exception) {
        getLogger().error("Unable to apply replay SubChunk data directly: {}", exception.what());
        return SubChunkApplyResult::Failed;
    } catch (...) {
        getLogger().error("Unable to apply replay SubChunk data directly");
        return SubChunkApplyResult::Failed;
    }

    ++mDirectSubChunkPackets;
    mDirectSubChunkEntries += appliedEntries;
    return SubChunkApplyResult::Applied;
}

bool ReplaySession::injectChunkPacket(std::string_view payload, MinecraftPacketIds packetId) {
    if (!mNetworkHandler) return false;
    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) return false;

    auto packet = MinecraftPackets::createPacket(packetId);
    if (!packet) return false;

    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted() || !packet->mHandler) return false;

    size_t subChunkEntries = 0;
    if (packetId == MinecraftPacketIds::FullChunkData) {
        auto& levelChunk = static_cast<LevelChunkPacket&>(*packet);
        if (static_cast<bool>(levelChunk.mCacheEnabled)) {
            return false;
        }
        auto const packetDimension = static_cast<DimensionType const&>(levelChunk.mDimensionId);
        if (packetDimension != replayDimension->getDimensionId()) {
            noteSkippedReplayChunk(
                true,
                packetDimension.mValue,
                replayDimension->getDimensionId().mValue,
                mCurrentTick
            );
            return true;
        }

        auto const& pos = *levelChunk.mPos;
        if (mApplyingChunkSnapshot) mApplyingSnapshotChunks.emplace(pos);
        else mSnapshotChunks.emplace(pos);
        auto& chunkSource = *replayDimension->mChunkSource;
        auto  replayChunk = chunkSource.getExistingChunk(pos);
        if (!replayChunk) {
            replayChunk = chunkSource.getOrLoadChunk(pos, ChunkSource::LoadMode::None, false);
        }
        if (!replayChunk) {
            getLogger()
                .error("Unable to create replay-world LevelChunk at tick {} for ({}, {})", mCurrentTick, pos.x, pos.z);
            return false;
        }
        {
            std::scoped_lock lock(mPendingLevelChunksMutex);
            mRetainedReplayChunks.insert_or_assign(pos, replayChunk);
            mPendingLevelChunks.emplace(pos);
        }
        if (levelChunk.mClientRequestSubChunkLimit->has_value() && !replayChunk->mIsEmptyClientChunk
            && replayChunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded
            && replayChunk->mClientNeedsToRequestSubChunks) {
            // Recorded columns must replace old data rather than enter the native re-request-only branch.
            replayChunk->mClientNeedsToRequestSubChunks = false;
        }
        mChunkInjectionPending = true;
    } else if (packetId == MinecraftPacketIds::SubChunkPacket) {
        auto& subChunk = static_cast<SubChunkPacket&>(*packet);
        if (static_cast<bool>(subChunk.mCacheEnabled)) {
            return false;
        }
        auto const packetDimension = static_cast<DimensionType const&>(subChunk.mDimensionType);
        if (packetDimension != replayDimension->getDimensionId()) {
            noteSkippedReplayChunk(
                false,
                packetDimension.mValue,
                replayDimension->getDimensionId().mValue,
                mCurrentTick
            );
            return true;
        }
        auto& entries      = *subChunk.mSubChunkData;
        auto  isSuccessful = [](SubChunkPacket::SubChunkPacketData const& entry) {
            return isSuccessfulSubChunkResult(static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult));
        };
        std::erase_if(entries, [&isSuccessful](auto const& entry) { return !isSuccessful(entry); });
        subChunkEntries = entries.size();
        if (subChunkEntries == 0) return true;

    } else {
        return false;
    }

    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    if (packetId == MinecraftPacketIds::FullChunkData) {
        ++mInjectedLevelChunks;
    } else {
        ++mInjectedSubChunkPackets;
        mInjectedSubChunkEntries += subChunkEntries;
    }
    return true;
}

bool ReplaySession::clearReplayObjectives() {
    if (mReplayObjectiveNames.empty()) return true;
    if (!mNetworkHandler) return false;

    auto objectiveNames = std::move(mReplayObjectiveNames);
    mReplayObjectiveNames.clear();
    for (auto& objectiveName : objectiveNames) {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::RemoveObjective);
        if (!packet || !packet->mHandler) return false;
        static_cast<RemoveObjectivePacket&>(*packet).mObjectiveName = objectiveName;

        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

bool ReplaySession::isReplayLevel(Level const& level) {
    auto const& session = getInstance();
    return (session.mActive || session.mCleanupState != CleanupState::None) && !session.mReplayLevelId.empty()
        && level.getLevelId() == session.mReplayLevelId;
}

bool ReplaySession::isReplayWorldLevelId(std::string_view levelId) const {
    auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    return profile && levelId == profile->levelId;
}

void ReplaySession::allowServerSubTicks(int count) noexcept {
    if (count <= 0) return;
    int current = mAllowedServerSubTicks.load(std::memory_order_acquire);
    while (current < count
           && !mAllowedServerSubTicks
                   .compare_exchange_weak(current, count, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}

bool ReplaySession::shouldSuppressServerSubTick(Level& level) noexcept {
    if (!isIsolatingReplayWorld() || !hasJoinedReplayWorld() || isDimensionTransitionPending()
        || isReplayWorldCleanupPending() || !isReplayWorldLevelId(level.getLevelId())) {
        return false;
    }

    int allowed = mAllowedServerSubTicks.load(std::memory_order_acquire);
    while (allowed > 0) {
        if (mAllowedServerSubTicks
                .compare_exchange_weak(allowed, allowed - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return false;
        }
    }
    return true;
}

void ReplaySession::configureReplayDimension(DimensionArguments& arguments) const {
    auto profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (!profile || arguments.mDerived->mLevel.getLevelId() != profile->levelId) return;

    auto const dimensionId = arguments.mDimId->mValue;
    if (auto const name = profile->names.find(dimensionId); name != profile->names.end()) {
        arguments.mName = name->second;
    }

    auto const range = profile->heightRanges.find(dimensionId);
    if (range == profile->heightRanges.end()) return;

    arguments.mHeightRange->mMin = static_cast<short>(range->second.minimum);
    arguments.mHeightRange->mMax = static_cast<short>(range->second.maximum);
}

bool ReplaySession::shouldIsolateChunkPackets() const {
    if (!mActive || mReplayLevelId.empty()) return false;

    auto level = ll::service::getMultiPlayerLevel();
    return level && level->getLevelId() == mReplayLevelId;
}

bool ReplaySession::shouldSuppressNativeChunk(ChunkPos const& pos, DimensionType packetDimension) const {
    // Snapshot column coordinates are only meaningful in their owning dimension.
    if (mPendingReplayDimension && *mPendingReplayDimension == packetDimension) return false;
    if (mChunkIsolationDimension && *mChunkIsolationDimension != packetDimension) return false;

    if (!mChunkInjectionPlanPrepared
        && (!mWorldReady || mApplyingChunkSnapshot || mPendingSnapshotApply
            || (mSnapshotChunks.empty() && mChunkIsolationDimension && *mChunkIsolationDimension == packetDimension))) {
        return true;
    }

    return mSnapshotChunks.contains(pos) || mApplyingSnapshotChunks.contains(pos);
}

void ReplaySession::setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& screenModel) {
    mScreenModel = screenModel;
}

void ReplaySession::onLevelJoined(Player& player) {
    if (!mActive) return;
    if (!isReplayLevel(player.getLevel())) {
        getLogger().error(
            "The replay world did not open; replay cancelled (joinedLevelId={}, expectedLevelId={})",
            player.getLevel().getLevelId(),
            mReplayLevelId
        );
        getLogger().flush();
        mPendingRestoreTickAfterReload.reset();
        stop();
        return;
    }

    allowServerSubTicks(4);
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    mReplayWorldJoined.store(true, std::memory_order_release);
    mReplayPlayer      = &player;
    if (!refreshReplayPlayer()) {
        getLogger().error("Replay player is unavailable immediately after joining the replay world");
    }

    auto& level = player.getLevel();
    lockReplayWorldRules(level.getGameRules());
    level.getLevelData().setDaylightCycle(DaylightCycle::LockTime);
    visuals::setReplayWorldEnvActive(true);
    enforceReplayWorldTime();

    if (mPendingRestoreTickAfterReload) {
        int const restoreTick = *mPendingRestoreTickAfterReload;
        mPendingRestoreTickAfterReload.reset();
        requestSeek(restoreTick);
    }
}

void ReplaySession::onLevelStartJoin() {
    mScreenModel.reset();
    if (mActive && mReplayWorldJoined) {
        stop();
        return;
    } else if (!mActive && mPendingReload) {
        getLogger().info("Cancelling pending replay reload because another world join started");
        clearPendingReloadState();
    }
    clearNetworkContext();
}

void ReplaySession::onLevelExit() {
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    if (mReplayLevelId.empty()) return;
    if (mCleanupState == CleanupState::None) {
        if (!mActive || !mReplayWorldJoined) return;
        mCleanupState = CleanupState::ReadyToDelete;
    } else if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState = CleanupState::ReadyToDelete;
    } else {
        return;
    }

    clearReplayData();
    mReplayWorldJoined = false;
    mCleanupWaitTicks  = 0;
}

void ReplaySession::onLevelJoinCancelled() {
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    mPendingRestoreTickAfterReload.reset();
    if (mReplayLevelId.empty() || mReplayWorldJoined) return;
    if (mCleanupState == CleanupState::None) {
        if (!mActive) return;
        mCleanupState = CleanupState::ReadyToDelete;
    } else if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState = CleanupState::ReadyToDelete;
    } else {
        return;
    }

    clearReplayData();
    mCleanupWaitTicks = 0;
}

bool ReplaySession::tryStartPendingReload(ClientInstance& client) {
    if (!mPendingReload || mActive || !mReplayLevelId.empty()) {
        return false;
    }

    auto const now = std::chrono::steady_clock::now();
    bool const showingBlockingScreen =
        client.isShowingLoadingScreen() || client.isShowingProgressScreen() || client.isShowingWorldProgressScreen();
    if (showingBlockingScreen) {
        mPendingReload->readySince.reset();
    } else if (!mPendingReload->readySince) {
        mPendingReload->readySince = now;
    }

    auto const   sceneStackHolder = client.getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    auto const   topScene         = client.getTopSceneType();
    bool const   onStartMenu =
        (static_cast<uint32_t>(topScene) & static_cast<uint32_t>(ui::SceneType::StartMenuScene)) != 0;
    bool const startMenuOnStack  = sceneStack && sceneStack->isOnSceneStack(ui::SceneType::StartMenuScene);
    int const  scheduledPopCount = sceneStack ? sceneStack->getScheduledPopCount() : 0;
    bool const popRateLimited =
        mPendingReload->lastPopAt
        && ((now - *mPendingReload->lastPopAt) < std::chrono::milliseconds(kPendingReloadPopCooldownMs));
    int64_t const elapsedMs =
        (!showingBlockingScreen && mPendingReload->readySince)
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - *mPendingReload->readySince).count()
            : 0;

    PendingReloadInputs const inputs{
        .showingBlockingScreen = showingBlockingScreen,
        .onStartMenu           = onStartMenu,
        .startMenuOnStack      = startMenuOnStack,
        .scheduledPopCount     = scheduledPopCount,
        .screenModelReady      = !mScreenModel.expired(),
        .popRateLimited        = popRateLimited,
        .elapsedMs             = elapsedMs,
    };

    switch (evaluatePendingReload(inputs)) {
    case PendingReloadAction::PopToStartMenu:
        mPendingReload->lastPopAt = now;
        getLogger().info(
            "Returning to start menu to complete replay reload (topScene=0x{:x})",
            static_cast<uint32_t>(topScene)
        );
        sceneStack->popScreensBackTo(ui::SceneType::StartMenuScene);
        return false;
    case PendingReloadAction::StartReplay: {
        auto reloadPath = std::move(mPendingReload->replayPath);
        mPendingReload.reset();
        if (!start(std::move(reloadPath))) {
            mPendingRestoreTickAfterReload.reset();
        }
        return true;
    }
    case PendingReloadAction::AbortTimeout:
        getLogger().error(
            "Aborting pending replay reload after timeout (topScene=0x{:x}, startMenuOnStack={}, "
            "screenModelExpired={})",
            static_cast<uint32_t>(topScene),
            startMenuOnStack,
            mScreenModel.expired()
        );
        clearPendingReloadState();
        return false;
    case PendingReloadAction::Wait:
        return false;
    }
    return false;
}

void ReplaySession::tryFinalizeWorldCleanup() {
    auto client = ll::service::getClientInstance();
    if (!client || !client->isLeaveGameDone() || client->hasLevel() || client->isWorldActive()) return;

    auto& game = client->getMinecraftGame_DEPRECATED();
    if (game.isInServer() || game.getServerInstance()) return;

    auto& cache          = game.getLevelListCache();
    auto  basePathBuffer = cache.getBasePath();
    auto  worldsPath     = std::filesystem::path(basePathBuffer.get());

    if (mCleanupState == CleanupState::None) {
        if (tryStartPendingReload(*client) || hasPendingReload()) return;
        if (mActive || !mReplayLevelId.empty() || mOrphanReplayWorldsScanned) return;

        std::error_code ec;
        auto            entries = std::filesystem::directory_iterator(worldsPath, ec);
        if (ec) {
            if (mCleanupWaitTicks++ == 0) {
                getLogger().error("Unable to scan for orphaned replay worlds: {}", ec.message());
            }
            return;
        }

        for (auto const& entry : entries) {
            if (!entry.is_directory(ec)) {
                if (ec) break;
                continue;
            }

            auto levelId = entry.path().filename().string();
            if (!isValidReplayLevelId(levelId)) continue;

            getLogger().debug("Found orphaned replay world {}; scheduling removal", levelId);
            mReplayLevelId    = std::move(levelId);
            mCleanupState     = CleanupState::ReadyToDelete;
            mCleanupWaitTicks = 0;
            break;
        }
        if (ec) {
            getLogger().error("Unable to finish scanning for orphaned replay worlds: {}", ec.message());
            return;
        }
        if (mCleanupState == CleanupState::None) {
            mOrphanReplayWorldsScanned = true;
            mCleanupWaitTicks          = 0;
            return;
        }
    }

    if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState      = CleanupState::ReadyToDelete;
        mReplayWorldJoined = false;
        mCleanupWaitTicks  = 0;
    }

    if (!isValidReplayLevelId(mReplayLevelId)) {
        if (mCleanupWaitTicks++ == 0) {
            getLogger().error("Refusing to remove invalid replay world id {}", mReplayLevelId);
        }
        return;
    }

    auto worldPath = worldsPath / mReplayLevelId;

    std::error_code ec;
    bool            worldFilesExist = std::filesystem::exists(worldPath, ec);
    if (ec) {
        if (mCleanupWaitTicks++ == 0) {
            getLogger().error("Unable to inspect replay world {}: {}", mReplayLevelId, ec.message());
        }
        return;
    }

    bool levelIsCached = cache.hasLevelWithId(mReplayLevelId);
    if (!levelIsCached && !worldFilesExist) {
        getLogger().debug("Removed replay world {}", mReplayLevelId);
        finishWorldCleanup();
        (void)tryStartPendingReload(*client);
        return;
    }

    if (mCleanupState == CleanupState::ReadyToDelete) {
        getLogger().debug("Removing replay world {}", mReplayLevelId);
        mCleanupState     = CleanupState::DeleteIssued;
        mCleanupWaitTicks = 0;
        try {
            cache.deleteLevel(mReplayLevelId);
        } catch (std::exception const& e) {
            getLogger().error("Unable to remove replay world {}: {}", mReplayLevelId, e.what());
        } catch (...) {
            getLogger().error("Unable to remove replay world {}", mReplayLevelId);
        }
        return;
    }

    ++mCleanupWaitTicks;
    if (mCleanupWaitTicks == REPLAY_WORLD_DELETE_TIMEOUT_TICKS) {
        getLogger().error("Replay world {} still exists after deletion was requested", mReplayLevelId);
    }
}

void ReplaySession::captureNetworkContext(LegacyClientNetworkHandler& handler) {
    if (mNetworkHandler == &handler) return;

    mNetworkHandler = &handler;
}

void ReplaySession::clearNetworkContext() { mNetworkHandler = nullptr; }

void ReplaySession::onLevelChunkHandled(ChunkPos const& pos, Dimension const& dimension) {
    if (mReplayDimension.load(std::memory_order_acquire) != &dimension) return;

    auto       chunk      = dimension.mChunkSource->getExistingChunk(pos);
    auto const loadState  = chunk ? chunk->mLoadState->load(std::memory_order_acquire) : ChunkState::Unloaded;
    bool const retainable = chunk && !chunk->mIsEmptyClientChunk && loadState == ChunkState::Loaded;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        auto             it = mPendingLevelChunks.find(pos);
        if (it == mPendingLevelChunks.end()) return;

        mPendingLevelChunks.erase(it);
        if (mCompletedLevelChunkPositions.emplace(pos).second) mNewlyCompletedLevelChunkPositions.emplace_back(pos);
        if (retainable) mRetainedReplayChunks.insert_or_assign(pos, chunk);
        else mRetainedReplayChunks.erase(pos);
        mChunkCompletionObserved.store(true, std::memory_order_release);
    }

    if (!retainable) {
        getLogger().warn(
            "Replay LevelChunk completion for ({}, {}) did not leave a loaded chunk in the replay ChunkSource "
            "(existing={}, empty={}, load_state={})",
            pos.x,
            pos.z,
            static_cast<bool>(chunk),
            chunk ? static_cast<bool>(chunk->mIsEmptyClientChunk) : false,
            chunk ? static_cast<int>(loadState) : -1
        );
    }
}

} // namespace playback::replay
