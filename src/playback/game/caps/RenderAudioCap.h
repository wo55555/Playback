#pragma once
#include "playback/game/System.h"
#include "playback/core/replay/ReplaySampleTime.h"

namespace playback::game {
struct SurfaceMetrics { std::uint32_t width{}, height{}; float dpiScale{1.f}; };
enum class CapturePurpose : std::uint8_t { Thumbnail, Export };
struct FrameCaptureRequest {
    CapturePurpose purpose{CapturePurpose::Thumbnail};
    std::uint32_t targetWidth{}, targetHeight{};
    std::uint64_t frameIndex{};
    std::int64_t ptsNumerator{}, ptsDenominator{1};
    std::optional<std::uint32_t> alphaKey;
};
struct FrameCaptureReceipt {
    Ticket ticket{};
    std::uint64_t frameIndex{};
    std::int64_t ptsNumerator{}, ptsDenominator{1};
    std::uint32_t width{}, height{};
    bool alphaKeyed{};
    std::vector<std::byte> rgbaBytes;
    Error error{};
};
struct OfflineRenderSettings {
    std::uint32_t width{}, height{}, capacity{1}, sampleCount{1};
    bool ecoMode{}, disableThrottling{true};
};
enum class RenderPass : std::uint8_t { Warmup, Settle, ExtraRender, Capture };
struct RenderSample {
    core::replay::ReplaySampleTime replayTime{}, clientTime{};
    float deltaTicks{};
    int wholeTicks{};
    std::uint64_t frameIndex{};
    RenderPass pass{RenderPass::Warmup};
    std::optional<Ticket> capture;
    bool skipChunkFade{}, snapChunkFade{}, forceFinishDimensionLoading{};
};
struct ChunkSettleSample {
    std::size_t inFlight{}, builtChunks{};
    std::uint64_t chunkQueueSize{}, terrainChunkQueueSize{}, progressCounter{};
    bool cullPending{};
};
struct RenderReceipt {
    Ticket ticket{};
    std::uint64_t frameIndex{};
    bool clockApplied{}, sceneSubmitted{}, uiStable{}, renderSizeChanged{};
    SurfaceMetrics surface{};
    std::optional<ChunkSettleSample> chunks;
    Error error{};
};
namespace render {
[[nodiscard]] Result<SurfaceMetrics> surfaceMetrics(Context&);
[[nodiscard]] Result<Ticket> requestFrameCapture(Context&, WorldGuard, FrameCaptureRequest const&,
                                                std::function<void(FrameCaptureReceipt)> completion);
[[nodiscard]] Status beginOfflineRender(Context&, WorldGuard, OfflineRenderSettings const&);
[[nodiscard]] Result<Ticket> renderSample(Context&, WorldGuard, RenderSample const&,
                                         std::function<void(RenderReceipt)> completion);
[[nodiscard]] Status endOfflineRender(Context&);
[[nodiscard]] Status releaseRenderResources(Context&);
}
}

namespace playback::game {
struct AudioFormat { std::uint32_t sampleRate{48000}; std::uint16_t channels{2}; };
struct AudioChunk {
    std::uint64_t sequence{};
    std::int64_t timestampNs{};
    AudioFormat format{};
    std::vector<float> interleavedPcm;
};
struct AudioReceipt {
    Ticket ticket{};
    TaskOutcome outcome{TaskOutcome::Executed};
    std::uint64_t framesDelivered{};
    Error error{};
};
struct AudioListenerData { float x{}, y{}, z{}; bool valid{}, followingRecorder{}; };
struct MemorySoundPlayRequest {
    std::string soundName;
    std::uint64_t contentHash{};
    bool is3D{};
    float minDistance{}, maxDistance{}, volume{1.f}, pitch{1.f};
    bool useLegacyMaxDistance{}, isTTS{};
    std::vector<std::uint8_t> bytes;
};
namespace audio {
[[nodiscard]] Status setListener(Context&, AudioListenerData const&);
[[nodiscard]] Status playMemorySound(Context&, MemorySoundPlayRequest const&);
[[nodiscard]] Result<Ticket> startCapture(Context&, std::function<void(AudioChunk)> onChunk,
                                         std::function<void(AudioReceipt)> completion);
[[nodiscard]] Status stopCapture(Context&);
[[nodiscard]] Status setMasterGain(Context&, std::optional<float> linearGain);
[[nodiscard]] Status drainReceipts(Context&);
[[nodiscard]] Status releaseAudioResources(Context&);
}
}
