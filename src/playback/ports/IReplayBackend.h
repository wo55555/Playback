#pragma once

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/MathTypes.h"
#include "playback/state/editing/models/SceneVisibility.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace playback::ports {

struct ReplayBackendCapabilities {
    bool supportsLiveWorld{true};
    bool supportsSeekFreeze{false};
    bool supportsDimensionChange{false};
    bool supportsPersistentChunks{false};
    bool supportsResourcePacks{false};
    bool supportsMemoryAudio{false};
    bool supportsModData{false};
    bool supportsScreenPreview{false};
    bool supportsBlockRaycast{false};
};

struct ReplayCameraOffsetEvent {
    float offsetX{};
    float offsetY{};
    float offsetZ{};
    float fov{70.0f};
    bool  hasView{false};
    float viewX{};
    float viewY{};
    float viewZ{};
    float viewYaw{};
    float viewPitch{};
};

struct ReplayLocalViewSample {
    float fraction{};
    float pitch{};
    float yaw{};
};

struct ReplayMemorySoundEvent {
    std::string                 soundName;
    uint64_t                    contentHash{};
    bool                        is3D{false};
    float                       minDistance{};
    float                       maxDistance{};
    float                       volume{1.0f};
    float                       pitch{1.0f};
    bool                        useLegacyMaxDistance{false};
    bool                        isTTS{false};
    std::vector<uint8_t> const* blob{nullptr};
};

struct ReplayModRecordEvent {
    std::string          channelName;
    uint32_t             kind{};
    uint32_t             version{};
    int64_t              tick{0};
    int64_t              actorRuntimeId{};
    bool                 isLocalPlayer{false};
    bool                 isBaseline{false};
    std::vector<uint8_t> payload;
};

struct ReplayWorldState {
    bool        active{false};
    bool        joined{false};
    bool        ready{false};
    bool        transitioning{false};
    bool        dimensionTransitionPending{false};
    std::string statusBanner;
};

// SDK-agnostic backend port bridging platform-independent replay playback to a world/render runtime.
class IReplayBackend {
public:
    virtual ~IReplayBackend() = default;

    [[nodiscard]] virtual ReplayBackendCapabilities capabilities() const noexcept = 0;

    // World lifecycle & dimensions
    [[nodiscard]] virtual bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string* error) = 0;
    virtual void               leaveReplayWorld()                                                              = 0;
    virtual void               tickWorldLifecycle(float dtSeconds) { (void)dtSeconds; }
    [[nodiscard]] virtual ReplayWorldState worldState() const = 0;
    virtual void                           sweepOrphanWorldsIfIdle() {}
    virtual void                           beginDimensionChange(int32_t dimensionId) { (void)dimensionId; }

    // Snapshot, packet, chunk & persistent dispatch
    virtual void beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
        (void)chunkIndex;
        (void)ctx;
    }
    virtual void endSnapshot(int32_t chunkIndex) { (void)chunkIndex; }
    virtual void applyConfigurationPacket(uint16_t packetId, std::string_view payload) = 0;
    virtual void applyGamePacket(uint16_t packetId, std::string_view payload)          = 0;
    virtual void applyLocalPlayerPayload(std::string_view payload) { (void)payload; }
    virtual void applyEntityMoves(std::span<core::format::EntityMoveSample const> moves) { (void)moves; }
    virtual void applyPersistentChunk(std::string_view payload) { (void)payload; }
    virtual void applyPersistentBlockUpdate(core::format::PersistentBlockUpdateEntry const& entry) { (void)entry; }
    virtual void applyPersistentItemUpdate(core::format::PersistentItemUpdateEntry const& entry) { (void)entry; }
    virtual void onTickAdvanced(int32_t currentTick, bool bulkSeek) {
        (void)currentTick;
        (void)bulkSeek;
    }
    virtual void setBulkSeekMode(bool active) { (void)active; }
    virtual void clearPendingDispatches() {}

    // Camera, audio, mod data, environment, visibility & queries
    virtual void onLocalCameraOffset(ReplayCameraOffsetEvent const& event) { (void)event; }
    virtual void onLocalViewSamples(std::span<ReplayLocalViewSample const> samples) { (void)samples; }
    virtual void onMemorySound(ReplayMemorySoundEvent const& event) { (void)event; }
    virtual void onModData(ReplayModRecordEvent const& event) { (void)event; }
    virtual void setObserverPose(keyframe::CameraRenderState const& pose) { (void)pose; }
    [[nodiscard]] virtual std::optional<CapturedCameraPose> captureClientCamera() const { return std::nullopt; }
    [[nodiscard]] virtual state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const& anchor, state::editing::model::Vec3 const& target) const {
        (void)anchor;
        return target;
    }
    virtual void setTimeOfDayOverride(std::optional<double> ticks) { (void)ticks; }
    virtual void setWeatherOverride(core::replay::ReplayWeatherMode mode) { (void)mode; }
    virtual void setSolidSky(bool enabled, uint32_t color) {
        (void)enabled;
        (void)color;
    }
    virtual void
    applyEntityVisibility(state::editing::model::SceneVisibility const& visibility, uint64_t subjectGeneration) {
        (void)visibility;
        (void)subjectGeneration;
    }
    virtual void clearEntityVisibility() {}
    // Forgets the last visibility push so the next apply resolves and pushes again.
    virtual void invalidateEntityVisibility() noexcept {}
    virtual void syncPreviewAfterSeek() {}

    // True once pending packet and sub-chunk injections have drained. Export waits on this before the next tick.
    virtual bool isReplaySettled() const { return true; }
    // Places the observer at the upcoming tick's camera before that tick's packets are applied.
    virtual void moveExportObserver(keyframe::CameraRenderState const& pose) { setObserverPose(pose); }
    // Notifies the backend that an export timeline is driving playback, so it can freeze or resume the world.
    virtual void onExportTimeline(bool active) { (void)active; }
    // True when every archive reader has been consumed while the playhead is still short of the export target.
    virtual bool replayReadersExhausted() const { return false; }
};

} // namespace playback::ports
