#pragma once

#include "playback/visuals/FrameCaptureTypes.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace playback::state::editing::model {
struct EditorStateExt;
}

namespace playback::exporting {

struct FrameRate {
    int64_t numerator{60};
    int64_t denominator{1};

    bool operator==(FrameRate const&) const = default;
};

enum class ExportFormat : uint8_t { Mp4Video, PngSequence };

enum class ExportContainer : uint8_t {
    Mp4         = 0,
    Mkv         = 1,
    Mov         = 2,
    WebM        = 3,
    Gif         = 4,
    PngSequence = 5,
};

enum class ExportVideoCodec : uint8_t {
    H264   = 0,
    H265   = 1,
    Av1    = 2,
    Vp9    = 3,
    ProRes = 4,
    Gif    = 5,
    Png    = 6,
};

enum class ExportEncoderBackend : uint8_t {
    Auto            = 0,
    Software        = 1,
    Nvenc           = 2,
    Amf             = 3,
    Qsv             = 4,
    MediaFoundation = 5,
    MediaCodec      = 6,
};

enum class ExportQuality : uint8_t {
    Low      = 0,
    Medium   = 1,
    High     = 2,
    Lossless = 3,
};

// Every container except a PNG sequence goes through the FFmpeg writer, which the old format calls MP4.
[[nodiscard]] constexpr ExportFormat exportFormatForContainer(ExportContainer container) {
    return container == ExportContainer::PngSequence ? ExportFormat::PngSequence : ExportFormat::Mp4Video;
}

[[nodiscard]] constexpr ExportContainer containerForExportFormat(ExportFormat format) {
    return format == ExportFormat::PngSequence ? ExportContainer::PngSequence : ExportContainer::Mp4;
}

enum class ExportRangeMode : uint8_t {
    EnabledClips  = 0,
    SequenceInOut = 1,
    SingleClip    = 2,
};

constexpr uint32_t MinTimelapseIntervalMs = 50;        // 1 replay tick (0.05s)
constexpr uint32_t MaxTimelapseIntervalMs = 3'600'000; // 1 hour

// Maps to the libx264 preset: faster presets trade file size and some sharpness for encode speed.
enum class VideoEncodeSpeed : uint8_t { Quality, Fast, Fastest };

[[nodiscard]] constexpr char const* x264Preset(VideoEncodeSpeed speed) {
    switch (speed) {
    case VideoEncodeSpeed::Fast:
        return "veryfast";
    case VideoEncodeSpeed::Fastest:
        return "ultrafast";
    case VideoEncodeSpeed::Quality:
    default:
        return "medium";
    }
}

// Only encoders the bundled ffmpeg build ships. FLAC is lossless, so its bitrate setting is ignored.
enum class AudioCodec : uint8_t { Aac, Opus, Flac };

[[nodiscard]] constexpr char const* ffmpegAudioEncoder(AudioCodec codec) {
    switch (codec) {
    case AudioCodec::Opus:
        return "opus";
    case AudioCodec::Flac:
        return "flac";
    case AudioCodec::Aac:
    default:
        return "aac";
    }
}

[[nodiscard]] constexpr bool audioCodecUsesBitrate(AudioCodec codec) { return codec != AudioCodec::Flac; }

constexpr uint32_t MinExportAudioBitrateKbps = 64;
constexpr uint32_t MaxExportAudioBitrateKbps = 320;

constexpr uint32_t MaxExportCrf        = 51;
constexpr uint32_t MaxExportResolution = 16'384;
constexpr uint32_t MaxExportSsaa       = 4;
constexpr uint64_t MaxExportPixels     = (512ull * 1024 * 1024) / 4;
// Noise falls roughly with the square root of the pass count, so each doubling costs twice the render time.
constexpr uint32_t MaxExportExtraRenders = 1'000;

// The supersampled surface, not the output, is what the renderer and the capture path have to hold.
[[nodiscard]] constexpr bool supersampleFits(uint32_t width, uint32_t height, uint32_t ssaa) {
    if (ssaa == 0 || width == 0 || height == 0) return false;
    auto const scaledWidth  = static_cast<uint64_t>(width) * ssaa;
    auto const scaledHeight = static_cast<uint64_t>(height) * ssaa;
    return scaledWidth <= MaxExportResolution && scaledHeight <= MaxExportResolution
        && scaledWidth * scaledHeight <= MaxExportPixels;
}

struct ExportSettings {
    std::filesystem::path outputDirectory{"mods/playback/exports"};
    std::string           outputName{"replay-export"};
    int64_t               startTick{};
    int64_t               endTick{};
    FrameRate             frameRate{};
    // Derived from container when the plan is compiled; set container, not this.
    ExportFormat format{ExportFormat::Mp4Video};

    uint32_t resolutionX{};
    uint32_t resolutionY{};
    uint32_t ssaa{1};
    uint32_t warmupFrames{60};
    // Extra renders per frame so ray-traced temporal accumulation can settle; each one costs a full render.
    uint32_t extraRenders{0};
    // The defaults are what the writer used before these were configurable.
    VideoEncodeSpeed encodeSpeed{VideoEncodeSpeed::Quality};
    // Exact libx264 CRF from the legacy dialog; overrides quality for libx264 unless it is Lossless.
    std::optional<uint32_t> videoCrf;
    // Defaults reproduce the fixed libx264 MP4 output: High is CRF 18.
    ExportContainer      container{ExportContainer::Mp4};
    ExportVideoCodec     videoCodec{ExportVideoCodec::H264};
    ExportEncoderBackend encoder{ExportEncoderBackend::Software};
    ExportQuality        quality{ExportQuality::High};
    bool                 transparentBackground{false};
    // Capture game audio during export: muxed into the video, written as a sidecar .wav when the container has no
    // audio.
    bool audio{true};
    // Mix enabled external audio tracks; stays active even when fixed-interval timelapse disables game audio capture.
    bool externalAudio{true};
    // Mono is an equal-weight fold of the stereo capture.
    bool audioStereo{true};
    // Muxed containers only; the sidecar of a PNG sequence or GIF stays an uncompressed WAV.
    AudioCodec audioCodec{AudioCodec::Aac};
    uint32_t   audioBitrateKbps{192};
    // Leave the whole HUD out of the captured frames, whatever the preview shows.
    bool                     hideHud{false};
    ExportRangeMode          rangeMode{ExportRangeMode::EnabledClips};
    std::vector<std::string> selectedClipIds;
    bool                     timelapse{false};
    uint32_t                 timelapseIntervalMs{1000};

    bool operator==(ExportSettings const&) const = default;
};

enum class ExportError : uint8_t {
    None,
    InvalidSettings,
    InvalidTimeline,
    InvalidOutputPath,
    OutputExists,
    DirectoryCreateFailed,
    WriterUnavailable,
    ReplayUnavailable,
    CaptureUnavailable,
    CaptureFailed,
    InvalidFrame,
    FrameOutOfOrder,
    FrameCountMismatch,
    WriteFailed,
    Cancelled,
};

enum class ExportState : uint8_t {
    Idle,
    Preparing,
    Running,
    // Frame capture is parked between two frames; the writer and the encoder process stay open.
    Paused,
    Finalizing,
    Cancelling,
    Completed,
    Cancelled,
    Faulted,
};

// Paused counts as active: the export still owns the replay, the preview and the writer until it is resumed or
// cancelled.
[[nodiscard]] constexpr bool isExportActive(ExportState state) noexcept {
    return state == ExportState::Preparing || state == ExportState::Running || state == ExportState::Paused
        || state == ExportState::Finalizing || state == ExportState::Cancelling;
}

// Only a running export can pause; once it is finishing or cancelling a pause request does nothing.
[[nodiscard]] constexpr bool canPauseExport(ExportState state) noexcept { return state == ExportState::Running; }

[[nodiscard]] constexpr bool canResumeExport(ExportState state) noexcept { return state == ExportState::Paused; }

struct ExportStatus {
    ExportState           state{ExportState::Idle};
    ExportError           error{ExportError::None};
    ExportFormat          format{ExportFormat::PngSequence};
    std::string           message;
    std::filesystem::path outputPath;
    std::filesystem::path latestFramePath;
    uint64_t              submittedFrames{};
    uint64_t              writtenFrames{};
    uint64_t              totalFrames{};
    uint32_t              batchIndex{0};
    uint32_t              batchTotal{0};
    std::string           batchLabel;
    int64_t               requestedStartTick{0};
    int64_t               requestedEndTick{0};
    int64_t               effectiveStartTick{0};
    int64_t               effectiveEndTick{0};
    uint64_t              outputBytes{0};
    double                elapsedSeconds{0.0};
    uint32_t              outputWidth{0};
    uint32_t              outputHeight{0};
    FrameRate             outputFrameRate{};
    ExportContainer       outputContainer{ExportContainer::Mp4};
    ExportVideoCodec      outputCodec{ExportVideoCodec::H264};
};

struct ExportFramePlan {
    int64_t              replayTickNumerator{};
    int64_t              replayTickDenominator{1};
    int64_t              clientTickNumerator{};
    int64_t              clientTickDenominator{1};
    visuals::FrameTicket ticket;
    bool                 hardCut{false};
    bool                 muteAudio{false};
    bool                 worldFrozen{false};
};

struct CompiledExportSegment {
    int64_t  inTick{};
    int64_t  outTick{};
    uint64_t firstFrame{};
    uint64_t frameCount{};
    int64_t  replayStartNumerator{};
    int64_t  replayStepNumerator{};
    int64_t  replayDenominator{1};
    int64_t  maxNumerator{};
    bool     hardCutBefore{false};
    bool     muteAudio{false};
};

struct CompiledExportPlan {
    ExportSettings                     settings;
    std::filesystem::path              outputPath;
    uint64_t                           frameCount{};
    int64_t                            replayTickStartNumerator{};
    int64_t                            replayTickStepNumerator{};
    int64_t                            replayTickDenominator{1};
    int64_t                            requestedStartTick{0};
    int64_t                            requestedEndTick{0};
    int64_t                            effectiveStartTick{0};
    int64_t                            effectiveEndTick{0};
    int64_t                            leadingGapTicks{0};
    int64_t                            trailingGapTicks{0};
    int64_t                            interiorGapTicks{0};
    std::vector<CompiledExportSegment> segments;
    std::vector<ExportFramePlan>       precomputedFrames;

    [[nodiscard]] constexpr int64_t totalGapTicks() const noexcept {
        return leadingGapTicks + trailingGapTicks + interiorGapTicks;
    }
    [[nodiscard]] constexpr bool hasRangeGap() const noexcept { return totalGapTicks() > 0; }

    [[nodiscard]] std::optional<ExportFramePlan> frame(uint64_t frameIndex) const;
};

struct ExportPlanCompileResult {
    std::optional<CompiledExportPlan> plan;
    ExportError                       error{ExportError::None};
    std::string                       message;

    [[nodiscard]] explicit operator bool() const { return plan.has_value(); }
};

} // namespace playback::exporting
