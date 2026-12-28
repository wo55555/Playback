#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace playback::core::replay {

inline constexpr int         kSeekParticleWindowTicks = 40;
inline constexpr std::size_t kMaxHeldMapTrackedActors = 256;

enum class ReplayPacketRoute : std::uint8_t {
    RejectInvalid,
    Standard,
    EquipmentAndMap,
    AddPlayer,
    SetActorData,
    PlayerList,
    PlayerSkin,
    MapData,
};

[[nodiscard]] ReplayPacketRoute classifyReplayPacketRoute(std::uint16_t packetId) noexcept;

[[nodiscard]] bool shouldTrackHeldMapActor(
    std::size_t trackedCount,
    bool        alreadyTracked,
    bool        hasAnyHeldMap,
    std::size_t cap = kMaxHeldMapTrackedActors
) noexcept;

[[nodiscard]] bool shouldEvictHeldMapOnPacket(std::uint16_t packetId) noexcept;

[[nodiscard]] bool shouldObserveReplayHotbarSlot(
    std::uint16_t packetId, std::uint8_t containerId, std::int32_t selectedSlot
) noexcept;

[[nodiscard]] constexpr bool shouldTrustReplaySkin(bool validRgbaDimensions, bool isLivePersona) noexcept {
    return validRgbaDimensions && !isLivePersona;
}

enum class ReplayNametagRepairAction : std::uint8_t { KeepLive, ApplyResolvedName, ReplaceFallbackWithValidName };

[[nodiscard]] ReplayNametagRepairAction planReplayNametagRepair(
    std::string_view liveTag, std::string_view candidateName, std::int64_t actorUniqueId
) noexcept;

// The caller also checks whether chunk injection is holding replay.
[[nodiscard]] constexpr bool isBulkSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek) noexcept {
    return !exportSeek && currentTick < static_cast<int64_t>(targetTick) - kSeekParticleWindowTicks;
}

[[nodiscard]] constexpr bool isInSeekParticleWindow(int currentTick, int targetTick, bool exportSeek) noexcept {
    return !exportSeek && targetTick >= 0 && currentTick >= targetTick - kSeekParticleWindowTicks;
}

[[nodiscard]] bool isTransientLevelEventId(int32_t eventId) noexcept;

[[nodiscard]] bool isTransientParticleLevelEventId(int32_t eventId) noexcept;
[[nodiscard]] bool isSeekParticlePacket(uint16_t packetId, std::string_view payload) noexcept;

[[nodiscard]] bool
shouldDropPacketDuringSeekCatchUp(uint16_t packetId, std::string_view payload, bool allowParticles = false) noexcept;

[[nodiscard]] bool
shouldDropCrossVersionBlockEdit(uint16_t packetId, bool crossVersionMode, uint8_t storageVersion) noexcept;

[[nodiscard]] bool isSnapshotImmediateGamePacket(uint16_t packetId, std::string_view payload) noexcept;

enum class ReplayBlockSource : std::uint8_t { Skip, Slot, FullInventory, HeldEquipment };

[[nodiscard]] constexpr ReplayBlockSource planReplayBlockSource(
    bool hasItem, bool sameSession, bool hasSlot, bool hasFull
) noexcept {
    if (!hasItem || !sameSession) return ReplayBlockSource::Skip;
    if (hasSlot) return ReplayBlockSource::Slot;
    return hasFull ? ReplayBlockSource::FullInventory : ReplayBlockSource::HeldEquipment;
}

[[nodiscard]] constexpr bool matchesReplayBlockItem(
    int              liveId,
    int              observedId,
    unsigned         count,
    unsigned         liveDamage,
    unsigned         observedDamage,
    std::string_view liveExtra,
    std::string_view observedExtra
) noexcept {
    return liveId != 0 && liveId == observedId && count != 0 && liveDamage == observedDamage
        && liveExtra == observedExtra;
}

[[nodiscard]] constexpr bool shouldProbeReplayHeldBlock(
    bool hasBlockId, bool sameActor, bool mainInventory, bool selectedSlotMatches
) noexcept {
    return !hasBlockId && sameActor && mainInventory && selectedSlotMatches;
}

[[nodiscard]] constexpr bool shouldSynthesizeReplayPlayer(bool player, bool hasAddPlayer) noexcept {
    return player && !hasAddPlayer;
}

enum class ReplaySpawnEncoding : std::uint8_t { Native, Core, Failed };

[[nodiscard]] constexpr ReplaySpawnEncoding planReplaySpawnEncoding(bool nativeEmpty, bool coreEmpty) noexcept {
    if (!nativeEmpty) return ReplaySpawnEncoding::Native;
    return !coreEmpty ? ReplaySpawnEncoding::Core : ReplaySpawnEncoding::Failed;
}

enum class ReplayHeldSource : std::uint8_t { LiveLocal, LiveRemote, Air, Failed };

[[nodiscard]] constexpr ReplayHeldSource planReplaySpawnHeld(bool remote, bool resolved) noexcept {
    if (resolved) return remote ? ReplayHeldSource::LiveRemote : ReplayHeldSource::LiveLocal;
    return remote ? ReplayHeldSource::Air : ReplayHeldSource::Failed;
}

enum class ReplayHudPath : std::uint8_t { ObservedAndLive, LiveOnly };

enum class ReplayHudStage : std::uint8_t {
    ObservedInventory,
    ObservedEquipment,
    EquipmentSlots,
    LiveArmor,
    Inventory,
    Armor,
    Offhand,
    Hotbar,
    Attributes,
    MainHand,
    OffhandEquipment,
    ArmorEquipment,
    OtherEquipment,
    Metadata,
};

inline constexpr std::array kReplayObservedAndLiveHudOrder{
    ReplayHudStage::ObservedInventory,
    ReplayHudStage::ObservedEquipment,
    ReplayHudStage::EquipmentSlots,
    ReplayHudStage::LiveArmor,
    ReplayHudStage::Inventory,
    ReplayHudStage::Hotbar,
    ReplayHudStage::MainHand,
    ReplayHudStage::Metadata,
};

inline constexpr std::array kReplayLiveOnlyHudOrder{
    ReplayHudStage::Inventory,
    ReplayHudStage::Armor,
    ReplayHudStage::Offhand,
    ReplayHudStage::Hotbar,
    ReplayHudStage::Attributes,
    ReplayHudStage::MainHand,
    ReplayHudStage::OffhandEquipment,
    ReplayHudStage::ArmorEquipment,
    ReplayHudStage::OtherEquipment,
};

[[nodiscard]] constexpr std::span<ReplayHudStage const> replayHudOrder(ReplayHudPath path) noexcept {
    if (path == ReplayHudPath::ObservedAndLive) return kReplayObservedAndLiveHudOrder;
    return kReplayLiveOnlyHudOrder;
}

[[nodiscard]] constexpr bool shouldFillReplayHudSlot(
    bool sameActor, bool armor, bool offhand, bool explicitSlot
) noexcept {
    return sameActor && (armor || offhand) && !explicitSlot;
}

struct ReplayArmorPlan {
    bool         readLive{};
    std::uint8_t fillMask{};
    bool         emitEquipment{};
    bool         airBody{};
};

[[nodiscard]] constexpr ReplayArmorPlan planReplayArmor(
    bool hasPacket, std::uint8_t covered, std::uint8_t valid
) noexcept {
    bool const emitEquipment = !hasPacket && (valid & 15u) == 15u;
    return {
        .readLive      = !hasPacket || (covered & 15u) != 15u,
        .fillMask      = static_cast<std::uint8_t>(valid & ~covered & 15u),
        .emitEquipment = emitEquipment,
        .airBody       = emitEquipment && (valid & 16u) == 0u,
    };
}

[[nodiscard]] constexpr bool canSkipReplayHudFailure(ReplayHudStage stage) noexcept {
    return stage == ReplayHudStage::LiveArmor;
}

[[nodiscard]] constexpr bool includeReplayOtherEquipment(
    bool localSnapshot, bool sameUid, bool alive, bool player, bool mob, bool spawnable
) noexcept {
    return localSnapshot && !sameUid && alive && (player || (mob && spawnable));
}

} // namespace playback::core::replay
