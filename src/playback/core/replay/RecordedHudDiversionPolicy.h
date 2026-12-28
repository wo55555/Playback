#pragma once

#include "playback/core/replay/ReplayActorAnimPolicy.h"

#include <algorithm>
#include <cstdint>

namespace playback::core::replay {

inline constexpr std::uint32_t kHudContainerInventory       = 0;
inline constexpr std::uint32_t kHudContainerOffhand         = 119;
inline constexpr std::uint32_t kHudContainerArmor           = 120;
inline constexpr std::uint32_t kHudOffhandSlotCount         = 1;
inline constexpr std::uint32_t kHudMaxInventoryContentCount = 256;

enum class HudDiversionOutcome : std::uint8_t { FallThrough, Diverted, Failed };

enum class HudDiversionKind : std::uint8_t { None, Hotbar, Armor, Offhand };

[[nodiscard]] constexpr bool isHudDivertedContainer(std::uint32_t containerId) noexcept {
    return containerId == kHudContainerInventory || containerId == kHudContainerArmor
        || containerId == kHudContainerOffhand;
}

[[nodiscard]] constexpr std::uint32_t hudDivertedSlotCapacity(std::uint32_t containerId) noexcept {
    switch (containerId) {
    case kHudContainerInventory: return static_cast<std::uint32_t>(kHotbarSlotCount);
    case kHudContainerArmor: return static_cast<std::uint32_t>(kArmorSlotCount);
    case kHudContainerOffhand: return kHudOffhandSlotCount;
    default: return 0;
    }
}

[[nodiscard]] constexpr HudDiversionKind
classifyInventorySlotDiversion(std::uint32_t containerId, std::uint32_t slot) noexcept {
    if (containerId == kHudContainerInventory && slot < static_cast<std::uint32_t>(kHotbarSlotCount)) {
        return HudDiversionKind::Hotbar;
    }
    if (containerId == kHudContainerArmor && slot < static_cast<std::uint32_t>(kArmorSlotCount)) {
        return HudDiversionKind::Armor;
    }
    if (containerId == kHudContainerOffhand && slot == 0) {
        return HudDiversionKind::Offhand;
    }
    return HudDiversionKind::None;
}

[[nodiscard]] constexpr bool shouldDivertInventorySlot(std::uint32_t containerId, std::uint32_t slot) noexcept {
    return classifyInventorySlotDiversion(containerId, slot) != HudDiversionKind::None;
}

[[nodiscard]] constexpr bool shouldDivertPlayerHotbar(std::uint32_t containerId, bool shouldSelectSlot) noexcept {
    return containerId == kHudContainerInventory && shouldSelectSlot;
}

[[nodiscard]] constexpr int clampDivertedHotbarSlot(std::int64_t selectedSlot) noexcept {
    return static_cast<int>(std::clamp<std::int64_t>(selectedSlot, 0, kHotbarSlotCount - 1));
}

struct PlayerHotbarDiversionPlan {
    HudDiversionOutcome outcome{HudDiversionOutcome::FallThrough};
    int                 clampedSelected{-1};
};

[[nodiscard]] constexpr PlayerHotbarDiversionPlan evaluatePlayerHotbarDiversion(
    std::uint32_t containerId,
    std::uint8_t  shouldSelectFlag,
    std::int64_t  selectedSlot,
    bool          trailingBytesEmpty = true
) noexcept {
    if (!trailingBytesEmpty || shouldSelectFlag > 1) {
        return {HudDiversionOutcome::Failed, -1};
    }
    if (!shouldDivertPlayerHotbar(containerId, shouldSelectFlag == 1)) {
        return {HudDiversionOutcome::FallThrough, -1};
    }
    return {HudDiversionOutcome::Diverted, clampDivertedHotbarSlot(selectedSlot)};
}

struct InventoryContentSplitPlan {
    HudDiversionOutcome outcome{HudDiversionOutcome::FallThrough};
    HudDiversionKind    kind{HudDiversionKind::None};
    std::uint32_t       divertedCount{};
    std::uint32_t       forwardedBegin{};
    std::uint32_t       forwardedCount{};

    [[nodiscard]] constexpr bool hasForwardedSlots() const noexcept { return forwardedCount != 0; }
};

[[nodiscard]] constexpr InventoryContentSplitPlan planInventoryContentDiversion(
    std::uint32_t containerId,
    std::uint32_t slotCount,
    std::uint32_t maxSlotCount = kHudMaxInventoryContentCount
) noexcept {
    if (!isHudDivertedContainer(containerId)) {
        return {};
    }
    if (containerId == kHudContainerArmor && slotCount < static_cast<std::uint32_t>(kArmorSlotCount)) {
        // Fail-closed: reject empty or truncated armor payloads instead of falling through or partially updating baselines.
        return {HudDiversionOutcome::Failed};
    }
    if (slotCount == 0) {
        return {};
    }
    if (slotCount > maxSlotCount) {
        return {HudDiversionOutcome::Failed};
    }
    HudDiversionKind kind          = HudDiversionKind::None;
    std::uint32_t    divertedCount = 0;
    if (containerId == kHudContainerInventory) {
        kind          = HudDiversionKind::Hotbar;
        divertedCount = std::min(slotCount, static_cast<std::uint32_t>(kHotbarSlotCount));
    } else if (containerId == kHudContainerArmor) {
        kind          = HudDiversionKind::Armor;
        divertedCount = static_cast<std::uint32_t>(kArmorSlotCount);
    } else {
        kind          = HudDiversionKind::Offhand;
        divertedCount = kHudOffhandSlotCount;
    }
    return {
        .outcome        = HudDiversionOutcome::Diverted,
        .kind           = kind,
        .divertedCount  = divertedCount,
        .forwardedBegin = divertedCount,
        .forwardedCount = slotCount - divertedCount,
    };
}

} // namespace playback::core::replay
