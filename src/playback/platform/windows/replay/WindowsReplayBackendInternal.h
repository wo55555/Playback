#pragma once

#include "playback/platform/windows/replay/WindowsReplayBackend.h"

#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/ports/PortLogger.h"
#include "playback/visuals/ReplayEntityInterpolator.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/entity/components/AttributesComponent.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeInstanceConstRef.h"
#include "mc/world/attribute/AttributeInstanceRef.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#include "mc/world/item/ItemStack.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class AttributeData;
class AttributeInstance;
class AttributeModificationContext;
class GameRules;
class Level;
class Packet;

namespace playback::platform::windows::replay {

// Complete before WindowsReplayBackend's destructor so the saved hotbar can be freed.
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

// A remote player's inventory is never sent to clients; only the held item and its hotbar slot are (MobEquipment).
// The slots seen so far are kept per runtime id so a followed player's hotbar can be shown.
struct ReplayHotbar {
    std::array<::ItemStack, 9> items{};
    int                        selected{-1};
};

struct ReplayHotbarStore {
    std::unordered_map<uint64_t, ReplayHotbar> entries;

    void clear() noexcept { entries.clear(); }
};

namespace detail {

using PortLogger = playback::ports::PortLogger;
using playback::platform::windows::replay::FollowedHudMirror;
using playback::platform::windows::replay::ReplayHotbar;
using playback::platform::windows::replay::ReplayHotbarStore;
using playback::platform::windows::replay::ReplayWalkAnimationState;

[[nodiscard]] inline PortLogger const& getLogger() noexcept { return playback::ports::portLogger(); }

inline constexpr std::string_view kReplayLevelIdPrefix       = "__playback_replay_world__";
inline constexpr int32_t          kFirstCustomDimensionId    = 1000;
inline constexpr auto             kOuterChunkInjectionBudget = std::chrono::milliseconds(4);
// Server teleport lands one eye height above the request; compensate so the feet agree.
inline constexpr float kServerEyeHeight = 1.62f;

[[nodiscard]] constexpr bool isValidRecordedHeightRange(int32_t minimum, int32_t maximum) noexcept {
    return playback::core::replay::isValidRecordedHeightRange(minimum, maximum);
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
    if constexpr (requires { def.mDimensionType; }) {
        def.mDimensionType = targetType;
    } else {
        (void)targetType;
    }
}

struct InjectionReset {
    std::atomic<Packet const*>& injecting;
    ~InjectionReset() { injecting.store(nullptr, std::memory_order_release); }
};

[[nodiscard]] inline visuals::EntityRenderPosition replayRenderPosition(Vec3 const& position) {
    return {position.x, position.y, position.z};
}

template <class ActorT = Actor>
[[nodiscard]] Vec3 actorEyePos(ActorT const& actor) {
    if constexpr (requires { actor.getEyePos(); }) {
        return actor.getEyePos();
    } else {
        return actor.getAttachPos(SharedTypes::Legacy::ActorLocation::Eyes);
    }
}

template <class ActorT = Actor>
[[nodiscard]] bool isActorRiding(ActorT const& actor) {
    if constexpr (requires { actor.isRiding(); }) {
        return actor.isRiding();
    } else {
        return actor.isRiding(nullptr);
    }
}

template <class MovePktT = MovePlayerPacket>
void setMovePlayerTeleportData(MovePktT& move) {
    if constexpr (requires { move.mTeleportData; }) {
        using OptT         = std::remove_cvref_t<decltype(*move.mTeleportData)>;
        using DataT        = typename OptT::value_type;
        move.mTeleportData = DataT{0, -1};
    }
}

template <class PlayerT = Player>
[[nodiscard]] BaseAttributeMap* mutableAttributesOf(PlayerT& observer) {
    if constexpr (requires { static_cast<BaseAttributeMap*>(observer.getAttributes().get()); }) {
        return observer.getAttributes().get();
    } else {
        auto* component = observer.getEntityContext().template tryGetComponent<AttributesComponent>().as_ptr();
        return component ? &*component->mAttributes : nullptr;
    }
}

template <class MapT = BaseAttributeMap>
[[nodiscard]] AttributeInstanceRef mutableAttributeInstance(MapT& attributes, Attribute const& attribute) {
    if constexpr (requires { attributes.getMutableInstance(attribute); }) {
        return attributes.getMutableInstance(attribute);
    } else if constexpr (requires { attributes.getMutableInstance(*attribute.mName); }) {
        return attributes.getMutableInstance(*attribute.mName);
    } else {
        return attributes.getMutableInstance(attribute.mIDValue);
    }
}

[[nodiscard]] std::optional<visuals::EntityRenderKey> replayEntityRenderKey(Level const& level, ActorUniqueID id);
[[nodiscard]] visuals::EntityRenderPose               replayRenderPose(Actor const& actor);
void syncReplayRenderTransform(Actor& actor, Vec3 const& position, Vec2 const& rotation);
[[nodiscard]] std::vector<visuals::EntityRenderTarget>
collectEntityRenderTargets(Level& level, std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& renderKeys);

void lockReplayWorldRules(GameRules& gameRules);
void resetReplayWalkAnimation(
    Actor&                                                 actor,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    std::optional<visuals::EntityRenderKey>                renderKey = std::nullopt
);
void advanceReplayWalkAnimation(
    Actor&                                                 actor,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    float                                                  horizontalDistance,
    bool                                                   riding,
    int                                                    tick,
    std::optional<visuals::EntityRenderKey>                renderKey = std::nullopt
);
void decayIdleReplayWalkAnimation(
    Level&                                                             level,
    Actor const*                                                       replayPlayer,
    std::unordered_set<ActorUniqueID> const&                           recordedEntityIds,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& entityRenderKeys,
    std::unordered_map<int64_t, ReplayWalkAnimationState>&             walkAnimations,
    int                                                                tick
);
void pinReplayEntityHeadRotation(Actor& actor, float headYaw, float bodyYaw);
void applyReplayEntityMovement(
    Actor&                                                 actor,
    Vec3 const&                                            position,
    visuals::EntityRenderPose const&                       previousPose,
    Vec2 const&                                            rotation,
    float                                                  headYaw,
    bool                                                   onGround,
    int                                                    tick,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    std::unordered_map<int64_t, int>&                      handBobTicks,
    std::optional<visuals::EntityRenderKey>                renderKey = std::nullopt
);
void applyReplayRidingMovement(
    Actor&                                                 actor,
    Vec3 const&                                            position,
    Vec2 const&                                            rotation,
    float                                                  headYaw,
    float                                                  bodyYaw,
    bool                                                   onGround,
    bool                                                   snapMovement,
    int                                                    tick,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations,
    std::unordered_map<int64_t, int>&                      handBobTicks,
    std::optional<visuals::EntityRenderKey>                renderKey = std::nullopt
);
void cancelNativeMovementInterpolation(
    Actor&                                                 actor,
    Vec3 const&                                            position,
    Vec2 const&                                            rotation,
    float                                                  headYaw,
    std::unordered_map<int64_t, ReplayWalkAnimationState>& walkAnimations
);
void updateReplayHandBob(Actor& actor, float horizontalSpeed);
void updateReplayGlidingTicks(Player& player, bool snapToFull);

[[nodiscard]] std::array<Attribute const*, 6> hudAttributes();
[[nodiscard]] bool                            isHudAttribute(HashedString const& name);
[[nodiscard]] bool                            isValidAttributeInstance(AttributeInstance const* ptr);
void                                          updateAttributeValue(
                                             AttributeData const&          data,
                                             AttributeInstanceRef          instance,
                                             AttributeModificationContext& context
                                         );
void applyHudAttribute(BaseAttributeMap& attributes, AttributeData const& data, AttributeInstanceRef instance);

void               forceFirstPersonCamera();
[[nodiscard]] bool isContainerScreenOpener(MinecraftPacketIds packetId);
void               popReplayScreen();

} // namespace detail

} // namespace playback::platform::windows::replay
