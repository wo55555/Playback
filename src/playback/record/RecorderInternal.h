#pragma once

#include "Recorder.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/world/ContainerID.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

class Actor;
class LocalPlayer;
class Packet;
class Player;

namespace playback::record::detail {

inline constexpr ActorRuntimeID RecordedPlayerRuntimeId{RecordedPlayerRuntimeIdValue};

inline constexpr auto ChunkRotationBarrierTimeout = std::chrono::milliseconds{8000};

constexpr int HudHotbarSlots = 36;
constexpr int HudArmorSlots  = 4;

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

struct RecorderPortLogger {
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

inline RecorderPortLogger getRecorderLogger() noexcept { return {}; }

struct LiveActorTransform {
    Vec3  position;
    Vec2  rotation;
    float headYaw;
    float bodyYaw;
};

[[nodiscard]] LiveActorTransform readLiveActorTransform(Actor const& actor);
void                             syncAddActorPacketTransform(Packet& packet, Actor const& actor);

[[nodiscard]] PlaybackCameraSample captureLocalCameraSample(LocalPlayer& player);

[[nodiscard]] std::shared_ptr<Packet> makeHudSlotPacket(ContainerID container, int slot, ItemStack const& item);
[[nodiscard]] std::shared_ptr<Packet> makeHudSelectedSlotPacket(Player& player);
[[nodiscard]] std::shared_ptr<Packet> makeHudAttributePacket(Player& player, ActorRuntimeID runtimeId);
[[nodiscard]] std::shared_ptr<Packet> makeHudGameTypePacket(Player& player, ActorUniqueID target);
[[nodiscard]] std::optional<int64_t>  heldMapId(ItemStack const& item);
[[nodiscard]] std::unique_ptr<Packet> makeHeldMapPacket(Player& player, int64_t mapId);

bool remapUniqueId(ActorUniqueID& id, ActorUniqueID source, ActorUniqueID target);
bool remapRecordedPlayerReferences(
    Packet&          packet,
    ActorUniqueID    sourceUniqueId,
    ActorRuntimeID   sourceRuntimeId,
    mce::UUID const& sourceUuid,
    ActorUniqueID    targetUniqueId,
    ActorRuntimeID   targetRuntimeId,
    mce::UUID const& targetUuid
);

} // namespace playback::record::detail
