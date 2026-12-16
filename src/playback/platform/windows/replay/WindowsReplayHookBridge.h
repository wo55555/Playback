#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/IWorldPicker.h"
#include "playback/state/editing/models/MathTypes.h"

#include "mc/world/level/ChunkPos.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

class Dimension;
class IClientInstance;
class ItemRegistryPacket;
class LegacyClientNetworkHandler;
class Level;
class MinecraftScreenModel;
class Packet;
class Player;
class ResourcePackStackPacket;
class ResourcePacksInfoPacket;
struct DimensionArguments;

namespace playback::visuals {
class ScopedReplayEntityPose;
}

namespace playback::replay {

class IWindowsReplayHookBridge {
public:
    virtual ~IWindowsReplayHookBridge() = default;

    // Lifecycle / tick
    virtual void               onLevelStartJoin()                           = 0;
    virtual void               onLevelJoinCancelled()                       = 0;
    virtual void               onLevelJoined(Player&)                       = 0;
    virtual void               onLevelExit()                                = 0;
    [[nodiscard]] virtual bool matchesReplayLevel(Level const&) const       = 0;
    virtual void               stop()                                       = 0;
    virtual void               tick()                                       = 0;
    virtual void               updateControlPlane()                         = 0;
    virtual void               tryFinalizeWorldCleanup()                    = 0;
    [[nodiscard]] virtual bool shouldSuppressServerSubTick(Level&) noexcept = 0;
    [[nodiscard]] virtual bool isIsolatingReplayWorld() const noexcept      = 0;
    [[nodiscard]] virtual bool isReplayWorldCleanupPending() const noexcept = 0;

    // Export / observer synchronization
    virtual void                             allowServerSubTicks(int count = 2) noexcept   = 0;
    [[nodiscard]] virtual bool               hasPendingObserverServerSync() const noexcept = 0;
    [[nodiscard]] virtual IClientInstance*   getExportClientInstance() const noexcept      = 0;
    [[nodiscard]] virtual std::optional<int> getObserverDimensionId() const noexcept       = 0;

    // Network / chunks / packs
    [[nodiscard]] virtual bool                                           isInjectingPacket(Packet const*) const = 0;
    [[nodiscard]] virtual std::shared_ptr<ResourcePacksInfoPacket const> getReplayResourcePacksInfo() const     = 0;
    [[nodiscard]] virtual std::shared_ptr<ResourcePackStackPacket const> getReplayResourcePackStack() const     = 0;
    virtual void                                                         applyRecordedBlockRegistry()           = 0;
    [[nodiscard]] virtual bool                                           hasRecordedItemRegistry() const        = 0;
    [[nodiscard]] virtual std::shared_ptr<ItemRegistryPacket const>      takeRecordedItemRegistry()             = 0;
    virtual void               logRecordedItemRegistryApplied(ItemRegistryPacket const&) const                  = 0;
    virtual void               onLevelChunkHandled(ChunkPos const&, Dimension const&)                           = 0;
    virtual void               configureReplayDimension(DimensionArguments&) const                              = 0;
    [[nodiscard]] virtual bool isReplayWorldLevelId(std::string_view) const                                     = 0;
    [[nodiscard]] virtual bool shouldIsolateChunkPackets() const                                                = 0;
    virtual void               captureNetworkContext(LegacyClientNetworkHandler&)                               = 0;
    [[nodiscard]] virtual bool shouldSuppressNativeChunk(ChunkPos const&, DimensionType) const                  = 0;

    // Render / camera / screen / pick
    [[nodiscard]] virtual Player*  getReplayPlayer() const noexcept    = 0;
    [[nodiscard]] virtual uint64_t seekFinishCount() const noexcept    = 0;
    [[nodiscard]] virtual bool     isFollowViewActive() const noexcept = 0;
    [[nodiscard]] virtual std::unique_ptr<visuals::ScopedReplayEntityPose>
    createReplayEntityRenderScope(core::replay::ReplaySampleTime const&) = 0;
    [[nodiscard]] virtual std::optional<keyframe::CameraRenderState>
                 pinFollowObserverForRender(std::optional<core::replay::ReplaySampleTime> = std::nullopt) = 0;
    virtual void syncFollowedPlayerHud()                                                                  = 0;
    [[nodiscard]] virtual bool isWaitingForScreenClose() const noexcept                                   = 0;
    virtual void               setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const&)      = 0;
    virtual void               updateObserverPreview()                                                    = 0;
    [[nodiscard]] virtual std::optional<std::array<int, 3>>
    pickBlock(state::editing::model::Vec3 const&, state::editing::model::Vec3 const&, float) const = 0;
    [[nodiscard]] virtual uint64_t
    requestBlockPick(state::editing::model::Vec3 const&, state::editing::model::Vec3 const&, float) = 0;
    [[nodiscard]] virtual ports::BlockPickResult pollBlockPickPort(uint64_t) const                  = 0;
};

void                                    setActiveReplaySession(ports::IReplaySession* session) noexcept;
[[nodiscard]] ports::IReplaySession*    tryActiveReplaySession() noexcept;
void                                    setActiveReplayHookBridge(IWindowsReplayHookBridge* bridge) noexcept;
[[nodiscard]] IWindowsReplayHookBridge* tryActiveReplayHookBridge() noexcept;
[[nodiscard]] bool                      isReplayLevel(Level const& level);

} // namespace playback::replay
