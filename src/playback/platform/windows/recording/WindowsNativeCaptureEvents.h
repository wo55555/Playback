#pragma once

#include "playback/ports/NativeRecordingPorts.h"

#include <atomic>
#include <mutex>

class ChunkPos;
class Dimension;
class Packet;

namespace playback::platform::windows {
class WindowsGameRuntime;
}

namespace playback::platform::windows::recording {

class WindowsNativeSnapshotState;
class WindowsNativeTerrainCapture;

[[nodiscard]] bool hookNetwork(bool enable);

class WindowsNativeCaptureEvents final : public ports::INativeCaptureEvents {
public:
    [[nodiscard]] static WindowsNativeCaptureEvents& instance() noexcept;

    void setRuntime(WindowsGameRuntime* runtime) noexcept;
    void setTerrainCapture(WindowsNativeTerrainCapture* terrain) noexcept;
    void setSnapshotState(WindowsNativeSnapshotState* snapshotState) noexcept;

    void setLocalViewFrameSink(LocalViewFrameSink sink) override;
    void setSynthesizedPacketSink(SynthesizedPacketSink sink) override;
    void setDimensionTransitionSink(DimensionTransitionSink sink) override;
    void setMemorySoundSink(MemorySoundSink sink) override;
    void setCaptureActive(bool active, bool paused) override;

    [[nodiscard]] bool isCaptureActive() const noexcept;
    [[nodiscard]] bool isCapturePaused() const noexcept;
    void               emitLocalViewFrame(float alpha);
    void               emitSynthesizedPacket(
                      uint16_t                packetId,
                      std::string             payload,
                      std::optional<uint32_t> serializationMode = std::nullopt
                  );
    void emitDimensionTransition(int32_t targetDimensionId);
    void emitMemorySound(
        std::string_view soundName,
        char const*      data,
        std::size_t      dataSize,
        bool             is3D,
        float            minDistance,
        float            maxDistance,
        float            volume,
        float            pitch,
        bool             useLegacyMaxDistance,
        bool             isTTS
    );
    void onCompletedChunk(ChunkPos const& pos, Dimension const& dimension);
    void onReceivedPacket(Packet const& packet, std::string_view payload);
    void onHandledPacket(Packet const& packet);

private:
    WindowsNativeCaptureEvents() = default;
    enum class State { Inactive, Active, Paused };

    template <class Sink>
    Sink copySink(Sink const& sink) {
        std::lock_guard lock(mSinkMutex);
        return mState.load() == State::Active ? sink : Sink{};
    }

    std::atomic<State>                        mState{State::Inactive};
    std::atomic<WindowsGameRuntime*>          mRuntime{nullptr};
    std::atomic<WindowsNativeTerrainCapture*> mTerrainCapture{nullptr};
    std::atomic<WindowsNativeSnapshotState*>  mSnapshotState{nullptr};
    std::mutex                                mSinkMutex;
    LocalViewFrameSink                        mLocalViewFrameSink;
    SynthesizedPacketSink                     mSynthesizedPacketSink;
    DimensionTransitionSink                   mDimensionTransitionSink;
    MemorySoundSink                           mMemorySoundSink;
};

} // namespace playback::platform::windows::recording
