#pragma once

#include "playback/core/replay/FollowedHudMirrorState.h"
#include "playback/core/replay/ReplayActorAnimPolicy.h"
#include "playback/core/replay/ReplayHotbarCache.h"

#include "mc/deps/core/string/HashedString.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/world/item/ItemStack.h"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace playback::platform::windows::replay {

// MobEquipment exposes only the remote player's held item and slot. Retain observed slots by runtime id.
struct ReplayHotbar {
    std::array<::ItemStack, core::replay::kHotbarSlotCount> items{};
    int                                                     selected{-1};
};

struct ReplayHotbarStore {
    core::replay::ReplayHotbarCache<ReplayHotbar> cache{};

    void clear() noexcept { cache.clear(); }
    void reset() noexcept { cache.reset(); }
};

struct FollowedHudMirror {
    core::replay::FollowedHudMirrorState                    state{};
    ::ActorUniqueID                                         subjectId{};
    std::array<::ItemStack, core::replay::kHotbarSlotCount> savedHotbar{};
    std::array<::ItemStack, core::replay::kHotbarSlotCount> writtenHotbar{};
    std::array<::ItemStack, core::replay::kArmorSlotCount>  savedArmor{};
    std::array<::ItemStack, core::replay::kArmorSlotCount>  writtenArmor{};
    ::ItemStack                                             savedOffhand{};
    ::ItemStack                                             writtenOffhand{};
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
};

} // namespace playback::platform::windows::replay

namespace playback::game {
struct Context;
namespace native {
void clearFollowedHotbars(Context& c) noexcept;
std::shared_ptr<platform::windows::replay::FollowedHudMirror> activeNonRecorderHudMirror(Context& c) noexcept;
[[nodiscard]] core::replay::HudItemFingerprint                hudItemFingerprint(::ItemStack const& item);
} // namespace native
} // namespace playback::game
