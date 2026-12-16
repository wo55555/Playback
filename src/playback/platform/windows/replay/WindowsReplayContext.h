#pragma once

#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/keyframe/CameraRenderState.h"

#include "mc/deps/core/math/Vec3.h"
#include "mc/legacy/ActorUniqueID.h"
#include "mc/world/level/ChunkPos.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

class Dimension;
class IClientInstance;
class ItemStack;
class LegacyClientNetworkHandler;
class Level;
class MinecraftScreenModel;
class Packet;
class Player;

namespace playback::platform::windows::replay {

struct ReplayDimensionProfile {
    struct RecordedCustomDimension {
        int32_t                                       dimensionId{};
        std::string                                   name;
        int32_t                                       minHeight{};
        int32_t                                       maxHeight{};
        DimensionDefinitionGroup::DimensionDefinition definition{};
    };

    std::string                                                         replayLevelId;
    std::unordered_map<int, core::replay::RecordedDimensionHeightRange> heightRanges;
    std::unordered_map<int, std::string>                                names;
    std::unordered_map<int, RecordedCustomDimension>                    customDimensions;
};

struct CoreObserverRenderState {
    bool                                       followViewActive{false};
    std::optional<int64_t>                     effectiveSubjectId;
    bool                                       followingRecorder{false};
    bool                                       thirdPerson{false};
    std::optional<keyframe::CameraRenderState> evaluatedCamera;
    std::optional<keyframe::CameraRenderState> eyeAnchor;
    bool                                       parkPending{false};
    uint64_t                                   bindingRevision{0};
    bool                                       waitingForScreenClose{false};
};

// Owned by WindowsReplayHost. The runtime and native ports borrow this context and its SDK handles.
struct WindowsReplayContext {
    std::atomic<bool>             sessionActive{false};
    std::atomic<bool>             isolatingReplayWorld{false};
    std::atomic<bool>             joined{false};
    std::atomic<bool>             cleanupPending{false};
    std::atomic<bool>             dimensionTransitionPending{false};
    std::atomic<bool>             worldReady{false};
    std::atomic<bool>             levelSimFrozen{false};
    std::atomic<bool>             paused{false};
    std::atomic<bool>             exportTimelineActive{false};
    std::atomic<bool>             followViewActive{false};
    std::atomic<bool>             waitingForScreenClose{false};
    std::atomic<bool>             weatherRendererNeedsPrime{false};
    std::atomic<int>              allowedServerSubTicks{0};
    std::atomic<uint64_t>         seekFinishCount{0};
    std::atomic<Dimension const*> replayDimension{nullptr};
    std::atomic<Packet const*>    injectingPacket{nullptr};

    // Serialize profile publication with session reset. Hooks take a single immutable snapshot without locking.
    std::atomic<std::shared_ptr<ReplayDimensionProfile const>> dimensionProfile{nullptr};

    // Game-thread handles. Guard shared access with stateMutex; never call into the SDK or HUD under the lock.
    mutable std::mutex                               stateMutex;
    CoreObserverRenderState                          observerRenderState;
    Player*                                          replayPlayer{nullptr};
    LegacyClientNetworkHandler*                      networkHandler{nullptr};
    std::weak_ptr<MinecraftScreenModel>              screenModel;
    std::optional<ActorUniqueID>                     recordedLocalPlayerId;
    std::unordered_set<ChunkPos>                     dirtySnapshotColumns;
    std::optional<::Vec3>                            lastPrimedWeatherPos;
    uint8_t                                          memorySoundSlot{0};
    std::function<bool(ItemStack const&, int, bool)> divertFollowedHudItem;
    std::function<bool(Packet const&)>               beforeInjectLevelChunk;
    std::function<void(Packet const&)>               rollbackInjectLevelChunk;

    void                                  publishObserverRenderState(CoreObserverRenderState state);
    [[nodiscard]] CoreObserverRenderState snapshotObserverRenderState() const;

    Player*                        refreshReplayPlayerAndDimension();
    [[nodiscard]] Level*           replayLevel() const noexcept;
    [[nodiscard]] IClientInstance* clientInstance() const noexcept;
    void                           captureNetworkContext(LegacyClientNetworkHandler& handler);
    void                           clearNetworkContext();

    [[nodiscard]] bool isInjectingPacket(Packet const* packet) const noexcept;
    struct InjectionGuard {
        InjectionGuard(WindowsReplayContext& context, Packet const* packet) noexcept;
        ~InjectionGuard();
        InjectionGuard(InjectionGuard const&)            = delete;
        InjectionGuard& operator=(InjectionGuard const&) = delete;

    private:
        std::atomic<Packet const*>& mInjectingPacket;
    };

    [[nodiscard]] bool        isReplayWorldLevelId(std::string_view levelId) const;
    [[nodiscard]] bool        matchesReplayLevel(Level const& level) const;
    [[nodiscard]] bool        shouldSuppressServerSubTick(Level& level) noexcept;
    void                      allowServerSubTicks(int count = 2) noexcept;
    void                      setReplayLevelId(std::string levelId);
    [[nodiscard]] std::string replayLevelId() const;
    void                      resetForSessionEnd();
};

} // namespace playback::platform::windows::replay
