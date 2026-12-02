#pragma once

#include "Recorder.h"
#include "playback/ports/PortLogger.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/world/ContainerID.h"
#include "mc/world/item/ItemStack.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>

class Actor;
class LocalPlayer;
class Packet;
class Player;

namespace playback::record {

struct Recorder::HudItemCache {
    std::array<ItemStack, 41> items{};
};

} // namespace playback::record

namespace playback::record::detail {

inline constexpr ActorRuntimeID RecordedPlayerRuntimeId{RecordedPlayerRuntimeIdValue};

inline constexpr auto ChunkRotationBarrierTimeout = std::chrono::milliseconds{8000};

constexpr int HudHotbarSlots = 36;
constexpr int HudArmorSlots  = 4;

using RecorderPortLogger = playback::ports::PortLogger;

[[nodiscard]] inline RecorderPortLogger const& getRecorderLogger() noexcept { return playback::ports::portLogger(); }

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
