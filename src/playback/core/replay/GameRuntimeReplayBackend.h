#pragma once

#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IReplayBackend.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace playback::core::replay {

// Platform-independent replay backend adapter bridging ports::IGameRuntime,
// ReplayWorldLifecycle, and ReplayPacketStreamer into ports::IReplayBackend.
class GameRuntimeReplayBackend final : public ports::IReplayBackend {
public:
    explicit GameRuntimeReplayBackend(ports::IGameRuntime& runtime);
    ~GameRuntimeReplayBackend() override;

    GameRuntimeReplayBackend(GameRuntimeReplayBackend const&)            = delete;
    GameRuntimeReplayBackend& operator=(GameRuntimeReplayBackend const&) = delete;
    GameRuntimeReplayBackend(GameRuntimeReplayBackend&&)                 = delete;
    GameRuntimeReplayBackend& operator=(GameRuntimeReplayBackend&&)      = delete;

    void setWorldPlatformId(int32_t platformId) noexcept;
    void setTargetGameVersion(std::string version);

    [[nodiscard]] ports::IGameRuntime&        runtime() noexcept;
    [[nodiscard]] ports::IGameRuntime const&  runtime() const noexcept;
    [[nodiscard]] ReplayWorldLifecycle&       lifecycle() noexcept;
    [[nodiscard]] ReplayWorldLifecycle const& lifecycle() const noexcept;
    [[nodiscard]] ReplayPacketStreamer&       streamer() noexcept;
    [[nodiscard]] ReplayPacketStreamer const& streamer() const noexcept;

    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override;

    // World lifecycle
    [[nodiscard]] bool                    enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) override;
    void                                  leaveReplayWorld() override;
    void                                  tickWorldLifecycle(float dtSeconds) override;
    [[nodiscard]] ports::ReplayWorldState worldState() const override;
    void                                  sweepOrphanWorldsIfIdle() override;

    // Packet & camera dispatch
    void applyConfigurationPacket(uint16_t packetId, std::string_view payload) override;
    void applyGamePacket(uint16_t packetId, std::string_view payload) override;
    void applyLocalPlayerPayload(std::string_view payload) override;
    void clearPendingDispatches() override;

    void setObserverPose(keyframe::CameraRenderState const& pose) override;
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override;

private:
    void injectPacketAsync(uint16_t packetId, std::string_view payload);

    ports::IGameRuntime&               mRuntime;
    ReplayWorldLifecycle               mLifecycle;
    ReplayPacketStreamer               mStreamer;
    std::shared_ptr<std::atomic<bool>> mAlive;
    std::atomic<bool>                  mHasWorldPlatformId{false};
    std::atomic<int32_t>               mWorldPlatformId{2};
};

} // namespace playback::core::replay
