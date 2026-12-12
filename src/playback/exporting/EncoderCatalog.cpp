#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/media/AvSupport.h"

#include <algorithm>
#include <array>
#include <atomic>

namespace playback::exporting {

namespace {

enum class EncoderFamily : uint8_t {
    Unknown,
    X264,
    X265,
    SvtAv1,
    Vpx,
    Nvenc,
    Amf,
    Qsv,
    MediaFoundation,
    MediaCodec,
    ProRes,
    Gif,
    Png,
};

[[nodiscard]] EncoderFamily familyOf(std::string_view name) {
    if (name == "libx264") return EncoderFamily::X264;
    if (name == "libx265") return EncoderFamily::X265;
    if (name == "libsvtav1") return EncoderFamily::SvtAv1;
    if (name == "libvpx-vp9") return EncoderFamily::Vpx;
    if (name == "prores_ks") return EncoderFamily::ProRes;
    if (name == "gif") return EncoderFamily::Gif;
    if (name == "png") return EncoderFamily::Png;
    if (name.ends_with("_nvenc")) return EncoderFamily::Nvenc;
    if (name.ends_with("_amf")) return EncoderFamily::Amf;
    if (name.ends_with("_qsv")) return EncoderFamily::Qsv;
    if (name.ends_with("_mf")) return EncoderFamily::MediaFoundation;
    if (name.ends_with("_mediacodec")) return EncoderFamily::MediaCodec;
    return EncoderFamily::Unknown;
}

// Quality levels, indexed Low / Medium / High; Lossless uses each encoder's own switch.
//   libx264, libx265       -crf 28 / 23 / 18          lossless: -qp 0 / -x265-params lossless=1
//   *_nvenc                -rc vbr -cq 28 / 23 / 19 -b:v 0   lossless: -tune lossless (H.264 and HEVC only)
//   av1_nvenc              -rc vbr -cq 40 / 32 / 24 -b:v 0   (AV1 0-63 scale)
//   *_amf                  -rc cqp -qp_i/-qp_p 28 / 23 / 18
//   av1_amf                -rc cqp -qp_i/-qp_p 160 / 128 / 96   (AV1 q-index, 0-255)
//   *_qsv                  -global_quality 28 / 23 / 18   (ICQ, clipped to 1-51 for every codec)
//   *_mf                   -rate_control quality -quality 40 / 60 / 80
//   libsvtav1              -crf 40 / 32 / 24   presets 7 / 8 / 9 (SVT-AV1 4.x remaps 12 and warns from 10 up)
//   libvpx-vp9             -crf 40 / 32 / 24 -b:v 0 -row-mt 1   lossless: -lossless 1
//   prores_ks              -profile:v 1 / 2 / 3 (422 LT / 422 / 422 HQ), 4 (4444) with alpha
// No lossless mode: AMF, QSV, Media Foundation, SVT-AV1, ProRes, AV1 NVENC. GIF and PNG have one fixed quality.
constexpr std::array<int, 3> CrfLevels{28, 23, 18};
constexpr std::array<int, 3> NvencCqLevels{28, 23, 19};
constexpr std::array<int, 3> QpLevels{28, 23, 18};
constexpr std::array<int, 3> Av1AmfQpLevels{160, 128, 96};
constexpr std::array<int, 3> MfQualityLevels{40, 60, 80};
constexpr std::array<int, 3> Av1Vp9CrfLevels{40, 32, 24};
constexpr std::array<int, 3>    ProResProfiles{1, 2, 3};
constexpr int                   ProRes4444Profile = 4;
constexpr std::array<double, 3> MediaCodecBpp{0.07, 0.14, 0.24};
constexpr int64_t               MinMediaCodecBitRate = 1'500'000;
constexpr int64_t               MaxMediaCodecBitRate = 80'000'000;

[[nodiscard]] char const* muxerNameFor(ExportContainer container) {
    switch (container) {
    case ExportContainer::Mp4:
        return "mp4";
    case ExportContainer::Mov:
        return "mov";
    case ExportContainer::Mkv:
        return "matroska";
    case ExportContainer::WebM:
        return "webm";
    case ExportContainer::Gif:
        return "gif";
    case ExportContainer::PngSequence:
    default:
        return "";
    }
}

[[nodiscard]] int nvencCq(std::string_view encoderName, std::size_t level) {
    return encoderName == "av1_nvenc" ? Av1Vp9CrfLevels[level] : NvencCqLevels[level];
}

[[nodiscard]] int amfQp(std::string_view encoderName, std::size_t level) {
    return encoderName == "av1_amf" ? Av1AmfQpLevels[level] : QpLevels[level];
}

[[nodiscard]] std::size_t levelIndex(ExportQuality quality) {
    switch (quality) {
    case ExportQuality::Low:
        return 0;
    case ExportQuality::Medium:
        return 1;
    case ExportQuality::High:
    case ExportQuality::Lossless:
    default:
        return 2;
    }
}

[[nodiscard]] char const* nvencPreset(VideoEncodeSpeed speed) {
    switch (speed) {
    case VideoEncodeSpeed::Fast:
        return "p4";
    case VideoEncodeSpeed::Fastest:
        return "p1";
    case VideoEncodeSpeed::Quality:
    default:
        return "p6";
    }
}

[[nodiscard]] char const* amfQuality(VideoEncodeSpeed speed) {
    switch (speed) {
    case VideoEncodeSpeed::Fast:
        return "balanced";
    case VideoEncodeSpeed::Fastest:
        return "speed";
    case VideoEncodeSpeed::Quality:
    default:
        return "quality";
    }
}

[[nodiscard]] char const* qsvPreset(VideoEncodeSpeed speed) {
    switch (speed) {
    case VideoEncodeSpeed::Fast:
        return "faster";
    case VideoEncodeSpeed::Fastest:
        return "veryfast";
    case VideoEncodeSpeed::Quality:
    default:
        return "medium";
    }
}

[[nodiscard]] int svtAv1Preset(VideoEncodeSpeed speed) {
    switch (speed) {
    case VideoEncodeSpeed::Fast:
        return 8;
    case VideoEncodeSpeed::Fastest:
        return 9;
    case VideoEncodeSpeed::Quality:
    default:
        return 7;
    }
}

[[nodiscard]] int vp9CpuUsed(VideoEncodeSpeed speed) {
    switch (speed) {
    case VideoEncodeSpeed::Fast:
        return 4;
    case VideoEncodeSpeed::Fastest:
        return 5;
    case VideoEncodeSpeed::Quality:
    default:
        return 2;
    }
}

[[nodiscard]] bool supportsLossless(EncoderFamily family, std::string_view encoderName) {
    switch (family) {
    case EncoderFamily::X264:
    case EncoderFamily::X265:
    case EncoderFamily::Vpx:
        return true;
    case EncoderFamily::Nvenc:
        return encoderName != "av1_nvenc";
    default:
        return false;
    }
}

[[nodiscard]] char const* pixelFormatFor(EncoderFamily family, bool alpha) {
    switch (family) {
    case EncoderFamily::Qsv:
    case EncoderFamily::MediaCodec:
        return "nv12";
    case EncoderFamily::Vpx:
        return alpha ? "yuva420p" : "yuv420p";
    case EncoderFamily::ProRes:
        return alpha ? "yuva444p10le" : "yuv422p10le";
    case EncoderFamily::Png:
        return alpha ? "rgba" : "rgb24";
    case EncoderFamily::Gif:
        // The gif encoder picks its own palette format from the rgba input.
        return nullptr;
    default:
        return "yuv420p";
    }
}

[[nodiscard]] bool chromaSubsampled(std::string_view pixelFormat) {
    return pixelFormat == "yuv420p" || pixelFormat == "nv12" || pixelFormat == "yuva420p"
        || pixelFormat == "yuv422p10le";
}

constexpr std::array<ExportEncoderBackend, 6> AutoOrder{
    ExportEncoderBackend::Nvenc,
    ExportEncoderBackend::Amf,
    ExportEncoderBackend::Qsv,
    ExportEncoderBackend::MediaCodec,
    ExportEncoderBackend::Software,
    ExportEncoderBackend::MediaFoundation,
};

} // namespace

std::vector<ExportVideoCodec> codecsForContainer(ExportContainer container) {
    using C = ExportVideoCodec;
    switch (container) {
    case ExportContainer::Mp4:
        return {C::H264, C::H265, C::Av1};
    case ExportContainer::Mkv:
        return {C::H264, C::H265, C::Av1, C::Vp9, C::ProRes};
    case ExportContainer::Mov:
        return {C::H264, C::H265, C::ProRes};
    case ExportContainer::WebM:
        return {C::Vp9, C::Av1};
    case ExportContainer::Gif:
        return {C::Gif};
    case ExportContainer::PngSequence:
        return {C::Png};
    }
    return {};
}

bool containerSupportsCodec(ExportContainer container, ExportVideoCodec codec) {
    auto const codecs = codecsForContainer(container);
    return std::find(codecs.begin(), codecs.end(), codec) != codecs.end();
}

ExportVideoCodec defaultCodecForContainer(ExportContainer container) {
    switch (container) {
    case ExportContainer::Mov:
        return ExportVideoCodec::ProRes;
    case ExportContainer::WebM:
        return ExportVideoCodec::Vp9;
    case ExportContainer::Gif:
        return ExportVideoCodec::Gif;
    case ExportContainer::PngSequence:
        return ExportVideoCodec::Png;
    case ExportContainer::Mp4:
    case ExportContainer::Mkv:
    default:
        return ExportVideoCodec::H264;
    }
}

char const* containerExtension(ExportContainer container) {
    switch (container) {
    case ExportContainer::Mp4:
        return ".mp4";
    case ExportContainer::Mkv:
        return ".mkv";
    case ExportContainer::Mov:
        return ".mov";
    case ExportContainer::WebM:
        return ".webm";
    case ExportContainer::Gif:
        return ".gif";
    case ExportContainer::PngSequence:
    default:
        return "";
    }
}

char const* containerName(ExportContainer container) {
    switch (container) {
    case ExportContainer::Mp4:
        return "mp4";
    case ExportContainer::Mkv:
        return "mkv";
    case ExportContainer::Mov:
        return "mov";
    case ExportContainer::WebM:
        return "webm";
    case ExportContainer::Gif:
        return "gif";
    case ExportContainer::PngSequence:
        return "png-sequence";
    default:
        return "unknown";
    }
}

char const* videoCodecName(ExportVideoCodec codec) {
    switch (codec) {
    case ExportVideoCodec::H264:
        return "h264";
    case ExportVideoCodec::H265:
        return "h265";
    case ExportVideoCodec::Av1:
        return "av1";
    case ExportVideoCodec::Vp9:
        return "vp9";
    case ExportVideoCodec::ProRes:
        return "prores";
    case ExportVideoCodec::Gif:
        return "gif";
    case ExportVideoCodec::Png:
        return "png";
    default:
        return "unknown";
    }
}

char const* backendName(ExportEncoderBackend backend) {
    switch (backend) {
    case ExportEncoderBackend::Auto:
        return "auto";
    case ExportEncoderBackend::Software:
        return "software";
    case ExportEncoderBackend::Nvenc:
        return "nvenc";
    case ExportEncoderBackend::Amf:
        return "amf";
    case ExportEncoderBackend::Qsv:
        return "qsv";
    case ExportEncoderBackend::MediaFoundation:
        return "mediafoundation";
    case ExportEncoderBackend::MediaCodec:
        return "mediacodec";
    default:
        return "unknown";
    }
}

char const* qualityName(ExportQuality quality) {
    switch (quality) {
    case ExportQuality::Low:
        return "low";
    case ExportQuality::Medium:
        return "medium";
    case ExportQuality::High:
        return "high";
    case ExportQuality::Lossless:
        return "lossless";
    default:
        return "unknown";
    }
}

bool supportsAlpha(ExportContainer container, ExportVideoCodec codec) {
    switch (container) {
    case ExportContainer::Mov:
    case ExportContainer::Mkv:
        // ProRes 4444 carries alpha inside the bitstream, so the container does not have to know about it.
        return codec == ExportVideoCodec::ProRes;
    case ExportContainer::WebM:
        return codec == ExportVideoCodec::Vp9;
    case ExportContainer::PngSequence:
        return codec == ExportVideoCodec::Png;
    default:
        return false;
    }
}

// Checked against the bundled muxers: mov rejects Opus and FLAC, webm only takes Opus (and Vorbis, not bundled).
std::vector<AudioCodec> audioCodecsForContainer(ExportContainer container) {
    switch (container) {
    case ExportContainer::Mp4:
    case ExportContainer::Mkv:
        return {AudioCodec::Aac, AudioCodec::Opus, AudioCodec::Flac};
    case ExportContainer::Mov:
        return {AudioCodec::Aac};
    case ExportContainer::WebM:
        return {AudioCodec::Opus};
    case ExportContainer::Gif:
    case ExportContainer::PngSequence:
    default:
        return {};
    }
}

bool containerMuxesAudio(ExportContainer container) { return !audioCodecsForContainer(container).empty(); }

bool supportsAudio(ExportContainer container, AudioCodec codec) {
    auto const codecs = audioCodecsForContainer(container);
    return std::find(codecs.begin(), codecs.end(), codec) != codecs.end();
}

std::vector<std::string> buildAudioMuxArgs(ExportContainer container, AudioCodec codec, uint32_t bitrateKbps) {
    std::vector<std::string> args{"-c:v", "copy", "-c:a", ffmpegAudioEncoder(codec)};
    // ffmpeg's own Opus encoder, and FLAC inside MP4 on older builds, only run with the experimental flag.
    if (codec != AudioCodec::Aac) {
        args.emplace_back("-strict");
        args.emplace_back("-2");
    }
    if (audioCodecUsesBitrate(codec)) {
        auto const kbps = std::clamp(bitrateKbps, MinExportAudioBitrateKbps, MaxExportAudioBitrateKbps);
        args.emplace_back("-b:a");
        args.push_back(std::to_string(kbps) + "k");
    }
    if (container == ExportContainer::Mp4 || container == ExportContainer::Mov) {
        args.emplace_back("-movflags");
        args.emplace_back("+faststart");
    }
    return args;
}

AudioEncoderPlan buildAudioEncoderPlan(ExportContainer container, AudioCodec codec, uint32_t bitrateKbps) {
    AudioEncoderPlan plan;
    plan.encoderName  = ffmpegAudioEncoder(codec);
    plan.muxerName    = muxerNameFor(container);
    plan.experimental = (codec != AudioCodec::Aac);
    if (audioCodecUsesBitrate(codec)) {
        auto const kbps = std::clamp(bitrateKbps, MinExportAudioBitrateKbps, MaxExportAudioBitrateKbps);
        plan.bitRate    = static_cast<int64_t>(kbps) * 1000;
    }
    if (container == ExportContainer::Mp4 || container == ExportContainer::Mov) {
        plan.muxerOptions.push_back({"movflags", "+faststart"});
    }
    return plan;
}

char const* encoderNameFor(ExportVideoCodec codec, ExportEncoderBackend backend) {
    using B = ExportEncoderBackend;
    switch (codec) {
    case ExportVideoCodec::H264:
        switch (backend) {
        case B::Software:
            return "libx264";
        case B::Nvenc:
            return "h264_nvenc";
        case B::Amf:
            return "h264_amf";
        case B::Qsv:
            return "h264_qsv";
        case B::MediaFoundation:
            return "h264_mf";
        case B::MediaCodec:
            return "h264_mediacodec";
        default:
            return "";
        }
    case ExportVideoCodec::H265:
        switch (backend) {
        case B::Software:
            return "libx265";
        case B::Nvenc:
            return "hevc_nvenc";
        case B::Amf:
            return "hevc_amf";
        case B::Qsv:
            return "hevc_qsv";
        case B::MediaFoundation:
            return "hevc_mf";
        case B::MediaCodec:
            return "hevc_mediacodec";
        default:
            return "";
        }
    case ExportVideoCodec::Av1:
        switch (backend) {
        case B::Software:
            return "libsvtav1";
        case B::Nvenc:
            return "av1_nvenc";
        case B::Amf:
            return "av1_amf";
        case B::Qsv:
            return "av1_qsv";
        case B::MediaCodec:
            return "av1_mediacodec";
        default:
            return "";
        }
    case ExportVideoCodec::Vp9:
        if (backend == B::Software) return "libvpx-vp9";
        if (backend == B::MediaCodec) return "vp9_mediacodec";
        return "";
    case ExportVideoCodec::ProRes:
        return backend == B::Software ? "prores_ks" : "";
    case ExportVideoCodec::Gif:
        return backend == B::Software ? "gif" : "";
    case ExportVideoCodec::Png:
        return backend == B::Software ? "png" : "";
    }
    return "";
}

ExportEncoderBackend backendOfEncoder(std::string_view encoderName) {
    switch (familyOf(encoderName)) {
    case EncoderFamily::Nvenc:
        return ExportEncoderBackend::Nvenc;
    case EncoderFamily::Amf:
        return ExportEncoderBackend::Amf;
    case EncoderFamily::Qsv:
        return ExportEncoderBackend::Qsv;
    case EncoderFamily::MediaFoundation:
        return ExportEncoderBackend::MediaFoundation;
    case EncoderFamily::MediaCodec:
        return ExportEncoderBackend::MediaCodec;
    case EncoderFamily::Unknown:
        return ExportEncoderBackend::Auto;
    default:
        return ExportEncoderBackend::Software;
    }
}

std::string
resolveEncoder(ExportVideoCodec codec, ExportEncoderBackend backend, EncoderCapabilities const& caps, bool alpha) {
    if (backend != ExportEncoderBackend::Auto) {
        if (alpha && backend != ExportEncoderBackend::Software) return {};
        std::string_view const name = encoderNameFor(codec, backend);
        return !name.empty() && caps.has(name) ? std::string(name) : std::string();
    }
    for (auto const candidate : AutoOrder) {
        if (alpha && candidate != ExportEncoderBackend::Software) continue;
        std::string_view const name = encoderNameFor(codec, candidate);
        if (!name.empty() && caps.has(name)) return std::string(name);
    }
    return {};
}

std::vector<ExportEncoderBackend> availableBackends(ExportVideoCodec codec, EncoderCapabilities const& caps) {
    std::vector<ExportEncoderBackend> backends;
    for (auto const candidate : AutoOrder) {
        std::string_view const name = encoderNameFor(codec, candidate);
        if (!name.empty() && caps.has(name)) backends.push_back(candidate);
    }
    return backends;
}

std::vector<ExportQuality> supportedQualities(ExportVideoCodec codec, std::string_view encoderName) {
    if (codec == ExportVideoCodec::Gif || codec == ExportVideoCodec::Png) return {};
    auto const family = familyOf(encoderName);
    if (family == EncoderFamily::Unknown || family == EncoderFamily::Gif || family == EncoderFamily::Png) return {};
    std::vector<ExportQuality> qualities{ExportQuality::Low, ExportQuality::Medium, ExportQuality::High};
    if (supportsLossless(family, encoderName)) qualities.push_back(ExportQuality::Lossless);
    return qualities;
}

std::vector<std::string> buildVideoEncodeArgs(ExportSettings const& settings, std::string_view encoderName) {
    auto const family   = familyOf(encoderName);
    bool const alpha    = settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec);
    bool const lossless = settings.quality == ExportQuality::Lossless && supportsLossless(family, encoderName);
    auto const level    = levelIndex(settings.quality);
    auto const speed    = settings.encodeSpeed;

    std::vector<std::string> args{"-c:v", std::string(encoderName)};
    auto                     add = [&args](std::string a, std::string b) {
        args.push_back(std::move(a));
        args.push_back(std::move(b));
    };

    switch (family) {
    case EncoderFamily::X264:
        add("-preset", x264Preset(speed));
        if (lossless) add("-qp", "0");
        else add("-crf", std::to_string(settings.videoCrf.value_or(CrfLevels[level])));
        break;
    case EncoderFamily::X265:
        add("-preset", x264Preset(speed));
        if (lossless) add("-x265-params", "lossless=1");
        else add("-crf", std::to_string(CrfLevels[level]));
        break;
    case EncoderFamily::Nvenc:
        add("-preset", nvencPreset(speed));
        if (lossless) {
            add("-tune", "lossless");
        } else {
            add("-rc", "vbr");
            add("-cq", std::to_string(nvencCq(encoderName, level)));
            add("-b:v", "0");
        }
        break;
    case EncoderFamily::Amf:
        add("-quality", amfQuality(speed));
        add("-rc", "cqp");
        add("-qp_i", std::to_string(amfQp(encoderName, level)));
        add("-qp_p", std::to_string(amfQp(encoderName, level)));
        break;
    case EncoderFamily::Qsv:
        add("-preset", qsvPreset(speed));
        add("-global_quality", std::to_string(QpLevels[level]));
        break;
    case EncoderFamily::MediaFoundation:
        add("-rate_control", "quality");
        add("-quality", std::to_string(MfQualityLevels[level]));
        break;
    case EncoderFamily::SvtAv1:
        add("-preset", std::to_string(svtAv1Preset(speed)));
        add("-crf", std::to_string(Av1Vp9CrfLevels[level]));
        break;
    case EncoderFamily::Vpx:
        add("-deadline", "good");
        add("-cpu-used", std::to_string(vp9CpuUsed(speed)));
        if (lossless) {
            add("-lossless", "1");
        } else {
            add("-crf", std::to_string(Av1Vp9CrfLevels[level]));
            add("-b:v", "0");
        }
        add("-row-mt", "1");
        break;
    case EncoderFamily::ProRes:
        add("-profile:v", std::to_string(alpha ? ProRes4444Profile : ProResProfiles[level]));
        break;
    default:
        break;
    }

    if (char const* pixelFormat = pixelFormatFor(family, alpha)) {
        if (chromaSubsampled(pixelFormat)) add("-vf", "pad=ceil(iw/2)*2:ceil(ih/2)*2");
        add("-pix_fmt", pixelFormat);
    }
    if (settings.container == ExportContainer::Mp4 || settings.container == ExportContainer::Mov) {
        add("-movflags", "+faststart");
    }
    return args;
}

VideoEncoderPlan buildVideoEncoderPlan(ExportSettings const& settings, std::string_view encoderName) {
    auto const family   = familyOf(encoderName);
    bool const alpha    = settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec);
    bool const lossless = settings.quality == ExportQuality::Lossless && supportsLossless(family, encoderName);
    auto const level    = levelIndex(settings.quality);
    auto const speed    = settings.encodeSpeed;

    VideoEncoderPlan plan;
    plan.encoderName = std::string(encoderName);
    plan.muxerName   = muxerNameFor(settings.container);

    auto addOpt = [&plan](std::string key, std::string value) {
        plan.codecOptions.push_back({std::move(key), std::move(value)});
    };

    switch (family) {
    case EncoderFamily::X264:
        addOpt("preset", x264Preset(speed));
        if (lossless) addOpt("qp", "0");
        else addOpt("crf", std::to_string(settings.videoCrf.value_or(CrfLevels[level])));
        break;
    case EncoderFamily::X265:
        addOpt("preset", x264Preset(speed));
        if (lossless) addOpt("x265-params", "lossless=1");
        else addOpt("crf", std::to_string(CrfLevels[level]));
        break;
    case EncoderFamily::Nvenc:
        addOpt("preset", nvencPreset(speed));
        if (lossless) {
            addOpt("tune", "lossless");
        } else {
            addOpt("rc", "vbr");
            addOpt("cq", std::to_string(nvencCq(encoderName, level)));
            plan.bitRate = 0;
        }
        break;
    case EncoderFamily::Amf:
        addOpt("quality", amfQuality(speed));
        addOpt("rc", "cqp");
        addOpt("qp_i", std::to_string(amfQp(encoderName, level)));
        addOpt("qp_p", std::to_string(amfQp(encoderName, level)));
        break;
    case EncoderFamily::Qsv:
        addOpt("preset", qsvPreset(speed));
        addOpt("global_quality", std::to_string(QpLevels[level]));
        break;
    case EncoderFamily::MediaFoundation:
        addOpt("rate_control", "quality");
        addOpt("quality", std::to_string(MfQualityLevels[level]));
        break;
    case EncoderFamily::MediaCodec: {
        double const fps    = settings.frameRate.denominator > 0 && settings.frameRate.numerator > 0
                                ? static_cast<double>(settings.frameRate.numerator)
                                   / static_cast<double>(settings.frameRate.denominator)
                                : 60.0;
        double const rawBps = static_cast<double>(settings.resolutionX) * static_cast<double>(settings.resolutionY)
                            * fps * MediaCodecBpp[level];
        plan.bitRate = std::clamp(static_cast<int64_t>(rawBps), MinMediaCodecBitRate, MaxMediaCodecBitRate);
        addOpt("bitrate_mode", "vbr");
        break;
    }
    case EncoderFamily::SvtAv1:
        addOpt("preset", std::to_string(svtAv1Preset(speed)));
        addOpt("crf", std::to_string(Av1Vp9CrfLevels[level]));
        break;
    case EncoderFamily::Vpx:
        addOpt("deadline", "good");
        addOpt("cpu-used", std::to_string(vp9CpuUsed(speed)));
        if (lossless) {
            addOpt("lossless", "1");
        } else {
            addOpt("crf", std::to_string(Av1Vp9CrfLevels[level]));
            plan.bitRate = 0;
        }
        addOpt("row-mt", "1");
        break;
    case EncoderFamily::ProRes:
        plan.profile = alpha ? ProRes4444Profile : ProResProfiles[level];
        break;
    case EncoderFamily::Gif:
    case EncoderFamily::Png:
    default:
        break;
    }

    if (family == EncoderFamily::Gif) {
        plan.pixelFormatName = "pal8";
    } else if (char const* pixelFormat = pixelFormatFor(family, alpha)) {
        plan.pixelFormatName = pixelFormat;
        plan.padToEven       = chromaSubsampled(plan.pixelFormatName);
    }

    if (settings.container == ExportContainer::Mp4 || settings.container == ExportContainer::Mov) {
        plan.muxerOptions.push_back({"movflags", "+faststart"});
    }
    return plan;
}

std::string qualityParamLabel(std::string_view encoderName, ExportQuality quality, bool alpha) {
    auto const family   = familyOf(encoderName);
    auto const level    = levelIndex(quality);
    bool const lossless = quality == ExportQuality::Lossless && supportsLossless(family, encoderName);
    switch (family) {
    case EncoderFamily::X264:
        return lossless ? "QP 0" : "CRF " + std::to_string(CrfLevels[level]);
    case EncoderFamily::X265:
    case EncoderFamily::Nvenc:
        if (lossless) return "Lossless";
        return family == EncoderFamily::X265 ? "CRF " + std::to_string(CrfLevels[level])
                                             : "CQ " + std::to_string(nvencCq(encoderName, level));
    case EncoderFamily::Amf:
        return "QP " + std::to_string(amfQp(encoderName, level));
    case EncoderFamily::Qsv:
        return "ICQ " + std::to_string(QpLevels[level]);
    case EncoderFamily::MediaFoundation:
        return "Quality " + std::to_string(MfQualityLevels[level]);
    case EncoderFamily::MediaCodec: {
        constexpr std::array<char const*, 3> names{"VBR Low", "VBR Medium", "VBR High"};
        return names[level];
    }
    case EncoderFamily::SvtAv1:
        return "CRF " + std::to_string(Av1Vp9CrfLevels[level]);
    case EncoderFamily::Vpx:
        return lossless ? "Lossless" : "CRF " + std::to_string(Av1Vp9CrfLevels[level]);
    case EncoderFamily::ProRes: {
        if (alpha) return "ProRes 4444";
        constexpr std::array<char const*, 3> names{"ProRes 422 LT", "ProRes 422", "ProRes 422 HQ"};
        return names[level];
    }
    case EncoderFamily::Gif:
        return "256 colors";
    case EncoderFamily::Png:
        return "Lossless";
    default:
        return {};
    }
}

namespace {

[[nodiscard]] std::vector<ExportEncoderIssue>
validateLayout(ExportSettings const& settings, bool hasExternalAudioTracks) {
    std::vector<ExportEncoderIssue> issues;
    if (!containerSupportsCodec(settings.container, settings.videoCodec)) {
        issues.push_back(ExportEncoderIssue::IncompatibleCodec);
    }
    if (settings.transparentBackground && !supportsAlpha(settings.container, settings.videoCodec)) {
        issues.push_back(ExportEncoderIssue::AlphaUnsupported);
    }
    bool const withAudio = settings.audio || (settings.externalAudio && hasExternalAudioTracks);
    if (withAudio && containerMuxesAudio(settings.container)
        && !supportsAudio(settings.container, settings.audioCodec)) {
        issues.push_back(ExportEncoderIssue::AudioIncompatible);
    }
    return issues;
}

// A PNG sequence is written in-process and never needs ffmpeg.exe.
[[nodiscard]] bool writtenInProcess(ExportSettings const& settings) {
    return settings.container == ExportContainer::PngSequence && settings.videoCodec == ExportVideoCodec::Png;
}

void checkQuality(ExportSettings const& settings, std::string_view encoder, std::vector<ExportEncoderIssue>& issues) {
    auto const qualities = supportedQualities(settings.videoCodec, encoder);
    if (!qualities.empty() && std::find(qualities.begin(), qualities.end(), settings.quality) == qualities.end()) {
        issues.push_back(ExportEncoderIssue::QualityUnsupported);
    }
}

} // namespace

std::vector<ExportEncoderIssue>
validate(ExportSettings const& settings, EncoderCapabilities const& caps, bool hasExternalAudioTracks) {
    auto issues = validateLayout(settings, hasExternalAudioTracks);
    if (writtenInProcess(settings)) return issues;
    bool const alpha   = settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec);
    auto const encoder = resolveEncoder(settings.videoCodec, settings.encoder, caps, alpha);
    if (encoder.empty()) {
        issues.push_back(ExportEncoderIssue::EncoderUnavailable);
        return issues;
    }
    checkQuality(settings, encoder, issues);
    return issues;
}

std::vector<ExportEncoderIssue> validate(ExportSettings const& settings, bool hasExternalAudioTracks) {
    auto issues = validateLayout(settings, hasExternalAudioTracks);
    if (writtenInProcess(settings)) return issues;
    bool const alpha = settings.transparentBackground && supportsAlpha(settings.container, settings.videoCodec);
    if (settings.encoder != ExportEncoderBackend::Auto) {
        if (alpha && settings.encoder != ExportEncoderBackend::Software) {
            issues.push_back(ExportEncoderIssue::EncoderUnavailable);
            return issues;
        }
        std::string_view const encoder = encoderNameFor(settings.videoCodec, settings.encoder);
        if (encoder.empty()) {
            issues.push_back(ExportEncoderIssue::EncoderUnavailable);
            return issues;
        }
        checkQuality(settings, encoder, issues);
        return issues;
    }

    bool anyCandidate       = false;
    bool anySupportsQuality = false;
    for (auto const candidate : AutoOrder) {
        if (alpha && candidate != ExportEncoderBackend::Software) continue;
        std::string_view const encoder = encoderNameFor(settings.videoCodec, candidate);
        if (encoder.empty()) continue;
        anyCandidate         = true;
        auto const qualities = supportedQualities(settings.videoCodec, encoder);
        if (qualities.empty() || std::find(qualities.begin(), qualities.end(), settings.quality) != qualities.end()) {
            anySupportsQuality = true;
            break;
        }
    }
    if (!anyCandidate) {
        issues.push_back(ExportEncoderIssue::EncoderUnavailable);
    } else if (!anySupportsQuality) {
        issues.push_back(ExportEncoderIssue::QualityUnsupported);
    }
    return issues;
}

char const* encoderIssueLangKey(ExportEncoderIssue issue) {
    switch (issue) {
    case ExportEncoderIssue::IncompatibleCodec:
        return "playback.refactorEditor.export.invalidCodec";
    case ExportEncoderIssue::AlphaUnsupported:
        return "playback.refactorEditor.export.invalidAlpha";
    case ExportEncoderIssue::EncoderUnavailable:
        return "playback.refactorEditor.export.encoderUnavailable";
    case ExportEncoderIssue::QualityUnsupported:
        return "playback.refactorEditor.export.invalidQuality";
    case ExportEncoderIssue::AudioIncompatible:
        return "playback.refactorEditor.export.invalidAudioCodec";
    }
    return "playback.refactorEditor.export.invalidSettings";
}

char const* encoderIssueMessage(ExportEncoderIssue issue) {
    switch (issue) {
    case ExportEncoderIssue::IncompatibleCodec:
        return "The video codec cannot be stored in the chosen container";
    case ExportEncoderIssue::AlphaUnsupported:
        return "The chosen container and codec cannot keep a transparent background";
    case ExportEncoderIssue::EncoderUnavailable:
        return "No usable encoder is available for the chosen codec and encoder";
    case ExportEncoderIssue::QualityUnsupported:
        return "The chosen encoder does not support this quality level";
    case ExportEncoderIssue::AudioIncompatible:
        return "The audio codec cannot be stored in the chosen container";
    }
    return "These export settings are not supported";
}

void applyLegacyExportFormat(ExportSettings& settings, ExportFormat format) {
    settings.container  = containerForExportFormat(format);
    settings.videoCodec = defaultCodecForContainer(settings.container);
    settings.format     = exportFormatForContainer(settings.container);
}

namespace {

std::atomic<DetectedEncoderCapabilitiesFn>   gDetectedProbe{nullptr};
std::atomic<EncoderCapabilitiesOrSoftwareFn> gOrSoftwareProbe{nullptr};

} // namespace

void setEncoderDetectionProbes(
    DetectedEncoderCapabilitiesFn   detectedFn,
    EncoderCapabilitiesOrSoftwareFn orSoftwareFn
) noexcept {
    gDetectedProbe.store(detectedFn, std::memory_order_release);
    gOrSoftwareProbe.store(orSoftwareFn, std::memory_order_release);
}

EncoderCapabilities encoderCapabilitiesOrSoftware() {
    if (auto const probe = gOrSoftwareProbe.load(std::memory_order_acquire)) return probe();
    // No probe has reported yet, so offer the software encoder the bundled build ships for every codec.
    EncoderCapabilities caps;
    for (auto const codec :
         {ExportVideoCodec::H264,
          ExportVideoCodec::H265,
          ExportVideoCodec::Av1,
          ExportVideoCodec::Vp9,
          ExportVideoCodec::ProRes,
          ExportVideoCodec::Gif,
          ExportVideoCodec::Png}) {
        if (char const* name = encoderNameFor(codec, ExportEncoderBackend::Software);
            name && *name != '\0' && (codec == ExportVideoCodec::Png || media::hasAvEncoder(name))) {
            caps.encoders.insert(name);
        }
    }
    return caps;
}

std::optional<EncoderCapabilities> detectedEncoderCapabilities() {
    if (auto const probe = gDetectedProbe.load(std::memory_order_acquire)) return probe();
    return encoderCapabilitiesOrSoftware();
}

} // namespace playback::exporting
