#include "playback/game/variants/attachable/AttachableVariant.h"

#include "ll/api/memory/Hook.h"
#include "mc/client/model/models/DataDrivenModel.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/RenderParams.h"
#include "mc/world/item/ItemStack.h"

#include <atomic>

namespace playback::game::variants {

namespace {

std::atomic<AttachableRepairCallback> gRepairCallback{nullptr};

LL_TYPE_INSTANCE_HOOK(
    AttachableBoneBindingHook,
    ll::memory::HookPriority::Normal,
    DataDrivenModel,
    &DataDrivenModel::setupAttachableNoChecks,
    void,
    ItemStack const&           itemInstance,
    AttachableSlotIndex const& attachableSlotIndex,
    RenderParams&              renderParams,
    Actor&                     actor,
    bool                       isFirstPerson,
    bool                       runParentSetup
) {
    if (runParentSetup) {
        if (auto const cb = gRepairCallback.load(std::memory_order_acquire)) {
            cb(renderParams, actor, attachableSlotIndex);
        }
    }
    origin(itemInstance, attachableSlotIndex, renderParams, actor, isFirstPerson, runParentSetup);
}

} // namespace

void setAttachableRepairCallback(AttachableRepairCallback callback) noexcept {
    gRepairCallback.store(callback, std::memory_order_release);
}

void appendAttachableHookSlots(std::vector<HookSlot>& slots) {
    slots.push_back(makeHookSlot<AttachableBoneBindingHook>("DataDrivenModel::setupAttachableNoChecks"));
}

} // namespace playback::game::variants
