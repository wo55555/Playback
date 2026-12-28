#pragma once

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/replay/ObserverStateLease.h"

#include <cstdint>
#include <optional>

namespace playback::core::replay {

struct ObserverReadbackInput {
    bool                   leaseActive{};
    bool                   identityMatches{};
    std::optional<int32_t> leaseBaselineGameType{};
    int32_t                rawNativeGameType{-1};
    int32_t                worldDefaultGameType{-1};
};

struct ObserverReadbackResult {
    int32_t logicalGameType{-1};
    bool    usedLeaseBaseline{};
    bool    staleLeaseDetected{};
};

[[nodiscard]] inline ObserverReadbackResult resolveLogicalObserverGameType(ObserverReadbackInput const& in) noexcept {
    bool const useLease = in.leaseActive && in.identityMatches && in.leaseBaselineGameType.has_value();
    // Even a non-explicit baseline masks the temporary native mode.
    int32_t mode = useLease ? *in.leaseBaselineGameType : in.rawNativeGameType;
    if (!protocol::isExplicitPlayerGameType(mode)) {
        mode = protocol::isExplicitPlayerGameType(in.worldDefaultGameType) ? in.worldDefaultGameType : -1;
    }
    return {mode, useLease, in.leaseActive && !in.identityMatches};
}

[[nodiscard]] inline ObserverReadbackResult resolveLogicalObserverGameType(
    ObserverModeLease const&     lease,
    ObserverOwnerIdentity const& current,
    int32_t                      rawNativeGameType,
    int32_t                      worldDefaultGameType
) noexcept {
    return resolveLogicalObserverGameType({
        .leaseActive           = lease.hasAnyLease(),
        .identityMatches       = lease.owner().matches(current),
        .leaseBaselineGameType = lease.logicalBaseline(current),
        .rawNativeGameType     = rawNativeGameType,
        .worldDefaultGameType  = worldDefaultGameType,
    });
}

} // namespace playback::core::replay
