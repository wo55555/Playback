#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace playback::core::replay {

struct ReplayCapabilities {
    bool supportsLiveWorld{false};
    bool supportsSeekFreeze{false};
    bool supportsDimensionChange{false};
    bool supportsPersistentChunks{false};
    bool supportsResourcePacks{false};
    bool supportsMemoryAudio{false};
    bool supportsModData{false};
    bool supportsScreenPreview{false};
    bool supportsBlockRaycast{false};
    bool supportsAsyncWorldReload{false};
    bool supportsCameraRoll{false};
    bool supportsHideParticles{false};
    bool supportsSolidSky{false};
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

struct AudioListenerSample {
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    bool  valid{false};
    bool  followingRecorder{false};
};

struct ReplayMemorySoundEvent {
    std::string   soundName;
    std::uint64_t contentHash{};
    bool          is3D{false};
    float         minDistance{};
    float         maxDistance{};
    float         volume{1.0f};
    float         pitch{1.0f};
    bool          useLegacyMaxDistance{false};
    bool          isTTS{false};
    // Borrowed for synchronous dispatch only.
    const std::vector<std::uint8_t>* blob{nullptr};
};

struct ReplayModRecordEvent {
    std::string               channelName;
    std::uint32_t             kind{};
    std::uint32_t             version{};
    std::int64_t              tick{0};
    std::int64_t              actorRuntimeId{};
    bool                      isLocalPlayer{false};
    bool                      isBaseline{false};
    std::vector<std::uint8_t> payload;
    bool                      catchUp{false};
};

struct ReplayWorldState {
    bool        active{false};
    bool        joined{false};
    bool        ready{false};
    bool        transitioning{false};
    bool        dimensionTransitionPending{false};
    std::string statusBanner;
    bool        networkReady{true};
    bool        failed{false};
    bool        readerBoundaryPending{false};
};

enum class SnapshotPrepareResult : std::uint8_t { Ready, Deferred, Failed };
enum class InjectionDrainStatus : std::uint8_t {
    Idle,
    Completed,
    CompletedYieldOneTick,
    StreamingContinue,
    HoldsReplay,
    Failed
};
enum class MutationGateStatus : std::uint8_t { Ready, Wait, Failed };

struct ReplayArchiveContext {
    std::filesystem::path                        filePath;
    format::PlaybackMeta                         meta{};
    format::ReplayCompatibilityReport            compatibilityReport{};
    bool                                         usingPersistentChunks{false};
    std::vector<format::PlaybackSnapshotContext> snapshotContexts;
    std::vector<format::SerializedPacket>        initialConfigPackets;
    bool                                         hasServerResourcePacks{false};
};

struct LivePoseSample {
    float x{0.0f};
    float y{70.0f};
    float z{0.0f};
    float yaw{0.0f};
    float pitch{0.0f};
    float fov{70.0f};
    bool  valid{false};
    bool  hasPosition{false};
    bool  hasRotation{false};
    bool  hasFov{false};
    bool  hasGrounded{false};
    bool  onGround{true};

    [[nodiscard]] bool hasExplicitComponentFlags() const noexcept {
        return hasPosition || hasRotation || hasFov || hasGrounded;
    }
    [[nodiscard]] bool positionValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasPosition : valid) && std::isfinite(x) && std::isfinite(y)
            && std::isfinite(z);
    }
    [[nodiscard]] bool rotationValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasRotation : valid) && std::isfinite(yaw) && std::isfinite(pitch);
    }
    [[nodiscard]] bool fovValid() const noexcept {
        return (hasExplicitComponentFlags() ? hasFov : valid) && std::isfinite(fov) && fov > 1.0f && fov < 179.0f;
    }
    [[nodiscard]] bool groundedValid() const noexcept { return hasGrounded; }
    [[nodiscard]] bool isComplete() const noexcept { return positionValid() && rotationValid(); }
};

struct WorldEntitySnapshot {
    std::string  choice;
    std::string  label;
    std::uint8_t filter{0};
    float        x{0.0f};
    float        y{0.0f};
    float        z{0.0f};
    float        height{1.8f};
    float        distance{0.0f};
    bool         recorder{false};
    bool         player{false};
    bool         mob{false};
};

} // namespace playback::core::replay
