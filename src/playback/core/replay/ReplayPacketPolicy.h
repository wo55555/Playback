#pragma once

#include "playback/core/protocol/PacketIds.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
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

[[nodiscard]] constexpr bool shouldApplyReplaySkin(
    bool hasValidSkin, bool isLocalPlayer, bool isLivePersona
) noexcept {
    return hasValidSkin && !isLocalPlayer && !isLivePersona;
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

[[nodiscard]] std::optional<std::string> replayBlockGeometryPath(std::string_view identifier);

inline constexpr std::array<std::string_view, 6> kReplayBlockTextureFaces{
    "north", "up", "south", "east", "west", "down"
};

template <typename Lookup>
[[nodiscard]] std::optional<std::string> selectReplayBlockTexture(Lookup&& lookup) {
    for (std::string_view face : kReplayBlockTextureFaces) {
        if (auto value = lookup(face); value && !value->empty()) {
            return std::string(*value);
        }
    }
    return std::nullopt;
}

enum class ReplayBlockPhase : std::uint8_t { Pending, Applying, Applied, Failed };

struct ReplayBlockRegistration {
    std::uint64_t    context{};
    std::uint64_t    generation{};
    std::string      levelId;
    ReplayBlockPhase phase{ReplayBlockPhase::Pending};
};

struct ReplayBlockLaunch {
    std::uint64_t context{};
    std::uint64_t generation{};
    bool          active{};
    bool          hasStart{};
    bool          applied{};
};

bool beginReplayBlockRegistration(
    ReplayBlockRegistration& state, ReplayBlockLaunch const& launch, std::string_view levelId
);

[[nodiscard]] bool tryApplyReplayBlocks(
    ReplayBlockRegistration& state, ReplayBlockLaunch const& launch, std::string_view levelId
) noexcept;

bool finishReplayBlockRegistration(
    ReplayBlockRegistration& state,
    std::uint64_t            context,
    std::uint64_t            generation,
    bool                     success,
    bool                     mutated
) noexcept;

struct ReplayAbilityFacts {
    bool noClip{};
    bool instabuild{};
    bool build{};
    bool mine{};
    bool anyEnabledBool{};
};

[[nodiscard]] std::int32_t resolveReplayAbilityGameType(
    ReplayAbilityFacts const& facts, std::int32_t worldDefault
) noexcept;

enum class ReplaySkinSource : std::uint8_t { Listed, Cached, TrustedDefault, Skip };

[[nodiscard]] constexpr ReplaySkinSource selectReplaySkinSource(
    bool listedUsable, bool cached, bool allowDefault, bool livePersona
) noexcept {
    if (livePersona) return ReplaySkinSource::Skip;
    if (listedUsable) return ReplaySkinSource::Listed;
    if (cached) return ReplaySkinSource::Cached;
    return allowDefault ? ReplaySkinSource::TrustedDefault : ReplaySkinSource::Skip;
}

enum class ReplayDispatchStep : std::uint8_t {
    ObserveHotbar,
    PreparePlayer,
    StageList,
    StageSkin,
    ResolveRemoval,
    RestoreMapBefore,
    Dispatch,
    Revalidate,
    EvictHeldMap,
    CommitSkins,
    CommitNames,
    RepairNametag,
    ApplySkin,
    BackfillMaps,
    RestoreMapAfter,
};

inline constexpr std::array kReplayEquipmentDispatchOrder{
    ReplayDispatchStep::ObserveHotbar,
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::Revalidate,
    ReplayDispatchStep::BackfillMaps,
};

inline constexpr std::array kReplayAddPlayerDispatchOrder{
    ReplayDispatchStep::PreparePlayer,
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::Revalidate,
    ReplayDispatchStep::EvictHeldMap,
    ReplayDispatchStep::CommitNames,
    ReplayDispatchStep::RepairNametag,
    ReplayDispatchStep::ApplySkin,
    ReplayDispatchStep::BackfillMaps,
};

inline constexpr std::array kReplaySetActorDataDispatchOrder{
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::Revalidate,
    ReplayDispatchStep::RepairNametag,
};

inline constexpr std::array kReplayPlayerListDispatchOrder{
    ReplayDispatchStep::StageList,
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::Revalidate,
    ReplayDispatchStep::CommitSkins,
    ReplayDispatchStep::CommitNames,
    ReplayDispatchStep::RepairNametag,
    ReplayDispatchStep::ApplySkin,
};

inline constexpr std::array kReplayPlayerSkinDispatchOrder{
    ReplayDispatchStep::StageSkin,
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::Revalidate,
    ReplayDispatchStep::CommitSkins,
    ReplayDispatchStep::ApplySkin,
};

inline constexpr std::array kReplayMapDataDispatchOrder{
    ReplayDispatchStep::RestoreMapBefore,
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::RestoreMapAfter,
};

inline constexpr std::array kReplayRemoveActorDispatchOrder{
    ReplayDispatchStep::ResolveRemoval,
    ReplayDispatchStep::Dispatch,
    ReplayDispatchStep::Revalidate,
    ReplayDispatchStep::EvictHeldMap,
};

inline constexpr std::array kReplayStandardDispatchOrder{
    ReplayDispatchStep::Dispatch,
};

[[nodiscard]] constexpr std::span<ReplayDispatchStep const> replayDispatchOrder(
    ReplayPacketRoute route, bool removeActor
) noexcept {
    switch (route) {
    case ReplayPacketRoute::EquipmentAndMap:
        return kReplayEquipmentDispatchOrder;
    case ReplayPacketRoute::AddPlayer:
        return kReplayAddPlayerDispatchOrder;
    case ReplayPacketRoute::SetActorData:
        return kReplaySetActorDataDispatchOrder;
    case ReplayPacketRoute::PlayerList:
        return kReplayPlayerListDispatchOrder;
    case ReplayPacketRoute::PlayerSkin:
        return kReplayPlayerSkinDispatchOrder;
    case ReplayPacketRoute::MapData:
        return kReplayMapDataDispatchOrder;
    case ReplayPacketRoute::Standard:
        return removeActor ? std::span<ReplayDispatchStep const>(kReplayRemoveActorDispatchOrder)
                           : std::span<ReplayDispatchStep const>(kReplayStandardDispatchOrder);
    case ReplayPacketRoute::RejectInvalid:
    default:
        return {};
    }
}

enum class ReplayHeldMapTarget : std::uint8_t { None, Local, EquipmentActor, AddedPlayer };

struct ReplayHeldMapPlan {
    ReplayHeldMapTarget target{ReplayHeldMapTarget::None};
    bool                observe{};
    bool                evict{};
    bool                reset{};
    bool                clearSession{};
};

[[nodiscard]] constexpr ReplayHeldMapPlan planReplayHeldMap(
    std::uint16_t id, bool injected, bool current, bool sameSession
) noexcept {
    namespace PacketIds = protocol::PacketIds;
    if (!injected || !current) return {};
    bool const isEquipmentEvent = id == PacketIds::PlayerEquipment || id == PacketIds::MobArmorEquipment
        || id == PacketIds::UpdateAttributes || id == PacketIds::AddPlayer || id == PacketIds::AddActor
        || id == PacketIds::AddItemActor || id == PacketIds::AddPainting || id == PacketIds::RemoveActor
        || id == PacketIds::Respawn;
    if (isEquipmentEvent) {
        if (!sameSession) return {.clearSession = true};
        ReplayHeldMapPlan plan{.observe = true, .evict = id == PacketIds::AddPlayer || id == PacketIds::RemoveActor};
        if (id == PacketIds::PlayerEquipment) {
            plan.target = ReplayHeldMapTarget::EquipmentActor;
        } else if (id == PacketIds::AddPlayer) {
            plan.target = ReplayHeldMapTarget::AddedPlayer;
            plan.reset  = true;
        }
        return plan;
    }
    switch (id) {
    case 48:
    case 49:
    case 50:
        return sameSession ? ReplayHeldMapPlan{.target = ReplayHeldMapTarget::Local} : ReplayHeldMapPlan{};
    default:
        return {};
    }
}

class HeldMapBackfillTracker {
public:
    using MapId = std::optional<std::int64_t>;
    using Hands = std::array<MapId, 2>;

    // Each hand requests its own full packet, even when both hold the same map.
    [[nodiscard]] Hands update(MapId mainHand, MapId offHand) noexcept {
        Hands const current{mainHand, offHand};
        Hands       requests{};
        for (std::size_t hand = 0; hand < current.size(); ++hand) {
            if (current[hand] != mLast[hand]) requests[hand] = current[hand];
        }
        mLast = current;
        return requests;
    }

    void reset() noexcept { mLast = {}; }

private:
    Hands mLast{};
};

template <typename Cache>
HeldMapBackfillTracker::Hands updateReplayHeldMaps(
    Cache&                        cache,
    std::uint64_t                 actorKey,
    HeldMapBackfillTracker::MapId mainId,
    HeldMapBackfillTracker::MapId offId,
    bool                          reset
) {
    bool const hasMap = mainId.has_value() || offId.has_value();
    if (reset || !hasMap) cache.erase(actorKey);
    if (!shouldTrackHeldMapActor(cache.size(), cache.contains(actorKey), hasMap)) return {};
    return cache[actorKey].update(mainId, offId);
}

} // namespace playback::core::replay
