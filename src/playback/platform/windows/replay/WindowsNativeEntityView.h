#pragma once

#include "playback/platform/windows/replay/WindowsFollowedHudMirror.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"
#include "playback/ports/NativeReplayPorts.h"
#include "playback/visuals/ReplayEntityInterpolator.h"

#include "mc/world/actor/player/SerializedSkinRef.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::platform::windows::replay {

class WindowsNativeEntityView final : public ports::INativeEntityView {
public:
    explicit WindowsNativeEntityView(WindowsReplayContext& context) : mContext(context) { attachToContext(); }
    ~WindowsNativeEntityView() override { detachFromContext(); }

    WindowsNativeEntityView(WindowsNativeEntityView const&)            = delete;
    WindowsNativeEntityView& operator=(WindowsNativeEntityView const&) = delete;

    [[nodiscard]] std::vector<ports::ReplayEntityInfo> nativeReplayEntities() const override;
    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> nativeReplayPlayers() const override;
    void               setEntityVisibility(core::replay::EntityVisibilityState const& state) override;
    void               clearEntityVisibility() override;
    void               setSubjectHidden(int64_t actorId, bool hidden) override;
    [[nodiscard]] bool clearRecordedEntities(std::span<int64_t const> actorIds) override;
    [[nodiscard]] bool clearReplayObjectives(std::span<std::string const> objectives) override;

    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const& time, int64_t actorId) const override;
    [[nodiscard]] std::unique_ptr<RenderPoseScope>
         createReplayEntityRenderScope(core::replay::ReplaySampleTime const& sample) override;
    void applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) override;
    void applyLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) override;
    void holdItemUseBetweenTicks() override;
    void beforePreviewTickAdvance(int nextTick) override;
    void updateEntityComponents(int64_t actorId, uint16_t packetId, std::string_view payload) override;

    void applyObserverSkin(int64_t playerId) override;
    void restoreObserverSkin() override;
    void syncFollowedPlayerHud(int64_t playerId) override;
    void restoreFollowedPlayerHud() override;
    void syncFollowedPlayerHotbar(int64_t playerId) override;

    // Windows render and HUD hooks share the same state as the native port.
    [[nodiscard]] std::unique_ptr<visuals::ScopedReplayEntityPose>
                       createTypedReplayEntityRenderScope(core::replay::ReplaySampleTime const& sampleTime);
    void               syncFollowedPlayerHudFromContext();
    void               attachToContext();
    void               detachFromContext();
    [[nodiscard]] bool divertFollowedHudItem(ItemStack const& item, int armorSlot, bool offhand);
    void               resetForSessionEnd();

private:
    WindowsReplayContext& mContext;

    // Roster, visibility and cleanup. Publish snapshots separately from game-thread actor tracking.
    struct ReplayPlayerRecord {
        ActorUniqueID id;
        std::string   name;
        bool          recorder{};
        bool          present{};
    };

    void rememberReplayPlayer(std::string uuid, std::string name, ActorUniqueID id, bool recorder);
    void noteReplayIdentity(std::string uuid, std::string name, ActorUniqueID id, bool recorder);
    void forgetReplayIdentity(std::string const& uuid);
    void markReplayPlayerAbsent(ActorUniqueID id);
    void refreshReplayPlayerRoster();
    void refreshReplayEntityList();

    std::unordered_set<ActorUniqueID>                   mRecordedEntityIds;
    std::unordered_set<ActorUniqueID>                   mRecordedPlayerIds;
    mutable std::mutex                                  mReplayPlayersMutex;
    std::unordered_map<std::string, ReplayPlayerRecord> mReplayPlayers;
    mutable std::mutex                                  mReplayEntitiesMutex;
    std::vector<ports::ReplayEntityInfo>                mReplayEntities;
    std::optional<int64_t>                              mHiddenSubjectId;

    // Motion, animation and sampled views.
    struct HeldItemUse {
        void const* item{};
        int         duration{};
    };

    struct EntityAnchorMeta {
        std::optional<visuals::EntityRenderKey> renderKey;
        bool                                    isRecorder{};
        bool                                    isPlayer{};
        float                                   eyeHeight{};
        float                                   postureOffsetY{};
        float                                   fallbackX{};
        float                                   fallbackY{};
        float                                   fallbackZ{};
        float                                   fallbackYaw{};
        float                                   fallbackPitch{};
    };

    [[nodiscard]] bool dispatchEntityMovementPacket(std::shared_ptr<Packet>& packet);
    void               decayIdleAnimationsForTick(int tick);

    int                                                         mCurrentTick{0};
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> mEntityRenderKeys;
    std::unordered_map<ActorUniqueID, HeldItemUse>              mHeldItemUse;
    std::unordered_map<int64_t, int>                            mReplayHandBobTick;
    std::unordered_map<int64_t, ReplayWalkAnimationState>       mReplayWalkAnimations;
    mutable std::mutex                                          mEntityAnchorMutex;
    std::unordered_map<int64_t, EntityAnchorMeta>               mEntityAnchors;
    std::optional<int64_t>                                      mRecorderAnchorId;

    // Followed HUD and observer skin. The context borrows the item diversion callback while attached.
    void applyObserverSkin(::SerializedSkinRef const& skin);

    bool                                 mAttached{false};
    std::optional<int64_t>               mFollowedPlayerId;
    std::unique_ptr<FollowedHudMirror>   mFollowedHudMirror;
    std::unique_ptr<ReplayHotbarStore>   mReplayHotbars;
    std::unique_ptr<::SerializedSkinRef> mObserverOriginalSkin;
    bool                                 mObserverSkinApplied{false};
};

} // namespace playback::platform::windows::replay
