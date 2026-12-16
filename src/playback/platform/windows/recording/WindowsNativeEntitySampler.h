#pragma once

#include "playback/core/recording/EntityMovementTracker.h"
#include "playback/platform/windows/packet/PlaybackSetEquipmentPacket.h"
#include "playback/ports/NativeRecordingPorts.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/deps/core/math/Vec3.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/legacy/ActorUniqueID.h"

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class Actor;
class Packet;

namespace playback::platform::windows::recording {

struct LiveActorTransform {
    Vec3  position;
    Vec2  rotation;
    float headYaw;
    float bodyYaw;
};

[[nodiscard]] LiveActorTransform readLiveActorTransform(Actor const& actor);
void                             syncAddActorPacketTransform(Packet& packet, Actor const& actor);

class WindowsNativeEntitySampler final : public ports::INativeEntitySampler {
public:
    WindowsNativeEntitySampler();
    ~WindowsNativeEntitySampler() override;

    void onRecordingStarted(ports::RecordingSessionIdentity const& session) override;
    void onRecordingStopped() override;
    void clearTickStateCaches() override;
    void onChunkSnapshotCommitted(ports::RecordingSnapshotBundle const&) override {}
    void observePacketForPersistentUpdates(
        uint16_t                           packetId,
        std::string_view                   payload,
        int32_t                            dimensionId,
        ports::LocalPlayerRemapSpec const& remapSpec,
        std::optional<int32_t>             stagedDimensionId
    ) override;
    void promoteStagedPersistentUpdates(int32_t confirmedDimensionId) override;
    void discardStagedPersistentUpdates(std::optional<int32_t> onlyDimensionId) override;
    void drainPersistentUpdates(ports::RecordingTickDelta& out) override;
    void collectLiveEntityDelta(
        ports::RecordingTickDelta&         out,
        ports::LivePose const*             pinnedPose,
        ports::LocalPlayerRemapSpec const& remapSpec
    ) override;

private:
    struct HudItemCache;
    struct PersistentUpdates {
        std::optional<int32_t>                                blockDimension;
        std::vector<core::format::PersistentBlockUpdateEntry> blocks;
        std::vector<core::format::PersistentItemUpdateEntry>  items;
    };

    std::mutex             mUpdatesMutex;
    PersistentUpdates      mPending;
    PersistentUpdates      mStaged;
    std::optional<int32_t> mStagedDimensionId;

    core::recording::EntityMovementTracker            mEntityMovementTracker;
    std::optional<ActorUniqueID>                      mRecordedLocalPlayerId;
    std::optional<ActorRuntimeID>                     mRecordedLocalPlayerRuntimeId;
    std::optional<std::string>                        mLastLocalPlayerDataPacket;
    std::string                                       mLocalPlayerDataScratch;
    std::optional<packet::PlaybackSetEquipmentPacket> mLastLocalPlayerEquipmentPacket;
    std::optional<int>                                mLastLocalPlayerSwingTime;
    bool                                              mLocalFormOpen{};
    std::array<std::optional<std::string>, 48>        mLastLocalHudPackets;
    std::unique_ptr<HudItemCache>                     mLastLocalHudItems;
    int                                               mLastLocalSelectedSlot{-1};
    std::array<float, 18>                             mLastLocalAttributeValues{};
    bool                                              mLastLocalAttributeValuesValid{};
    int                                               mLastLocalGameTypeValue{-1};
    std::optional<std::string>                        mLastLocalGameTypePacket;
    std::array<std::optional<int64_t>, 2>             mLastLocalHeldMapIds;
};

} // namespace playback::platform::windows::recording
