#pragma once

#include "playback/core/replay/ReplayActorAnimPolicy.h"

#include "mc/deps/core/string/HashedString.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/world/item/ItemStack.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace playback::platform::windows::replay {

// MobEquipment exposes only the remote player's held item and slot. Retain observed slots by runtime id.
struct ReplayHotbar {
    std::array<::ItemStack, core::replay::kHotbarSlotCount> items{};
    int                                                     selected{-1};
};

struct ReplayHotbarStore {
    std::unordered_map<uint64_t, ReplayHotbar> entries;

    void clear() noexcept { entries.clear(); }
};

struct FollowedHudMirror {
    ReplayHotbarStore                                       hotbars;
    bool                                                    active{};
    ::ActorUniqueID                                         subjectId{};
    int                                                     savedSelected{};
    int                                                     writtenSelected{-1};
    std::array<::ItemStack, core::replay::kHotbarSlotCount> savedHotbar{};
    std::array<::ItemStack, core::replay::kHotbarSlotCount> writtenHotbar{};
    std::array<::ItemStack, core::replay::kArmorSlotCount>  savedArmor{};
    std::array<::ItemStack, core::replay::kArmorSlotCount>  writtenArmor{};
    ::ItemStack                                             savedOffhand{};
    ::ItemStack                                             writtenOffhand{};
    // Recorded HUD packets arrive after the mirror has written, so they are kept here instead of applied.
    size_t diverted{};
    // AttributeModifier's copy constructor is not exported. Save only the recorder's attribute values.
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

} // namespace playback::platform::windows::replay
