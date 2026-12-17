#pragma once

#include "playback/core/runtime/OfflineTickGate.h"

#include <optional>

namespace playback::runtime {

using core::runtime::OfflineReplayTickCompletion;
using core::runtime::OfflineReplayTickPacing;
using core::runtime::OfflineReplayTickRequestResult;
using core::runtime::OfflineReplayTickToken;

// Disable also removes the optional real-time tick hook; retry on failure before unloading.
[[nodiscard]] bool hookClientTick(bool enable);
[[nodiscard]] bool isClientTickHookInstalled() noexcept;

// Runs one native level tick from inside a replay tick; false when no client level tick is in progress.
bool runNativeLevelTick();

[[nodiscard]] bool beginOfflineReplayTickGate();
void               endOfflineReplayTickGate();

[[nodiscard]] OfflineReplayTickRequestResult             requestOfflineReplayTick(OfflineReplayTickToken& token);
[[nodiscard]] bool                                       wasOfflineReplayTickCompleted(OfflineReplayTickToken token);
[[nodiscard]] std::optional<OfflineReplayTickCompletion> getOfflineReplayTickCompletion(OfflineReplayTickToken token);

// True while a requested tick has not yet reached the level tick hook.
[[nodiscard]] bool hasPendingOfflineReplayTick();
// Returns the pacing counters gathered since the last call and resets them.
[[nodiscard]] OfflineReplayTickPacing takeOfflineReplayTickPacing();

} // namespace playback::runtime
