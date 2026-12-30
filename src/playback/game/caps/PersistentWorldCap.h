#pragma once
#include "playback/game/System.h"
#include "playback/game/caps/WorldTypes.h"

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

namespace playback::game {
struct PersistentBlockApplyOutcome {
    std::vector<core::format::PersistentBlockUpdateEntry> deferred;
    std::size_t                                           applied{};
    std::size_t                                           failed{};
};

class IPersistentWorldCap {
public:
    virtual ~IPersistentWorldCap() = default;
    [[nodiscard]] virtual Result<PersistentUpdates> readPersistentUpdates(
        WorldGuard, std::uint16_t id, std::string_view payload
    ) = 0;
    [[nodiscard]] virtual Result<PersistentBlockApplyOutcome> applyPersistentBlockUpdates(
        WorldGuard, std::span<core::format::PersistentBlockUpdateEntry const>
    ) = 0;
    [[nodiscard]] virtual Status applyPersistentItemUpdate(WorldGuard, core::format::PersistentItemUpdateEntry const&) = 0;
};

[[nodiscard]] IPersistentWorldCap& persistentWorldCap(Context&) noexcept;

namespace world {
[[nodiscard]] inline Result<PersistentUpdates> readPersistentUpdates(
    Context& ctx, WorldGuard guard, std::uint16_t id, std::string_view payload
) {
    return persistentWorldCap(ctx).readPersistentUpdates(guard, id, payload);
}
[[nodiscard]] inline Result<PersistentBlockApplyOutcome> applyPersistentBlockUpdates(
    Context& ctx, WorldGuard guard, std::span<core::format::PersistentBlockUpdateEntry const> updates
) {
    return persistentWorldCap(ctx).applyPersistentBlockUpdates(guard, updates);
}
[[nodiscard]] inline Status applyPersistentItemUpdate(
    Context& ctx, WorldGuard guard, core::format::PersistentItemUpdateEntry const& update
) {
    return persistentWorldCap(ctx).applyPersistentItemUpdate(guard, update);
}
}
}
