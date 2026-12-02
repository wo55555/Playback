#pragma once

#include "playback/game/HookGroup.h"

#include "mc/world/actor/animation/AttachableSlotIndex.h"

#include <vector>

class Actor;
class RenderParams;

namespace playback::game::variants {

using AttachableRepairCallback =
    void (*)(RenderParams& renderParams, Actor& actor, AttachableSlotIndex const& attachableSlotIndex);

void setAttachableRepairCallback(AttachableRepairCallback callback) noexcept;

void appendAttachableHookSlots(std::vector<HookSlot>& slots);

} // namespace playback::game::variants
