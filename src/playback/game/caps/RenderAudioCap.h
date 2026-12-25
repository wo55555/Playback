#pragma once
#include "playback/game/System.h"
#include "playback/core/replay/ReplaySampleTime.h"

#include <utility>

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

class IRenderCap {
public:
    virtual ~IRenderCap() = default;
    [[nodiscard]] virtual Result<SurfaceMetrics> surfaceMetrics() = 0;
    [[nodiscard]] virtual Result<Ticket> requestFrameCapture(WorldGuard, FrameCaptureRequest const&,
                                                            std::function<void(FrameCaptureReceipt)> completion) = 0;
    [[nodiscard]] virtual Status beginOfflineRender(WorldGuard, OfflineRenderSettings const&) = 0;
    [[nodiscard]] virtual Result<Ticket> renderSample(WorldGuard, RenderSample const&,
                                                     std::function<void(RenderReceipt)> completion) = 0;
    [[nodiscard]] virtual Status endOfflineRender() = 0;
    [[nodiscard]] virtual Status releaseRenderResources() = 0;
};
[[nodiscard]] IRenderCap& renderCap(Context&) noexcept;

namespace render {
[[nodiscard]] inline Result<SurfaceMetrics> surfaceMetrics(Context& ctx) { return renderCap(ctx).surfaceMetrics(); }
[[nodiscard]] inline Result<Ticket> requestFrameCapture(Context& ctx, WorldGuard guard, FrameCaptureRequest const& request, std::function<void(FrameCaptureReceipt)> completion) { return renderCap(ctx).requestFrameCapture(guard, request, std::move(completion)); }
[[nodiscard]] inline Status beginOfflineRender(Context& ctx, WorldGuard guard, OfflineRenderSettings const& settings) { return renderCap(ctx).beginOfflineRender(guard, settings); }
[[nodiscard]] inline Result<Ticket> renderSample(Context& ctx, WorldGuard guard, RenderSample const& sample, std::function<void(RenderReceipt)> completion) { return renderCap(ctx).renderSample(guard, sample, std::move(completion)); }
[[nodiscard]] inline Status endOfflineRender(Context& ctx) { return renderCap(ctx).endOfflineRender(); }
[[nodiscard]] inline Status releaseRenderResources(Context& ctx) { return renderCap(ctx).releaseRenderResources(); }
}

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

class IAudioCap {
public:
    virtual ~IAudioCap() = default;
    [[nodiscard]] virtual Status setListener(AudioListenerData const&) = 0;
    [[nodiscard]] virtual Status playMemorySound(MemorySoundPlayRequest const&) = 0;
    [[nodiscard]] virtual Result<Ticket> startCapture(std::function<void(AudioChunk)> onChunk,
                                                     std::function<void(AudioReceipt)> completion) = 0;
    [[nodiscard]] virtual Status stopCapture() = 0;
    [[nodiscard]] virtual Status setMasterGain(std::optional<float> linearGain) = 0;
    [[nodiscard]] virtual Status drainReceipts() = 0;
    [[nodiscard]] virtual Status releaseAudioResources() = 0;
};
[[nodiscard]] IAudioCap& audioCap(Context&) noexcept;

namespace audio {
[[nodiscard]] inline Status setListener(Context& ctx, AudioListenerData const& listener) { return audioCap(ctx).setListener(listener); }
[[nodiscard]] inline Status playMemorySound(Context& ctx, MemorySoundPlayRequest const& request) { return audioCap(ctx).playMemorySound(request); }
[[nodiscard]] inline Result<Ticket> startCapture(Context& ctx, std::function<void(AudioChunk)> onChunk, std::function<void(AudioReceipt)> completion) { return audioCap(ctx).startCapture(std::move(onChunk), std::move(completion)); }
[[nodiscard]] inline Status stopCapture(Context& ctx) { return audioCap(ctx).stopCapture(); }
[[nodiscard]] inline Status setMasterGain(Context& ctx, std::optional<float> linearGain) { return audioCap(ctx).setMasterGain(linearGain); }
[[nodiscard]] inline Status drainReceipts(Context& ctx) { return audioCap(ctx).drainReceipts(); }
[[nodiscard]] inline Status releaseAudioResources(Context& ctx) { return audioCap(ctx).releaseAudioResources(); }
}
}
