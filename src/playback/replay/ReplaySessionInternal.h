#pragma once

#include "ReplaySession.h"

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

#include <zip.h>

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
    size_t                     diverted{};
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
    bool                        forceWrite{};
};

namespace playback::replay::detail {

using PortLogger = playback::ports::PortLogger;

[[nodiscard]] inline PortLogger const& getLogger() noexcept { return playback::ports::portLogger(); }

[[nodiscard]] inline std::optional<std::string> readArchiveEntry(
    zip_t*             archive,
    std::string const& name,
    size_t             maxBytes = 64u * 1024u * 1024u
) {
    if (!archive) return std::nullopt;
    zip_stat_t stat;
    zip_stat_init(&stat);
    if (zip_stat(archive, name.c_str(), 0, &stat) != 0) return std::nullopt;
    if ((stat.valid & ZIP_STAT_SIZE) == 0 || stat.size > static_cast<zip_uint64_t>(maxBytes)) return std::nullopt;

    auto* file = zip_fopen(archive, name.c_str(), 0);
    if (!file) return std::nullopt;

    std::string data(static_cast<size_t>(stat.size), '\0');
    size_t      offset = 0;
    while (offset < data.size()) {
        auto const read = zip_fread(file, data.data() + offset, data.size() - offset);
        if (read <= 0) {
            zip_fclose(file);
            return std::nullopt;
        }
        offset += static_cast<size_t>(read);
    }

    zip_fclose(file);
    return data;
}

inline constexpr std::string_view ReplayLevelIdPrefix       = "__playback_replay_world__";
inline constexpr int32_t          kFirstCustomDimensionId   = 1000;
inline constexpr auto             OuterChunkInjectionBudget = std::chrono::milliseconds(4);
// Server teleport lands one eye height above the request; compensate so the feet agree.
inline constexpr float            kServerEyeHeight          = 1.62f;

[[nodiscard]] inline bool isValidRecordedHeightRange(int32_t minimum, int32_t maximum) noexcept {
    auto const height = static_cast<int64_t>(maximum) - static_cast<int64_t>(minimum);
    return minimum >= std::numeric_limits<short>::min() && maximum <= std::numeric_limits<short>::max()
        && minimum % 16 == 0 && maximum > minimum && height % 16 == 0;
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

// Tick of the last real step written into each player's PlayerBobComponent. A tick with no movement decays it.
extern std::unordered_map<int64_t, int> gReplayHandBobTick;

// Per-actor limb-swing state advanced once per replay tick so native client ticks cannot zero mWalkAnimSpeed
// between replay ticks (especially during slow motion, pause, or before movement packets apply).
struct ReplayWalkAnimationState {
    float speedOld{0.0f};
    float speedNew{0.0f};
    float pos{0.0f};
    int   lastTick{-1};
};
extern std::unordered_map<int64_t, ReplayWalkAnimationState> gReplayWalkAnimState;

// A remote player's inventory is never sent to clients; only the held item and its hotbar slot are (MobEquipment).
// The slots seen so far are kept per runtime id so a followed player's hotbar can be shown.
struct ReplayHotbar {
    std::array<ItemStack, 9> items{};
    int                      selected{-1};
};
extern std::unordered_map<uint64_t, ReplayHotbar> gReplayHotbars;

struct InjectionReset {
    std::atomic<Packet const*>& injecting;
    ~InjectionReset() { injecting.store(nullptr, std::memory_order_release); }
};

inline visuals::EntityRenderPosition replayRenderPosition(Vec3 const& position) {
    return {position.x, position.y, position.z};
}

template <class ActorT = Actor>
Vec3 actorEyePos(ActorT const& actor) {
    if constexpr (requires { actor.getEyePos(); }) {
        return actor.getEyePos();
    } else {
        return actor.getAttachPos(SharedTypes::Legacy::ActorLocation::Eyes);
    }
}

template <class ActorT = Actor>
bool isActorRiding(ActorT const& actor) {
    if constexpr (requires { actor.isRiding(); }) {
        return actor.isRiding();
    } else {
        return actor.isRiding(nullptr);
    }
}

template <class MovePktT = MovePlayerPacket>
void setMovePlayerTeleportData(MovePktT& move) {
    if constexpr (requires { move.mTeleportData; }) {
        using OptT  = std::remove_cvref_t<decltype(*move.mTeleportData)>;
        using DataT = typename OptT::value_type;
        move.mTeleportData = DataT{0, -1};
    }
}

template <class PlayerT = Player>
BaseAttributeMap* mutableAttributesOf(PlayerT& observer) {
    if constexpr (requires { static_cast<BaseAttributeMap*>(observer.getAttributes().get()); }) {
        return observer.getAttributes().get();
    } else {
        auto* component = observer.getEntityContext().template tryGetComponent<AttributesComponent>().as_ptr();
        return component ? &*component->mAttributes : nullptr;
    }
}

template <class MapT = BaseAttributeMap>
AttributeInstanceRef mutableAttributeInstance(MapT& attributes, Attribute const& attribute) {
    if constexpr (requires { attributes.getMutableInstance(attribute); }) {
        return attributes.getMutableInstance(attribute);
    } else if constexpr (requires { attributes.getMutableInstance(*attribute.mName); }) {
        return attributes.getMutableInstance(*attribute.mName);
    } else {
        return attributes.getMutableInstance(attribute.mIDValue);
    }
}

std::optional<visuals::EntityRenderKey> replayEntityRenderKey(Level const& level, ActorUniqueID id);
visuals::EntityRenderPose               replayRenderPose(Actor const& actor);
void syncReplayRenderTransform(Actor& actor, Vec3 const& position, Vec2 const& rotation);
std::vector<visuals::EntityRenderTarget> collectEntityRenderTargets(
    Level&                                                             level,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& renderKeys
);

void lockReplayWorldRules(GameRules& gameRules);
void resetReplayWalkAnimation(Actor& actor, std::optional<visuals::EntityRenderKey> renderKey = std::nullopt);
void advanceReplayWalkAnimation(
    Actor&                                  actor,
    float                                   horizontalDistance,
    bool                                    riding,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey = std::nullopt
);
void decayIdleReplayWalkAnimation(
    Level&                                                             level,
    Actor const*                                                       replayPlayer,
    std::unordered_set<ActorUniqueID> const&                           recordedEntityIds,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& entityRenderKeys,
    int                                                                tick
);
void pinReplayEntityHeadRotation(Actor& actor, float headYaw, float bodyYaw);
void applyReplayEntityMovement(
    Actor&                                  actor,
    Vec3 const&                             position,
    visuals::EntityRenderPose const&        previousPose,
    Vec2 const&                             rotation,
    float                                   headYaw,
    bool                                    onGround,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey = std::nullopt
);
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
);
void cancelNativeMovementInterpolation(Actor& actor, Vec3 const& position, Vec2 const& rotation, float headYaw);
void updateReplayHandBob(Actor& actor, float horizontalSpeed);
void updateReplayGlidingTicks(Player& player, bool snapToFull);

std::array<Attribute const*, 6> hudAttributes();
bool                            isHudAttribute(HashedString const& name);
bool                            isValidAttributeInstance(AttributeInstance const* ptr);
void                            updateAttributeValue(
    AttributeData const&          data,
    AttributeInstanceRef          instance,
    AttributeModificationContext& context
);
void applyHudAttribute(BaseAttributeMap& attributes, AttributeData const& data, AttributeInstanceRef instance);

void forceFirstPersonCamera();
bool isContainerScreenOpener(MinecraftPacketIds packetId);
void popReplayScreen();

} // namespace playback::replay::detail
