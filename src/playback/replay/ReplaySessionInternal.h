#pragma once

#include "ReplaySession.h"

#include "playback/core/util/PathUtf8.h"
#include "playback/generated/SdkExports.h"
#include "playback/ports/PlatformHost.h"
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
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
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

template <typename T>
[[nodiscard]] inline decltype(auto) normalizeLogArg(T&& arg) {
    using Decayed = std::decay_t<T>;
    if constexpr (std::is_same_v<Decayed, std::filesystem::path>) {
        return playback::core::util::pathToUtf8(arg);
    } else if constexpr (std::is_same_v<Decayed, std::error_code>) {
        return arg.message();
    } else {
        return std::forward<T>(arg);
    }
}

struct PortLogger {
    template <typename First, typename... Rest>
    using FormatString = std::format_string<
        std::decay_t<decltype(normalizeLogArg(std::declval<First>()))>,
        std::decay_t<decltype(normalizeLogArg(std::declval<Rest>()))>...>;

    void trace(std::string_view message) const { ports::logMessage(ports::LogLevel::Trace, message); }
    template <typename First, typename... Rest>
    void trace(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            ports::LogLevel::Trace,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void debug(std::string_view message) const { ports::logMessage(ports::LogLevel::Debug, message); }
    template <typename First, typename... Rest>
    void debug(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            ports::LogLevel::Debug,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void info(std::string_view message) const { ports::logMessage(ports::LogLevel::Info, message); }
    template <typename First, typename... Rest>
    void info(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            ports::LogLevel::Info,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void warn(std::string_view message) const { ports::logMessage(ports::LogLevel::Warn, message); }
    template <typename First, typename... Rest>
    void warn(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            ports::LogLevel::Warn,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

    void error(std::string_view message) const { ports::logMessage(ports::LogLevel::Error, message); }
    template <typename First, typename... Rest>
    void error(FormatString<First, Rest...> fmt, First&& first, Rest&&... rest) const {
        logFormatted(
            ports::LogLevel::Error,
            fmt.get(),
            normalizeLogArg(std::forward<First>(first)),
            normalizeLogArg(std::forward<Rest>(rest))...
        );
    }

private:
    template <typename... Args>
    static void logFormatted(ports::LogLevel level, std::string_view fmt, Args&&... args) {
        ports::logMessage(level, std::vformat(fmt, std::make_format_args(args...)));
    }
};

inline PortLogger getLogger() noexcept { return {}; }

inline constexpr std::string_view ReplayLevelIdPrefix       = "__playback_replay_world__";
inline constexpr auto             OuterChunkInjectionBudget = std::chrono::milliseconds(4);
// Server teleport lands one eye height above the request; compensate so the feet agree.
inline constexpr float            kServerEyeHeight          = 1.62f;

// Tick of the last real step written into each player's PlayerBobComponent. A tick with no movement decays it.
extern std::unordered_map<int64_t, int> gReplayHandBobTick;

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
void cancelNativeMovementInterpolation(Actor& actor, Vec3 const& position, Vec2 const& rotation, float headYaw);

std::array<Attribute const*, 6> hudAttributes();
bool                            isHudAttribute(HashedString const& name);
bool                            isValidAttributeInstance(AttributeInstance const* ptr);
void                            updateAttributeValue(
    AttributeData const&          data,
    AttributeInstanceRef          instance,
    AttributeModificationContext& context
);

void forceFirstPersonCamera();
void popReplayScreen();

} // namespace playback::replay::detail
