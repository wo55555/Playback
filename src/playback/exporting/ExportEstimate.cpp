#include "playback/exporting/ExportEstimate.h"

#include "playback/exporting/EncoderCatalog.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace playback::exporting {

namespace {

constexpr double ReferencePixels = 1920.0 * 1080.0;
constexpr double ReferenceFps    = 60.0;

// Bits per pixel per frame of the software encoder at 1080p 60 for replay footage, indexed Low / Medium / High /
// Lossless. The middle of the estimate; the range spans LossyLowFactor..LossyHighFactor around it.
// Measured: 240 frames of 1080p 60 through h264_nvenc at High (CQ 19) came to 864,477 bytes, 0.014 bits per pixel.
constexpr std::array<double, 4> H264Bpp{0.0047, 0.0090, 0.0170, 2.0};
constexpr std::array<double, 4> H265Bpp{0.0033, 0.0061, 0.0113, 1.6};
constexpr std::array<double, 4> Av1Bpp{0.0028, 0.0052, 0.0094, 0.0094};
constexpr std::array<double, 4> Vp9Bpp{0.0038, 0.0071, 0.0132, 1.6};
constexpr double                LossyLowFactor  = 0.4;
constexpr double                LossyHighFactor = 2.5;
// Bounds of the learned actual / estimated size ratio.
constexpr double MinSizeCorrection = 0.25;
constexpr double MaxSizeCorrection = 4.0;
// Hardware encoders spend more bits than the software ones at the same quality setting.
constexpr double HardwareFactor = 1.3;
// Bits per pixel fall a little as the frame grows or the frame rate rises.
constexpr double ResolutionExponent = -0.15;
constexpr double FpsExponent        = -0.3;

// ProRes data rates in Mb/s at 1080p 60 as prores_ks writes replay footage: 422 LT / 422 / 422 HQ, and 4444 when
// alpha is kept. Measured: 180 frames of 1080p 60 in 422 HQ (yuv422p10le) came to 159.1 MB, 424 Mb/s, and 90 frames
// in 4444 with alpha came to 294,966,702 bytes, 1573 Mb/s. LT and 422 keep their nominal ratios to HQ (0.47, 0.67).
constexpr std::array<double, 3> ProResMbps{198.0, 283.0, 424.0};
constexpr double                ProRes4444Mbps = 1573.0;

// Bytes per pixel per frame.
// PNG bytes per pixel of replay footage. Measured at 1080p: 180 opaque RGB frames came to 306.2 MB, 0.82 bytes per
// pixel, and 90 RGBA frames with a transparent background to 99.3 MB, 0.53 bytes per pixel, as the keyed sky
// compresses to almost nothing.
constexpr double PngRgbLowBytes   = 0.55;
constexpr double PngRgbHighBytes  = 1.10;
constexpr double PngRgbaLowBytes  = 0.33;
constexpr double PngRgbaHighBytes = 0.735;
constexpr double GifLowBytes  = 0.15;
constexpr double GifHighBytes = 0.6;

constexpr double FlacStereoKbps = 900.0;
// The sidecar WAV is 48 kHz 16-bit PCM.
constexpr double WavStereoKbps = 1536.0;

[[nodiscard]] std::size_t qualityIndex(ExportQuality quality) {
    auto const index = static_cast<std::size_t>(quality);
    return index < 4 ? index : 2;
}

[[nodiscard]] double framesPerSecond(FrameRate rate) {
    if (rate.numerator <= 0 || rate.denominator <= 0) return ReferenceFps;
    return static_cast<double>(rate.numerator) / static_cast<double>(rate.denominator);
}

[[nodiscard]] double audioKbps(ExportSettings const& settings) {
    if (!settings.audio) return 0.0;
    double const channels = settings.audioStereo ? 1.0 : 0.5;
    if (!containerMuxesAudio(settings.container)) return WavStereoKbps * channels;
    if (!audioCodecUsesBitrate(settings.audioCodec)) return FlacStereoKbps * (settings.audioStereo ? 1.0 : 0.55);
    return std::clamp(settings.audioBitrateKbps, MinExportAudioBitrateKbps, MaxExportAudioBitrateKbps);
}

[[nodiscard]] uint64_t toBytes(double value) { return value <= 0.0 ? 0 : static_cast<uint64_t>(std::llround(value)); }

// The video stream alone, before any learned correction.
struct VideoEstimate {
    double low{};
    double mid{};
    double high{};
};

[[nodiscard]] VideoEstimate estimateVideoBytes(
    ExportSettings const& settings,
    uint64_t              frameCount,
    std::string_view      encoderName,
    uint32_t              nativeWidth,
    uint32_t              nativeHeight
) {
    if (frameCount == 0) return {};
    uint32_t width  = settings.resolutionX;
    uint32_t height = settings.resolutionY;
    if (width == 0 && height == 0) {
        width  = nativeWidth;
        height = nativeHeight;
    }
    if (width == 0 || height == 0) return {};
    double const fps     = framesPerSecond(settings.frameRate);
    double const frames  = static_cast<double>(frameCount);
    double const seconds = frames / fps;
    double const pixels  = static_cast<double>(width) * height;
    bool const   alpha   = settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec);

    std::string encoder(encoderName);
    if (encoder.empty() || backendOfEncoder(encoder) == ExportEncoderBackend::Auto) {
        encoder = encoderNameFor(settings.videoCodec, ExportEncoderBackend::Software);
    }
    auto       quality   = settings.quality;
    auto const qualities = supportedQualities(settings.videoCodec, encoder);
    if (quality == ExportQuality::Lossless
        && std::find(qualities.begin(), qualities.end(), ExportQuality::Lossless) == qualities.end()) {
        quality = ExportQuality::High;
    }

    VideoEstimate video;
    switch (settings.videoCodec) {
    case ExportVideoCodec::ProRes: {
        double const mbps  = alpha ? ProRes4444Mbps : ProResMbps[std::min<std::size_t>(qualityIndex(quality), 2)];
        double const scale = (pixels * fps) / (ReferencePixels * ReferenceFps);
        double const bytes = mbps * 1e6 / 8.0 * scale * seconds;
        video              = {bytes * 0.85, bytes, bytes * 1.1};
        break;
    }
    case ExportVideoCodec::Png:
        video.low  = pixels * frames * (alpha ? PngRgbaLowBytes : PngRgbLowBytes);
        video.high = pixels * frames * (alpha ? PngRgbaHighBytes : PngRgbHighBytes);
        video.mid  = (video.low + video.high) * 0.5;
        break;
    case ExportVideoCodec::Gif:
        video.low  = pixels * frames * GifLowBytes;
        video.high = pixels * frames * GifHighBytes;
        video.mid  = (video.low + video.high) * 0.5;
        break;
    default: {
        auto const& table = settings.videoCodec == ExportVideoCodec::H265 ? H265Bpp
                          : settings.videoCodec == ExportVideoCodec::Av1  ? Av1Bpp
                          : settings.videoCodec == ExportVideoCodec::Vp9  ? Vp9Bpp
                                                                          : H264Bpp;
        double      bpp   = table[qualityIndex(quality)];
        if (quality != ExportQuality::Lossless) {
            bpp *= std::pow(pixels / ReferencePixels, ResolutionExponent) * std::pow(fps / ReferenceFps, FpsExponent);
        }
        if (backendOfEncoder(encoder) != ExportEncoderBackend::Software) bpp *= HardwareFactor;
        double const bytes = pixels * frames * bpp / 8.0;
        bool const   exact = quality == ExportQuality::Lossless;
        video              = {bytes * (exact ? 0.75 : LossyLowFactor), bytes, bytes * (exact ? 1.3 : LossyHighFactor)};
        break;
    }
    }
    return video;
}

} // namespace

std::string sizeCorrectionKey(ExportSettings const& settings) {
    std::string key(videoCodecName(settings.videoCodec));
    if (settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec)) return key + "-alpha";
    if (settings.videoCodec == ExportVideoCodec::ProRes) {
        constexpr std::array<char const*, 3> Profiles{"-lt", "-422", "-hq"};
        key += Profiles[std::min<std::size_t>(qualityIndex(settings.quality), 2)];
    }
    return key;
}

double sizeCorrection(ExportStats const& stats, std::string_view key) {
    auto const it = stats.sizeCorrection.find(key);
    if (it == stats.sizeCorrection.end() || !(it->second > 0.0)) return 1.0;
    return std::clamp(it->second, MinSizeCorrection, MaxSizeCorrection);
}

double blendSizeCorrection(std::optional<double> previous, double ratio) {
    double const clamped = std::clamp(ratio, MinSizeCorrection, MaxSizeCorrection);
    if (!previous || !(*previous > 0.0)) return clamped;
    return std::clamp(*previous * 0.5 + clamped * 0.5, MinSizeCorrection, MaxSizeCorrection);
}

ByteRange estimateOutputBytes(
    ExportSettings const& settings,
    uint64_t              frameCount,
    std::string_view      encoderName,
    ExportStats const*    stats,
    uint32_t              nativeWidth,
    uint32_t              nativeHeight
) {
    auto const video = estimateVideoBytes(settings, frameCount, encoderName, nativeWidth, nativeHeight);
    if (video.high <= 0.0) return {};
    double const correction = stats ? sizeCorrection(*stats, sizeCorrectionKey(settings)) : 1.0;
    double const seconds    = static_cast<double>(frameCount) / framesPerSecond(settings.frameRate);
    double const audioBytes = audioKbps(settings) * 1000.0 / 8.0 * seconds;
    return {toBytes(video.low * correction + audioBytes), toBytes(video.high * correction + audioBytes)};
}

uint64_t estimateVideoMidpointBytes(
    ExportSettings const& settings,
    uint64_t              frameCount,
    std::string_view      encoderName,
    uint32_t              nativeWidth,
    uint32_t              nativeHeight
) {
    return toBytes(estimateVideoBytes(settings, frameCount, encoderName, nativeWidth, nativeHeight).mid);
}

uint64_t
exportWorkPixels(ExportSettings const& settings, uint64_t frameCount, uint32_t nativeWidth, uint32_t nativeHeight) {
    uint32_t width  = settings.resolutionX;
    uint32_t height = settings.resolutionY;
    if (width == 0 && height == 0) {
        width  = nativeWidth;
        height = nativeHeight;
    }
    uint64_t const ssaa    = std::max<uint32_t>(settings.ssaa, 1);
    uint64_t const pixels  = static_cast<uint64_t>(width) * height * ssaa * ssaa;
    uint64_t const renders = frameCount * (1ull + settings.extraRenders) + settings.warmupFrames;
    return pixels * renders;
}

std::optional<double>
estimateDurationSeconds(ExportSettings const& settings, uint64_t frameCount, ExportStats const& stats) {
    if (!stats.pixelsPerSecond || *stats.pixelsPerSecond <= 0.0) return std::nullopt;
    return static_cast<double>(exportWorkPixels(settings, frameCount)) / *stats.pixelsPerSecond;
}

namespace {

struct ScaledUnit {
    double      divisor;
    char const* unit;
};

[[nodiscard]] ScaledUnit unitFor(uint64_t bytes) {
    constexpr double Kb = 1024.0;
    if (bytes >= Kb * Kb * Kb) return {Kb * Kb * Kb, "GB"};
    if (bytes >= Kb * Kb) return {Kb * Kb, "MB"};
    if (bytes >= Kb) return {Kb, "KB"};
    return {1.0, "B"};
}

[[nodiscard]] std::string number(double value) {
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), value < 10.0 && value != std::floor(value) ? "%.1f" : "%.0f", value);
    return buffer;
}

} // namespace

std::string formatBytes(uint64_t bytes) {
    auto const unit = unitFor(bytes);
    return number(static_cast<double>(bytes) / unit.divisor) + " " + unit.unit;
}

std::string formatByteRange(ByteRange range) {
    auto const unit = unitFor(range.high);
    auto const low  = number(static_cast<double>(range.low) / unit.divisor);
    auto const high = number(static_cast<double>(range.high) / unit.divisor);
    if (low == high) return high + " " + unit.unit;
    return low + "-" + high + " " + unit.unit;
}

char const* estimateApproxLangKey() { return "estimateApprox"; }
char const* estimateTimeUnknownLangKey() { return "estimateTimeUnknown"; }

} // namespace playback::exporting
