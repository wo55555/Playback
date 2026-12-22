#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <span>
#include <string_view>

namespace playback::game::world {
[[nodiscard]] Result<PersistentUpdates> readPersistentUpdates(Context&, WorldGuard, std::uint16_t id,
                                                             std::string_view payload);
[[nodiscard]] Status applyPersistentBlockUpdates(Context&, WorldGuard,
                                                std::span<core::format::PersistentBlockUpdateEntry const>);
[[nodiscard]] Status applyPersistentItemUpdate(Context&, WorldGuard, core::format::PersistentItemUpdateEntry const&);
}
