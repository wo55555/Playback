#pragma once

#include "playback/core/protocol/WorldConfiguration.h"
#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/Packet.h"
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

#define WORLD_GUARD()                                                                                                  \
    if (auto problem = check(c, g, __func__); problem.code != ErrorCode::None) return problem

namespace playback::game::world::internal {

using core::protocol::kFirstCustomDimensionId;

struct Synthetic {
    void const* old;
    explicit Synthetic(void const* p) : old(std::exchange(Context::syntheticPacket, p)) {}
    ~Synthetic() { Context::syntheticPacket = old; }
};

std::shared_ptr<::Packet> decode(MinecraftPacketIds id, std::string_view bytes);
Packet                    encode(::Packet const& packet);
Status                    dispatch(Context& c, std::shared_ptr<::Packet> packet);
ActorKey                  keyOf(Actor& a);

struct PendingItemRegistry {
    uint64_t    generation{};
    std::string bytes;
};

Status prepareReplayLaunchConfig(Context&, LaunchConfigPayloads const&);
Status clearReplayLaunchConfig(Context&);
Status applyRecordedCustomBlocks(Context&, Level&);
std::optional<PendingItemRegistry> claimPendingItemRegistry(Context&);
void restorePendingItemRegistry(Context&, PendingItemRegistry);
std::shared_ptr<::ItemRegistryPacket> decodePendingItemRegistry(PendingItemRegistry const&);
bool hasRecordedItemRegistry(Context&);
std::shared_ptr<ReplayPackPackets const> activeReplayPackPackets(Context&);

// Owner thread only. Call without holding replayLaunch.mutex.
Status loadCachedResourcePacks(Context&, ::ResourcePacksInfoPacket const&);
Status removeCachedResourcePacks(Context&);

} // namespace playback::game::world::internal
