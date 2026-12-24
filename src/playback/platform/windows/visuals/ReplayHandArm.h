#pragma once

#include "mc/world/item/ItemStack.h"

#include "playback/core/replay/ReplayHandPolicy.h"

namespace playback::visuals {

using core::replay::HandMaxHeightStep;
using core::replay::HandOffhandSlot;
using core::replay::HandSwapHeight;

// Keep the renderer-facing height field names used by the Windows hook.
struct HandArm {
    ItemStack item;
    int       slot{-1};
    float     height{1.0f};
    float     oldHeight{1.0f};

    void apply(core::replay::ReplayHandArm const& state) {
        slot      = state.slot;
        height    = state.currentHeight;
        oldHeight = state.oldHeight;
    }
};

inline bool sameHandItem(ItemStack const& a, ItemStack const& b) {
    // matchesItem also differs when a raised shield's blocking tick changes; native keeps the hand up.
    return a.isNull() ? b.isNull() : !b.isNull() && a.getId() == b.getId() && a.hasSameAuxValue(b);
}

inline void snapHandArm(HandArm& arm, ItemStack const& item, int slot) {
    arm.item = item;
    arm.apply(core::replay::ReplayHandArm{slot});
}

inline void stepHandArm(HandArm& arm, ItemStack const& item, int slot) {
    core::replay::ReplayHandArm state{arm.slot, arm.height, arm.oldHeight};
    if (state.step(sameHandItem(arm.item, item), item.isNull(), slot)) arm.item = item;
    arm.apply(state);
}

} // namespace playback::visuals
