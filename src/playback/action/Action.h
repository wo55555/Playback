#pragma once

#include "playback/core/action/ActionRegistry.h"

namespace playback::action {

namespace ActionNames = core::action::ActionNames;

using core::action::ActionHandlerRegistry;
using core::action::BoundActionTable;
using core::action::ChunkActionTable;
using core::action::IActionContext;
using core::action::IActionHandler;

void registerBuiltinReplayActions(ActionHandlerRegistry& registry);

} // namespace playback::action
