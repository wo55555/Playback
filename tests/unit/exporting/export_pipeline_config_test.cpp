#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportNormalize.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSummary.h"
#include "playback/media/AvSupport.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

constexpr double kMegabyte = 1024.0 * 1024.0;

bool hasOption(std::vector<AvKeyValueOption> const& options, std::string_view key, std::string_view value) {
    return std::any_of(options.begin(), options.end(), [&](AvKeyValueOption const& opt) {
        return opt.key == key && opt.value == value;
    });
}

bool hasOptionKey(std::vector<AvKeyValueOption> const& options, std::string_view key) {
    return std::any_of(options.begin(), options.end(), [&](AvKeyValueOption const& opt) { return opt.key == key; });
}

template <class T>
bool listed(std::vector<T> const& values, T value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

EncoderCapabilities makeAllEncoders() {
    EncoderCapabilities caps;
    for (char const* name :
         {"libx264",
          "libx265",
          "libsvtav1",
          "libvpx-vp9",
          "h264_nvenc",
          "hevc_nvenc",
          "av1_nvenc",
          "h264_amf",
          "hevc_amf",
          "av1_amf",
          "h264_qsv",
          "hevc_qsv",
          "av1_qsv",
          "h264_mf",
          "hevc_mf",
          "prores_ks",
          "gif",
          "png"}) {
        caps.encoders.insert(name);
    }
    return caps;
}

EncoderCapabilities makeSoftwareOnlyEncoders() {
    return EncoderCapabilities{
        {"libx264", "libx265", "libsvtav1", "libvpx-vp9", "prores_ks", "gif", "png", "h264_mf", "hevc_mf"}
    };
}

ExportSettings makeHdSettings(ExportVideoCodec codec, ExportQuality quality) {
    ExportSettings settings;
    settings.container   = codec == ExportVideoCodec::ProRes ? ExportContainer::Mov : ExportContainer::Mp4;
    settings.videoCodec  = codec;
    settings.quality     = quality;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
    settings.frameRate   = {60, 1};
    return settings;
}

VideoEncoderPlan
encodePlanFor(ExportContainer container, ExportVideoCodec codec, ExportQuality quality, char const* encoder) {
    ExportSettings settings;
    settings.container  = container;
    settings.videoCodec = codec;
    settings.quality    = quality;
    return buildVideoEncoderPlan(settings, encoder);
}

TEST(EncoderCatalogTest, BuildsDefaultLibx264ArgsMatchingLegacyWriter) {
    ExportSettings const settings;
    EXPECT_EQ(settings.container, ExportContainer::Mp4);
    EXPECT_EQ(settings.videoCodec, ExportVideoCodec::H264);
    EXPECT_EQ(settings.encoder, ExportEncoderBackend::Software);
    EXPECT_EQ(settings.quality, ExportQuality::High);
    EXPECT_FALSE(settings.transparentBackground);

    auto const caps    = makeAllEncoders();
    auto const encoder = resolveEncoder(settings.videoCodec, settings.encoder, caps);
    EXPECT_EQ(encoder, "libx264");
    auto const plan = buildVideoEncoderPlan(settings, encoder);
    EXPECT_EQ(plan.encoderName, "libx264");
    EXPECT_EQ(plan.muxerName, "mp4");
    EXPECT_EQ(plan.pixelFormatName, "yuv420p");
    EXPECT_TRUE(plan.padToEven);
    EXPECT_TRUE(hasOption(plan.codecOptions, "preset", "medium"));
    EXPECT_TRUE(hasOption(plan.codecOptions, "crf", "18"));
    EXPECT_TRUE(hasOption(plan.muxerOptions, "movflags", "+faststart"));
    EXPECT_TRUE(validate(settings, caps).empty());

    ExportSettings fast;
    fast.encodeSpeed = VideoEncodeSpeed::Fastest;
    EXPECT_TRUE(hasOption(buildVideoEncoderPlan(fast, "libx264").codecOptions, "preset", "ultrafast"));

    EXPECT_EQ(exportFormatForContainer(ExportContainer::Mp4), ExportFormat::Mp4Video);
    EXPECT_EQ(exportFormatForContainer(ExportContainer::WebM), ExportFormat::Mp4Video);
    EXPECT_EQ(exportFormatForContainer(ExportContainer::PngSequence), ExportFormat::PngSequence);
    EXPECT_EQ(containerForExportFormat(ExportFormat::Mp4Video), ExportContainer::Mp4);
    EXPECT_EQ(containerForExportFormat(ExportFormat::PngSequence), ExportContainer::PngSequence);
}

TEST(EncoderCatalogTest, MapsContainersToSupportedVideoCodecs) {
    using C = ExportVideoCodec;
    EXPECT_TRUE(containerSupportsCodec(ExportContainer::Mp4, C::H264));
    EXPECT_TRUE(containerSupportsCodec(ExportContainer::Mp4, C::H265));
    EXPECT_TRUE(containerSupportsCodec(ExportContainer::Mp4, C::Av1));
    EXPECT_FALSE(containerSupportsCodec(ExportContainer::Mp4, C::Vp9));
    EXPECT_FALSE(containerSupportsCodec(ExportContainer::Mp4, C::ProRes));
    EXPECT_EQ(codecsForContainer(ExportContainer::Mkv).size(), 5u);
    EXPECT_FALSE(containerSupportsCodec(ExportContainer::Mkv, C::Gif));
    EXPECT_TRUE(containerSupportsCodec(ExportContainer::Mov, C::ProRes));
    EXPECT_FALSE(containerSupportsCodec(ExportContainer::Mov, C::Av1));
    EXPECT_TRUE(containerSupportsCodec(ExportContainer::WebM, C::Vp9));
    EXPECT_TRUE(containerSupportsCodec(ExportContainer::WebM, C::Av1));
    EXPECT_FALSE(containerSupportsCodec(ExportContainer::WebM, C::H264));
    EXPECT_EQ(codecsForContainer(ExportContainer::Gif), (std::vector<C>{C::Gif}));
    EXPECT_EQ(codecsForContainer(ExportContainer::PngSequence), (std::vector<C>{C::Png}));

    for (auto container :
         {ExportContainer::Mp4,
          ExportContainer::Mkv,
          ExportContainer::Mov,
          ExportContainer::WebM,
          ExportContainer::Gif,
          ExportContainer::PngSequence}) {
        EXPECT_TRUE(containerSupportsCodec(container, defaultCodecForContainer(container)));
    }
    EXPECT_EQ(defaultCodecForContainer(ExportContainer::Mp4), C::H264);

    EXPECT_STREQ(containerExtension(ExportContainer::Mp4), ".mp4");
    EXPECT_STREQ(containerExtension(ExportContainer::Mkv), ".mkv");
    EXPECT_STREQ(containerExtension(ExportContainer::Mov), ".mov");
    EXPECT_STREQ(containerExtension(ExportContainer::WebM), ".webm");
    EXPECT_STREQ(containerExtension(ExportContainer::Gif), ".gif");
    EXPECT_STREQ(containerExtension(ExportContainer::PngSequence), "");

    EXPECT_TRUE(supportsAlpha(ExportContainer::Mov, C::ProRes));
    EXPECT_TRUE(supportsAlpha(ExportContainer::Mkv, C::ProRes));
    EXPECT_TRUE(supportsAlpha(ExportContainer::WebM, C::Vp9));
    EXPECT_TRUE(supportsAlpha(ExportContainer::PngSequence, C::Png));
    EXPECT_FALSE(supportsAlpha(ExportContainer::Mp4, C::H264));
    EXPECT_FALSE(supportsAlpha(ExportContainer::Mov, C::H265));
    EXPECT_FALSE(supportsAlpha(ExportContainer::WebM, C::Av1));
    EXPECT_FALSE(supportsAlpha(ExportContainer::Gif, C::Gif));
}

TEST(EncoderCatalogTest, ResolvesAutoEncoderBackendByAvailableHardware) {
    using B = ExportEncoderBackend;
    using C = ExportVideoCodec;

    auto const all = makeAllEncoders();
    EXPECT_EQ(resolveEncoder(C::H264, B::Auto, all), "h264_nvenc");
    EXPECT_EQ(resolveEncoder(C::H265, B::Auto, all), "hevc_nvenc");
    EXPECT_EQ(resolveEncoder(C::Av1, B::Auto, all), "av1_nvenc");
    EXPECT_EQ(resolveEncoder(C::Vp9, B::Auto, all), "libvpx-vp9");
    EXPECT_EQ(resolveEncoder(C::ProRes, B::Auto, all), "prores_ks");
    EXPECT_EQ(resolveEncoder(C::Gif, B::Auto, all), "gif");
    EXPECT_EQ(resolveEncoder(C::Png, B::Auto, all), "png");

    EncoderCapabilities const amfAndQsv{
        {"libx264", "h264_amf", "h264_qsv", "av1_qsv", "libsvtav1"}
    };
    EXPECT_EQ(resolveEncoder(C::H264, B::Auto, amfAndQsv), "h264_amf");
    EXPECT_EQ(resolveEncoder(C::Av1, B::Auto, amfAndQsv), "av1_qsv");
    EXPECT_TRUE(resolveEncoder(C::H265, B::Auto, amfAndQsv).empty());

    auto const software = makeSoftwareOnlyEncoders();
    EXPECT_EQ(resolveEncoder(C::H264, B::Auto, software), "libx264");
    EXPECT_EQ(resolveEncoder(C::Av1, B::Auto, software), "libsvtav1");

    EncoderCapabilities const mfOnly{
        {"h264_mf", "hevc_mf"}
    };
    EXPECT_EQ(resolveEncoder(C::H264, B::Auto, mfOnly), "h264_mf");
    EXPECT_TRUE(resolveEncoder(C::Av1, B::Auto, mfOnly).empty());

    EXPECT_TRUE(resolveEncoder(C::H264, B::Nvenc, software).empty());
    EXPECT_EQ(resolveEncoder(C::H264, B::Qsv, all), "h264_qsv");
    EXPECT_TRUE(resolveEncoder(C::Vp9, B::Nvenc, all).empty());
    EXPECT_TRUE(resolveEncoder(C::ProRes, B::Amf, all).empty());
    EXPECT_TRUE(resolveEncoder(C::Av1, B::MediaFoundation, all).empty());
    EXPECT_TRUE(resolveEncoder(C::H264, B::Auto, EncoderCapabilities{}).empty());

    std::vector<B> const h264Backends{B::Nvenc, B::Amf, B::Qsv, B::Software, B::MediaFoundation};
    std::vector<B> const av1Backends{B::Nvenc, B::Amf, B::Qsv, B::Software};
    std::vector<B> const vp9Backends{B::Software};
    std::vector<B> const amfQsvBackends{B::Amf, B::Qsv, B::Software};
    EXPECT_EQ(availableBackends(C::H264, all), h264Backends);
    EXPECT_EQ(availableBackends(C::Av1, all), av1Backends);
    EXPECT_EQ(availableBackends(C::Vp9, all), vp9Backends);
    EXPECT_EQ(availableBackends(C::H264, amfAndQsv), amfQsvBackends);
    EXPECT_TRUE(availableBackends(C::H265, amfAndQsv).empty());

    EXPECT_EQ(backendOfEncoder("libx264"), B::Software);
    EXPECT_EQ(backendOfEncoder("hevc_nvenc"), B::Nvenc);
    EXPECT_EQ(backendOfEncoder("av1_amf"), B::Amf);
    EXPECT_EQ(backendOfEncoder("h264_qsv"), B::Qsv);
    EXPECT_EQ(backendOfEncoder("hevc_mf"), B::MediaFoundation);
}

TEST(EncoderCatalogTest, ForcesSoftwareEncoderWhenTransparentBackgroundIsEnabled) {
    using B        = ExportEncoderBackend;
    using C        = ExportVideoCodec;
    auto const all = makeAllEncoders();
    EXPECT_EQ(resolveEncoder(C::H264, B::Auto, all, true), "libx264");
    EXPECT_TRUE(resolveEncoder(C::H264, B::Nvenc, all, true).empty());
    EXPECT_EQ(resolveEncoder(C::Vp9, B::Auto, all, true), "libvpx-vp9");

    EncoderCapabilities const hardwareOnly{
        {"h264_nvenc", "h264_mf"}
    };
    EXPECT_TRUE(resolveEncoder(C::H264, B::Auto, hardwareOnly, true).empty());

    ExportSettings vp9;
    vp9.container             = ExportContainer::WebM;
    vp9.videoCodec            = C::Vp9;
    vp9.encoder               = B::Auto;
    vp9.transparentBackground = true;
    vp9.audioCodec            = AudioCodec::Opus;
    EXPECT_TRUE(validate(vp9, all).empty());
    auto const vp9Plan = buildVideoEncoderPlan(vp9, "libvpx-vp9");
    EXPECT_EQ(vp9Plan.pixelFormatName, "yuva420p");
    EXPECT_FALSE(hasOptionKey(vp9Plan.muxerOptions, "movflags"));

    ExportSettings prores;
    prores.container             = ExportContainer::Mov;
    prores.videoCodec            = C::ProRes;
    prores.transparentBackground = true;
    auto const proresPlan        = buildVideoEncoderPlan(prores, "prores_ks");
    EXPECT_EQ(proresPlan.profile, 4);
    EXPECT_EQ(proresPlan.pixelFormatName, "yuva444p10le");
    EXPECT_FALSE(proresPlan.padToEven);
    EXPECT_EQ(qualityParamLabel("prores_ks", ExportQuality::High, true), "ProRes 4444");

    ExportSettings png;
    png.container             = ExportContainer::PngSequence;
    png.videoCodec            = C::Png;
    png.transparentBackground = true;
    auto const pngAlphaPlan   = buildVideoEncoderPlan(png, "png");
    EXPECT_EQ(pngAlphaPlan.encoderName, "png");
    EXPECT_EQ(pngAlphaPlan.pixelFormatName, "rgba");
    EXPECT_FALSE(pngAlphaPlan.padToEven);
    png.transparentBackground = false;
    auto const pngOpaquePlan  = buildVideoEncoderPlan(png, "png");
    EXPECT_EQ(pngOpaquePlan.encoderName, "png");
    EXPECT_EQ(pngOpaquePlan.pixelFormatName, "rgb24");
    EXPECT_FALSE(pngOpaquePlan.padToEven);
}

TEST(EncoderCatalogTest, BuildsSoftwareQualityAndLosslessArguments) {
    using C        = ExportVideoCodec;
    using Q        = ExportQuality;
    auto const mp4 = ExportContainer::Mp4;

    EXPECT_TRUE(hasOption(encodePlanFor(mp4, C::H264, Q::Low, "libx264").codecOptions, "crf", "28"));
    EXPECT_TRUE(hasOption(encodePlanFor(mp4, C::H264, Q::Medium, "libx264").codecOptions, "crf", "23"));
    auto const x264Lossless = encodePlanFor(mp4, C::H264, Q::Lossless, "libx264");
    EXPECT_TRUE(hasOption(x264Lossless.codecOptions, "qp", "0"));
    EXPECT_FALSE(hasOptionKey(x264Lossless.codecOptions, "crf"));

    EXPECT_TRUE(hasOption(encodePlanFor(mp4, C::H265, Q::High, "libx265").codecOptions, "crf", "18"));
    EXPECT_TRUE(
        hasOption(encodePlanFor(mp4, C::H265, Q::Lossless, "libx265").codecOptions, "x265-params", "lossless=1")
    );

    auto const svt = encodePlanFor(mp4, C::Av1, Q::High, "libsvtav1");
    EXPECT_TRUE(hasOption(svt.codecOptions, "crf", "24"));
    EXPECT_TRUE(hasOption(svt.codecOptions, "preset", "7"));
    ExportSettings svtFastest;
    svtFastest.videoCodec  = C::Av1;
    svtFastest.encodeSpeed = VideoEncodeSpeed::Fastest;
    EXPECT_TRUE(hasOption(buildVideoEncoderPlan(svtFastest, "libsvtav1").codecOptions, "preset", "9"));

    auto const webm = ExportContainer::WebM;
    auto const vp9  = encodePlanFor(webm, C::Vp9, Q::Low, "libvpx-vp9");
    EXPECT_TRUE(hasOption(vp9.codecOptions, "crf", "40"));
    EXPECT_EQ(vp9.bitRate, 0);
    EXPECT_TRUE(hasOption(vp9.codecOptions, "row-mt", "1"));
    EXPECT_EQ(vp9.pixelFormatName, "yuv420p");
    auto const vp9Lossless = encodePlanFor(webm, C::Vp9, Q::Lossless, "libvpx-vp9");
    EXPECT_TRUE(hasOption(vp9Lossless.codecOptions, "lossless", "1"));
    EXPECT_FALSE(hasOptionKey(vp9Lossless.codecOptions, "crf"));
}

TEST(EncoderCatalogTest, BuildsHardwareQualityAndLosslessArguments) {
    using C        = ExportVideoCodec;
    using Q        = ExportQuality;
    auto const mp4 = ExportContainer::Mp4;

    auto const nvenc = encodePlanFor(mp4, C::H264, Q::High, "h264_nvenc");
    EXPECT_TRUE(hasOption(nvenc.codecOptions, "rc", "vbr"));
    EXPECT_TRUE(hasOption(nvenc.codecOptions, "cq", "19"));
    EXPECT_EQ(nvenc.bitRate, 0);
    EXPECT_TRUE(hasOption(nvenc.codecOptions, "preset", "p6"));
    auto const nvencLossless = encodePlanFor(mp4, C::H265, Q::Lossless, "hevc_nvenc");
    EXPECT_TRUE(hasOption(nvencLossless.codecOptions, "tune", "lossless"));
    EXPECT_FALSE(hasOptionKey(nvencLossless.codecOptions, "cq"));

    auto const amf = encodePlanFor(mp4, C::H264, Q::Medium, "h264_amf");
    EXPECT_TRUE(hasOption(amf.codecOptions, "rc", "cqp"));
    EXPECT_TRUE(hasOption(amf.codecOptions, "qp_i", "23"));
    EXPECT_TRUE(hasOption(amf.codecOptions, "qp_p", "23"));

    auto const qsv = encodePlanFor(mp4, C::H264, Q::Low, "h264_qsv");
    EXPECT_TRUE(hasOption(qsv.codecOptions, "global_quality", "28"));
    EXPECT_EQ(qsv.pixelFormatName, "nv12");

    EXPECT_TRUE(hasOption(encodePlanFor(mp4, C::Av1, Q::High, "av1_nvenc").codecOptions, "cq", "24"));
    EXPECT_TRUE(hasOption(encodePlanFor(mp4, C::Av1, Q::Low, "av1_amf").codecOptions, "qp_i", "160"));
}

TEST(EncoderCatalogTest, BuildsProResAndGifQualityArguments) {
    using C        = ExportVideoCodec;
    using Q        = ExportQuality;
    auto const mov = ExportContainer::Mov;

    EXPECT_EQ(encodePlanFor(mov, C::ProRes, Q::Low, "prores_ks").profile, 1);
    EXPECT_EQ(encodePlanFor(mov, C::ProRes, Q::Medium, "prores_ks").profile, 2);
    auto const proresHq = encodePlanFor(mov, C::ProRes, Q::High, "prores_ks");
    EXPECT_EQ(proresHq.profile, 3);
    EXPECT_EQ(proresHq.pixelFormatName, "yuv422p10le");
    EXPECT_TRUE(hasOption(proresHq.muxerOptions, "movflags", "+faststart"));

    auto const gifPlan = encodePlanFor(ExportContainer::Gif, C::Gif, Q::High, "gif");
    EXPECT_EQ(gifPlan.encoderName, "gif");
    EXPECT_EQ(gifPlan.muxerName, "gif");
    EXPECT_EQ(gifPlan.pixelFormatName, "pal8");
    EXPECT_FALSE(gifPlan.padToEven);
    EXPECT_TRUE(gifPlan.codecOptions.empty());
    EXPECT_TRUE(gifPlan.muxerOptions.empty());
}

TEST(EncoderCatalogTest, ListsSupportedQualitiesAndFormatsQualityParamLabels) {
    using C = ExportVideoCodec;
    using Q = ExportQuality;

    EXPECT_TRUE(listed(supportedQualities(C::H264, "libx264"), Q::Lossless));
    EXPECT_TRUE(listed(supportedQualities(C::H264, "h264_nvenc"), Q::Lossless));
    EXPECT_FALSE(listed(supportedQualities(C::Av1, "av1_nvenc"), Q::Lossless));
    EXPECT_FALSE(listed(supportedQualities(C::Av1, "libsvtav1"), Q::Lossless));
    EXPECT_FALSE(listed(supportedQualities(C::ProRes, "prores_ks"), Q::Lossless));
    EXPECT_FALSE(listed(supportedQualities(C::H264, "h264_mf"), Q::Lossless));
    EXPECT_FALSE(listed(supportedQualities(C::H264, "h264_amf"), Q::Lossless));
    EXPECT_EQ(supportedQualities(C::H264, "h264_qsv").size(), 3u);
    EXPECT_TRUE(supportedQualities(C::Gif, "gif").empty());
    EXPECT_TRUE(supportedQualities(C::Png, "png").empty());

    EXPECT_EQ(qualityParamLabel("libx264", Q::High), "CRF 18");
    EXPECT_EQ(qualityParamLabel("libx264", Q::Lossless), "QP 0");
    EXPECT_EQ(qualityParamLabel("h264_nvenc", Q::High), "CQ 19");
    EXPECT_EQ(qualityParamLabel("av1_nvenc", Q::Medium), "CQ 32");
    EXPECT_EQ(qualityParamLabel("hevc_amf", Q::High), "QP 18");
    EXPECT_EQ(qualityParamLabel("av1_amf", Q::High), "QP 96");
    EXPECT_EQ(qualityParamLabel("h264_qsv", Q::Medium), "ICQ 23");
    EXPECT_EQ(qualityParamLabel("libsvtav1", Q::Low), "CRF 40");
    EXPECT_EQ(qualityParamLabel("libvpx-vp9", Q::Lossless), "Lossless");
    EXPECT_EQ(qualityParamLabel("prores_ks", Q::High), "ProRes 422 HQ");
    EXPECT_EQ(qualityParamLabel("prores_ks", Q::Low), "ProRes 422 LT");
}

TEST(EncoderCatalogTest, ReturnsValidationErrorForUnsupportedCodecCombinations) {
    using I        = ExportEncoderIssue;
    auto const all = makeAllEncoders();

    ExportSettings incompatible;
    incompatible.container  = ExportContainer::Mp4;
    incompatible.videoCodec = ExportVideoCodec::Vp9;
    EXPECT_EQ(validate(incompatible, all), (std::vector<I>{I::IncompatibleCodec}));

    ExportSettings alphaMp4;
    alphaMp4.transparentBackground = true;
    EXPECT_EQ(validate(alphaMp4, all), (std::vector<I>{I::AlphaUnsupported}));

    ExportSettings missingEncoder;
    missingEncoder.videoCodec = ExportVideoCodec::H265;
    missingEncoder.encoder    = ExportEncoderBackend::Nvenc;
    EXPECT_EQ(validate(missingEncoder, makeSoftwareOnlyEncoders()), (std::vector<I>{I::EncoderUnavailable}));

    ExportSettings lossyOnly;
    lossyOnly.videoCodec = ExportVideoCodec::Av1;
    lossyOnly.quality    = ExportQuality::Lossless;
    EXPECT_EQ(validate(lossyOnly, makeSoftwareOnlyEncoders()), (std::vector<I>{I::QualityUnsupported}));

    ExportSettings proresAlphaInMp4;
    proresAlphaInMp4.videoCodec            = ExportVideoCodec::ProRes;
    proresAlphaInMp4.transparentBackground = true;
    EXPECT_EQ(validate(proresAlphaInMp4, all), (std::vector<I>{I::IncompatibleCodec, I::AlphaUnsupported}));

    // A PNG sequence never needs libavcodec / FFmpeg libraries, so an empty encoder list is fine.
    ExportSettings png;
    png.container             = ExportContainer::PngSequence;
    png.videoCodec            = ExportVideoCodec::Png;
    png.transparentBackground = true;
    EXPECT_TRUE(validate(png, EncoderCapabilities{}).empty());

    ExportSettings gif;
    gif.container  = ExportContainer::Gif;
    gif.videoCodec = ExportVideoCodec::Gif;
    gif.quality    = ExportQuality::Lossless;
    EXPECT_TRUE(validate(gif, all).empty());
    EXPECT_EQ(validate(gif, EncoderCapabilities{}), (std::vector<I>{I::EncoderUnavailable}));
}

TEST(EncoderCatalogTest, NormalizesLegacyDialogSettingsIntoPipelineConfig) {
    ExportSettings mp4;
    mp4.format = ExportFormat::PngSequence;
    applyLegacyExportFormat(mp4, ExportFormat::Mp4Video);
    EXPECT_EQ(mp4.container, ExportContainer::Mp4);
    EXPECT_EQ(mp4.videoCodec, ExportVideoCodec::H264);
    EXPECT_EQ(mp4.format, ExportFormat::Mp4Video);

    ExportSettings png;
    applyLegacyExportFormat(png, ExportFormat::PngSequence);
    EXPECT_EQ(png.container, ExportContainer::PngSequence);
    EXPECT_EQ(png.videoCodec, ExportVideoCodec::Png);
    EXPECT_EQ(png.format, ExportFormat::PngSequence);
    EXPECT_TRUE(validate(png, EncoderCapabilities{}).empty());
    EXPECT_TRUE(validate(png).empty());

    // The dialog still passes its exact CRF; at the default 18 the plan is unchanged.
    mp4.videoCrf       = 18;
    auto const mp4Plan = buildVideoEncoderPlan(mp4, "libx264");
    EXPECT_EQ(mp4Plan.encoderName, "libx264");
    EXPECT_TRUE(hasOption(mp4Plan.codecOptions, "preset", "medium"));
    EXPECT_TRUE(hasOption(mp4Plan.codecOptions, "crf", "18"));
    EXPECT_TRUE(mp4Plan.padToEven);
    EXPECT_EQ(mp4Plan.pixelFormatName, "yuv420p");
    EXPECT_TRUE(hasOption(mp4Plan.muxerOptions, "movflags", "+faststart"));
    mp4.videoCrf = 21;
    EXPECT_TRUE(hasOption(buildVideoEncoderPlan(mp4, "libx264").codecOptions, "crf", "21"));
    EXPECT_TRUE(hasOption(buildVideoEncoderPlan(mp4, "libx265").codecOptions, "crf", "18"));
    mp4.quality = ExportQuality::Lossless;
    EXPECT_TRUE(hasOption(buildVideoEncoderPlan(mp4, "libx264").codecOptions, "qp", "0"));
    EXPECT_FALSE(hasOptionKey(buildVideoEncoderPlan(mp4, "libx264").codecOptions, "crf"));
}

TEST(EncoderCatalogTest, MapsAudioCodecsAndBitratesPerContainer) {
    using A = AudioCodec;
    EXPECT_EQ(audioCodecsForContainer(ExportContainer::Mp4), (std::vector<A>{A::Aac, A::Opus, A::Flac}));
    EXPECT_EQ(audioCodecsForContainer(ExportContainer::Mkv), (std::vector<A>{A::Aac, A::Opus, A::Flac}));
    EXPECT_EQ(audioCodecsForContainer(ExportContainer::Mov), (std::vector<A>{A::Aac}));
    EXPECT_EQ(audioCodecsForContainer(ExportContainer::WebM), (std::vector<A>{A::Opus}));
    EXPECT_TRUE(audioCodecsForContainer(ExportContainer::Gif).empty());
    EXPECT_TRUE(audioCodecsForContainer(ExportContainer::PngSequence).empty());

    EXPECT_TRUE(supportsAudio(ExportContainer::Mp4, A::Opus));
    EXPECT_FALSE(supportsAudio(ExportContainer::Mov, A::Flac));
    EXPECT_FALSE(supportsAudio(ExportContainer::Mov, A::Opus));
    EXPECT_FALSE(supportsAudio(ExportContainer::WebM, A::Aac));
    EXPECT_FALSE(supportsAudio(ExportContainer::Gif, A::Aac));
    EXPECT_TRUE(containerMuxesAudio(ExportContainer::Mkv));
    EXPECT_FALSE(containerMuxesAudio(ExportContainer::Gif));
    EXPECT_FALSE(containerMuxesAudio(ExportContainer::PngSequence));
}

TEST(EncoderCatalogTest, BuildsFfmpegAudioMuxArguments) {
    ExportSettings const defaults;
    auto const aacPlan = buildAudioEncoderPlan(defaults.container, defaults.audioCodec, defaults.audioBitrateKbps);
    EXPECT_EQ(aacPlan.encoderName, "aac");
    EXPECT_EQ(aacPlan.muxerName, "mp4");
    EXPECT_FALSE(aacPlan.experimental);
    EXPECT_EQ(aacPlan.bitRate, 192'000);
    EXPECT_TRUE(hasOption(aacPlan.muxerOptions, "movflags", "+faststart"));

    auto const opusPlan = buildAudioEncoderPlan(ExportContainer::Mkv, AudioCodec::Opus, 96);
    EXPECT_EQ(opusPlan.encoderName, "opus");
    EXPECT_EQ(opusPlan.muxerName, "matroska");
    EXPECT_TRUE(opusPlan.experimental);
    EXPECT_EQ(opusPlan.bitRate, 96'000);
    EXPECT_TRUE(opusPlan.muxerOptions.empty());

    auto const flacPlan = buildAudioEncoderPlan(ExportContainer::Mkv, AudioCodec::Flac, 192);
    EXPECT_EQ(flacPlan.encoderName, "flac");
    EXPECT_EQ(flacPlan.muxerName, "matroska");
    EXPECT_TRUE(flacPlan.experimental);
    EXPECT_FALSE(flacPlan.bitRate.has_value());
    EXPECT_TRUE(flacPlan.muxerOptions.empty());

    EXPECT_EQ(buildAudioEncoderPlan(ExportContainer::Mov, AudioCodec::Aac, 999).bitRate, 320'000);
    EXPECT_EQ(buildAudioEncoderPlan(ExportContainer::Mov, AudioCodec::Aac, 1).bitRate, 64'000);
    EXPECT_FALSE(
        hasOptionKey(buildAudioEncoderPlan(ExportContainer::WebM, AudioCodec::Opus, 128).muxerOptions, "movflags")
    );
}

TEST(EncoderCatalogTest, RejectsIncompatibleAudioCodecForContainer) {
    using I        = ExportEncoderIssue;
    auto const all = makeAllEncoders();

    ExportSettings webmAac;
    webmAac.container  = ExportContainer::WebM;
    webmAac.videoCodec = ExportVideoCodec::Vp9;
    EXPECT_EQ(validate(webmAac, all), (std::vector<I>{I::AudioIncompatible}));
    EXPECT_EQ(validate(webmAac), (std::vector<I>{I::AudioIncompatible}));
    webmAac.audio = webmAac.externalAudio = false;
    EXPECT_TRUE(validate(webmAac, all).empty());
    EXPECT_TRUE(validate(webmAac, all, true).empty());

    ExportSettings movFlac;
    movFlac.container  = ExportContainer::Mov;
    movFlac.audioCodec = AudioCodec::Flac;
    EXPECT_EQ(validate(movFlac, all), (std::vector<I>{I::AudioIncompatible}));
    // With game audio off, only playable external tracks would put audio in the file.
    movFlac.audio = false;
    EXPECT_TRUE(movFlac.externalAudio);
    EXPECT_TRUE(validate(movFlac, all).empty());
    EXPECT_TRUE(validate(movFlac).empty());
    EXPECT_EQ(validate(movFlac, all, true), (std::vector<I>{I::AudioIncompatible}));
    EXPECT_EQ(validate(movFlac, true), (std::vector<I>{I::AudioIncompatible}));
    movFlac.externalAudio = false;
    EXPECT_TRUE(validate(movFlac, all, true).empty());

    // Audio next to a GIF stays a sidecar WAV, so any codec setting is fine.
    ExportSettings gif;
    gif.container  = ExportContainer::Gif;
    gif.videoCodec = ExportVideoCodec::Gif;
    gif.audioCodec = AudioCodec::Flac;
    EXPECT_TRUE(validate(gif, all).empty());
}

TEST(EncoderCatalogTest, ValidatesSettingsBeforeEncoderDetectionCompletes) {
    using I = ExportEncoderIssue;
    EXPECT_TRUE(validate(ExportSettings{}).empty());

    ExportSettings hardware;
    hardware.videoCodec = ExportVideoCodec::H265;
    hardware.encoder    = ExportEncoderBackend::Nvenc;
    EXPECT_TRUE(validate(hardware).empty());

    ExportSettings lossyHardware;
    lossyHardware.videoCodec = ExportVideoCodec::Av1;
    lossyHardware.encoder    = ExportEncoderBackend::Nvenc;
    lossyHardware.quality    = ExportQuality::Lossless;
    EXPECT_EQ(validate(lossyHardware), (std::vector<I>{I::QualityUnsupported}));
    lossyHardware.encoder = ExportEncoderBackend::Auto;
    EXPECT_EQ(validate(lossyHardware), (std::vector<I>{I::QualityUnsupported}));

    ExportSettings av1Mf;
    av1Mf.videoCodec = ExportVideoCodec::Av1;
    av1Mf.encoder    = ExportEncoderBackend::MediaFoundation;
    EXPECT_EQ(validate(av1Mf), (std::vector<I>{I::EncoderUnavailable}));

    ExportSettings vp9Nvenc;
    vp9Nvenc.container  = ExportContainer::WebM;
    vp9Nvenc.videoCodec = ExportVideoCodec::Vp9;
    vp9Nvenc.audioCodec = AudioCodec::Opus;
    vp9Nvenc.encoder    = ExportEncoderBackend::Nvenc;
    EXPECT_EQ(validate(vp9Nvenc), (std::vector<I>{I::EncoderUnavailable}));

    ExportSettings alphaNvenc;
    alphaNvenc.container             = ExportContainer::Mov;
    alphaNvenc.videoCodec            = ExportVideoCodec::ProRes;
    alphaNvenc.encoder               = ExportEncoderBackend::Nvenc;
    alphaNvenc.transparentBackground = true;
    EXPECT_EQ(validate(alphaNvenc), (std::vector<I>{I::EncoderUnavailable}));

    ExportSettings proresLossless;
    proresLossless.container  = ExportContainer::Mov;
    proresLossless.videoCodec = ExportVideoCodec::ProRes;
    proresLossless.encoder    = ExportEncoderBackend::Auto;
    proresLossless.quality    = ExportQuality::Lossless;
    EXPECT_EQ(validate(proresLossless), (std::vector<I>{I::QualityUnsupported}));

    ExportSettings incompatible;
    incompatible.videoCodec            = ExportVideoCodec::Vp9;
    incompatible.transparentBackground = true;
    EXPECT_EQ(validate(incompatible), (std::vector<I>{I::IncompatibleCodec, I::AlphaUnsupported}));
}

TEST(EncoderCatalogTest, MapsEncoderIssuesToUniqueLanguageKeys) {
    std::vector<std::string> keys;
    for (auto const issue :
         {ExportEncoderIssue::IncompatibleCodec,
          ExportEncoderIssue::AlphaUnsupported,
          ExportEncoderIssue::EncoderUnavailable,
          ExportEncoderIssue::QualityUnsupported,
          ExportEncoderIssue::AudioIncompatible}) {
        std::string const key = encoderIssueLangKey(issue);
        EXPECT_TRUE(key.starts_with("playback.refactorEditor.export."));
        EXPECT_NE(key, "playback.refactorEditor.export.invalidSettings");
        EXPECT_FALSE(listed(keys, key));
        EXPECT_GT(std::string(encoderIssueMessage(issue)).size(), 0u);
        keys.push_back(key);
    }
    EXPECT_TRUE(
        std::string(encoderIssueLangKey(ExportEncoderIssue::AudioIncompatible)).ends_with(".invalidAudioCodec")
    );
}

TEST(EncoderCatalogTest, OffersEverySoftwareEncoderWhenNoProbeResultExists) {
    setEncoderDetectionProbes(nullptr, nullptr);

    auto const detected = detectedEncoderCapabilities();
    ASSERT_TRUE(detected.has_value());
    auto const fallback = encoderCapabilitiesOrSoftware();

    for (auto const codec :
         {ExportVideoCodec::H264,
          ExportVideoCodec::H265,
          ExportVideoCodec::Av1,
          ExportVideoCodec::Vp9,
          ExportVideoCodec::ProRes,
          ExportVideoCodec::Gif,
          ExportVideoCodec::Png}) {
        char const* const name = encoderNameFor(codec, ExportEncoderBackend::Software);
        ASSERT_NE(name, nullptr);
        bool const expected = (codec == ExportVideoCodec::Png) || playback::media::hasAvEncoder(name);
        EXPECT_EQ(detected->has(name), expected) << name;
        EXPECT_EQ(fallback.has(name), expected) << name;
    }
    for (char const* const name : {"libx264", "libvpx-vp9", "prores_ks", "gif", "png"}) {
        EXPECT_TRUE(detected->has(name)) << name;
        EXPECT_TRUE(fallback.has(name)) << name;
    }
    EXPECT_FALSE(fallback.has("h264_nvenc"));
}

TEST(EncoderCatalogTest, FormatsHumanReadableEncoderLogNames) {
    ExportSettings const defaults;
    EXPECT_STREQ(containerName(defaults.container), "mp4");
    EXPECT_STREQ(videoCodecName(defaults.videoCodec), "h264");
    EXPECT_STREQ(backendName(defaults.encoder), "software");
    EXPECT_STREQ(qualityName(defaults.quality), "high");
    EXPECT_STREQ(containerName(ExportContainer::PngSequence), "png-sequence");
    EXPECT_STREQ(videoCodecName(ExportVideoCodec::ProRes), "prores");
    EXPECT_STREQ(backendName(ExportEncoderBackend::MediaFoundation), "mediafoundation");
    EXPECT_STREQ(qualityName(ExportQuality::Lossless), "lossless");
    EXPECT_STREQ(containerName(static_cast<ExportContainer>(99)), "unknown");
}

TEST(ExportPresetsTest, AppliesAndMatchesBuiltInExportPresets) {
    auto const& presets = builtInExportPresets();
    ASSERT_EQ(presets.size(), 4u);
    for (auto const& preset : presets) {
        EXPECT_TRUE(preset.builtIn);
        ExportSettings settings;
        settings.outputName = "keep";
        settings.startTick  = 5;
        settings.videoCrf   = 20;
        applyPreset(settings, preset);
        EXPECT_TRUE(presetMatches(settings, preset));
        EXPECT_EQ(settings.outputName, "keep");
        EXPECT_EQ(settings.startTick, 5);
        EXPECT_FALSE(settings.videoCrf.has_value());
        EXPECT_EQ(settings.format, exportFormatForContainer(preset.container));
        EXPECT_TRUE(normalizeSettings(settings).empty());
    }
    EXPECT_EQ(presets[1].resolutionX, 3840u);
    EXPECT_EQ(presets[1].videoCodec, ExportVideoCodec::H265);
    EXPECT_TRUE(presets[2].transparentBackground);
    EXPECT_EQ(presets[2].encoder, ExportEncoderBackend::Software);
    EXPECT_EQ(presets[3].container, ExportContainer::Gif);
    EXPECT_FALSE(presets[3].audio);
    EXPECT_EQ(presets[3].frameRate.numerator, 30);

    ExportSettings settings;
    applyPreset(settings, presets[0]);
    settings.quality = ExportQuality::Low;
    EXPECT_FALSE(presetMatches(settings, presets[0]));
    settings.quality   = ExportQuality::High;
    settings.frameRate = {120, 2};
    EXPECT_TRUE(presetMatches(settings, presets[0]));
    settings.outputDirectory = "elsewhere";
    settings.selectedClipIds = {"a"};
    EXPECT_TRUE(presetMatches(settings, presets[0]));

    auto const captured = capturePreset(settings, "Mine");
    EXPECT_EQ(captured.name, "Mine");
    EXPECT_FALSE(captured.builtIn);
    EXPECT_TRUE(presetMatches(settings, captured));
}

TEST(ExportPresetsTest, AdaptsPresetBackendAndAlphaToMachineCapabilities) {
    auto           caps     = makeSoftwareOnlyEncoders();
    ExportSettings settings = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    settings.encoder        = ExportEncoderBackend::Nvenc;
    auto const result       = adaptToMachine(settings, caps);
    EXPECT_EQ(result.backend, BackendAdaptation::SwitchedToAuto);
    EXPECT_EQ(result.previousBackend, ExportEncoderBackend::Nvenc);
    EXPECT_EQ(settings.encoder, ExportEncoderBackend::Auto);
    EXPECT_STREQ(backendAdaptationLangKey(result.backend), "adaptBackendAuto");

    caps.encoders.insert("hevc_nvenc");
    settings.encoder = ExportEncoderBackend::Nvenc;
    EXPECT_FALSE(adaptToMachine(settings, caps).changed());
    EXPECT_EQ(settings.encoder, ExportEncoderBackend::Nvenc);

    EncoderCapabilities none;
    settings.encoder = ExportEncoderBackend::Amf;
    EXPECT_EQ(adaptToMachine(settings, none).backend, BackendAdaptation::SwitchedToSoftware);
    EXPECT_EQ(settings.encoder, ExportEncoderBackend::Software);

    settings.encoder = ExportEncoderBackend::Auto;
    EXPECT_EQ(adaptToMachine(settings, none).backend, BackendAdaptation::SwitchedToSoftware);

    ExportSettings alpha        = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    alpha.transparentBackground = true;
    auto const dropped          = adaptToMachine(alpha, makeSoftwareOnlyEncoders());
    EXPECT_TRUE(dropped.alphaDropped);
    EXPECT_FALSE(alpha.transparentBackground);
    EXPECT_TRUE(dropped.changed());

    ExportSettings keying;
    applyPreset(keying, builtInExportPresets()[2]);
    EXPECT_FALSE(adaptToMachine(keying, makeSoftwareOnlyEncoders()).changed());
    EXPECT_TRUE(keying.transparentBackground);
}

TEST(ExportPresetsTest, ManagesInMemoryPresetCrudAndExportStats) {
    ExportPresetStore store("unused-export-presets.json");
    EXPECT_TRUE(store.presets().empty());

    ExportSettings settings = makeHdSettings(ExportVideoCodec::H265, ExportQuality::Medium);
    settings.encoder        = ExportEncoderBackend::Nvenc;
    settings.audioCodec     = AudioCodec::Opus;
    settings.audioStereo    = false;
    settings.ssaa           = 2;
    settings.frameRate      = {30000, 1001};

    auto const& first = store.add(capturePreset(settings, "Clip"));
    EXPECT_EQ(first.name, "Clip");
    EXPECT_EQ(first.id, "user.1");
    EXPECT_FALSE(first.builtIn);
    EXPECT_EQ(store.add(capturePreset(settings, "Clip")).name, "Clip (2)");
    EXPECT_EQ(store.add(capturePreset(settings, "Clip")).name, "Clip (3)");

    EXPECT_TRUE(store.rename("user.3", "Clip"));
    ASSERT_NE(store.find("user.3"), nullptr);
    EXPECT_EQ(store.find("user.3")->name, "Clip (3)");
    EXPECT_TRUE(store.rename("user.3", "Other"));
    EXPECT_EQ(store.find("user.3")->name, "Other");
    EXPECT_FALSE(store.rename("missing", "X"));
    EXPECT_FALSE(store.rename("user.3", ""));

    auto const* copy = store.duplicate("user.1");
    ASSERT_NE(copy, nullptr);
    EXPECT_EQ(copy->name, "Clip (3)");
    EXPECT_EQ(copy->id, "user.4");

    auto const* gif = store.duplicate("builtin.gif", "GIF");
    ASSERT_NE(gif, nullptr);
    EXPECT_FALSE(gif->builtIn);
    EXPECT_EQ(gif->container, ExportContainer::Gif);
    EXPECT_EQ(gif->name, "GIF");

    EXPECT_TRUE(store.remove("user.2"));
    EXPECT_FALSE(store.remove("user.2"));
    EXPECT_EQ(store.presets().size(), 4u);

    store.recordThroughput(1000.0);
    store.recordThroughput(3000.0);
    store.recordSize("h264", 500, 1000);
    store.recordSize("h264", 1000, 1000);
    store.recordSize("vp9", 1000, 0);

    ASSERT_TRUE(store.stats().pixelsPerSecond.has_value());
    EXPECT_EQ(*store.stats().pixelsPerSecond, 2000.0);
    EXPECT_EQ(store.stats().samples, 2u);
    EXPECT_EQ(store.stats().sizeCorrection.size(), 1u);
    EXPECT_EQ(sizeCorrection(store.stats(), "h264"), 0.75);

    auto const* clip = store.find("user.1");
    ASSERT_NE(clip, nullptr);
    EXPECT_EQ(clip->videoCodec, ExportVideoCodec::H265);
    EXPECT_EQ(clip->encoder, ExportEncoderBackend::Nvenc);
    EXPECT_EQ(clip->quality, ExportQuality::Medium);
    EXPECT_EQ(clip->audioCodec, AudioCodec::Opus);
    EXPECT_FALSE(clip->audioStereo);
    EXPECT_EQ(clip->ssaa, 2u);
    EXPECT_EQ(clip->frameRate.numerator, 30000);
    EXPECT_EQ(clip->frameRate.denominator, 1001);
}

TEST(ExportNormalizeTest, NormalizesContainerCodecBackendQualityAndAlphaSettings) {
    ExportSettings settings = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    settings.audioCodec     = AudioCodec::Flac;
    settings.container      = ExportContainer::Mov;
    auto changes            = normalizeSettings(settings);
    EXPECT_TRUE(settings.videoCodec == ExportVideoCodec::H265 || settings.videoCodec == ExportVideoCodec::ProRes);
    EXPECT_EQ(settings.audioCodec, AudioCodec::Aac);
    EXPECT_TRUE(listed(changes, NormalizeChange::AudioCodec));

    settings.container = ExportContainer::WebM;
    changes            = normalizeSettings(settings);
    EXPECT_TRUE(
        settings.videoCodec == defaultCodecForContainer(ExportContainer::WebM)
        || containerSupportsCodec(ExportContainer::WebM, settings.videoCodec)
    );
    EXPECT_EQ(settings.audioCodec, AudioCodec::Opus);
    EXPECT_TRUE(listed(changes, NormalizeChange::VideoCodec));
    EXPECT_TRUE(listed(changes, NormalizeChange::AudioCodec));

    ExportSettings prores = makeHdSettings(ExportVideoCodec::ProRes, ExportQuality::Lossless);
    prores.encoder        = ExportEncoderBackend::Nvenc;
    changes               = normalizeSettings(prores);
    EXPECT_EQ(prores.encoder, ExportEncoderBackend::Auto);
    EXPECT_TRUE(listed(changes, NormalizeChange::Backend));
    EXPECT_EQ(prores.quality, ExportQuality::High);
    EXPECT_TRUE(listed(changes, NormalizeChange::Quality));

    ExportSettings alpha        = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    alpha.transparentBackground = true;
    changes                     = normalizeSettings(alpha);
    EXPECT_FALSE(alpha.transparentBackground);
    EXPECT_TRUE(listed(changes, NormalizeChange::TransparentBackground));

    ExportSettings png = makeHdSettings(ExportVideoCodec::H264, ExportQuality::Lossless);
    png.container      = ExportContainer::PngSequence;
    changes            = normalizeSettings(png);
    EXPECT_EQ(png.videoCodec, ExportVideoCodec::Png);
    EXPECT_EQ(png.format, ExportFormat::PngSequence);
    EXPECT_FALSE(listed(changes, NormalizeChange::Quality));

    ExportSettings x264 = makeHdSettings(ExportVideoCodec::H264, ExportQuality::Lossless);
    EXPECT_TRUE(normalizeSettings(x264).empty());
    auto caps = makeSoftwareOnlyEncoders();
    caps.encoders.insert("h264_amf");
    x264.encoder = ExportEncoderBackend::Amf;
    changes      = normalizeSettings(x264, &caps);
    EXPECT_EQ(x264.quality, ExportQuality::High);
    EXPECT_TRUE(listed(changes, NormalizeChange::Quality));
    EXPECT_STREQ(normalizeChangeLangKey(NormalizeChange::Quality), "normalizeQuality");
}

TEST(ExportEstimateTest, EstimatesOutputByteRangesForH265AndMeasuredH264) {
    auto const h265 = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    auto const sw   = estimateOutputBytes(h265, 180, "libx265");
    EXPECT_GE(static_cast<double>(sw.low), 0.15 * kMegabyte);
    EXPECT_LE(static_cast<double>(sw.high), 2 * kMegabyte);
    EXPECT_LT(sw.low, sw.high);
    auto const nv = estimateOutputBytes(h265, 180, "hevc_nvenc");
    EXPECT_GT(nv.low, sw.low);
    EXPECT_GT(nv.high, sw.high);
    EXPECT_LE(static_cast<double>(nv.high), 3 * kMegabyte);

    // A measured export: 240 frames of 1080p 60 through h264_nvenc at High came to 864,477 bytes with AAC 192.
    auto const     measured = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    auto const     range    = estimateOutputBytes(measured, 240, "h264_nvenc");
    uint64_t const midpoint = estimateVideoMidpointBytes(measured, 240, "h264_nvenc") + 192'000 / 8 * 4;
    EXPECT_GE(static_cast<double>(midpoint), 1 * kMegabyte);
    EXPECT_LE(static_cast<double>(midpoint), 2 * kMegabyte);
    EXPECT_LE(range.low, 864'477u);
    EXPECT_GE(range.high, 864'477u);
    EXPECT_GE(range.high, midpoint * 2);
    EXPECT_LE(range.low, midpoint / 2);
}

TEST(ExportEstimateTest, AppliesAndClampsLearnedSizeCorrectionFactors) {
    auto const h265     = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    auto const sw       = estimateOutputBytes(h265, 180, "libx265");
    auto const measured = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    auto const range    = estimateOutputBytes(measured, 240, "h264_nvenc");

    // The learned correction scales the video part only and stays within 0.25..4.
    ExportStats stats;
    EXPECT_EQ(sizeCorrection(stats, "h264"), 1.0);
    auto const plain = estimateOutputBytes(measured, 240, "h264_nvenc", &stats);
    EXPECT_EQ(plain.low, range.low);
    EXPECT_EQ(plain.high, range.high);
    stats.sizeCorrection["h264"] = 0.5;
    auto const halved            = estimateOutputBytes(measured, 240, "h264_nvenc", &stats);
    EXPECT_LT(halved.high, range.high);
    EXPECT_GT(halved.high, range.high / 2);
    EXPECT_EQ(estimateOutputBytes(h265, 180, "libx265", &stats).high, sw.high);
    stats.sizeCorrection["h264"] = 100.0;
    EXPECT_EQ(sizeCorrection(stats, "h264"), 4.0);
    EXPECT_EQ(blendSizeCorrection(std::nullopt, 10.0), 4.0);
    EXPECT_EQ(blendSizeCorrection(std::nullopt, 0.01), 0.25);
    EXPECT_EQ(blendSizeCorrection(2.0, 1.0), 1.5);
    EXPECT_EQ(blendSizeCorrection(0.25, 0.0), 0.25);
}

TEST(ExportEstimateTest, ScalesEstimatedBytesByQualityResolutionFramesAndCodec) {
    uint64_t previous = 0;
    for (auto quality : {ExportQuality::Low, ExportQuality::Medium, ExportQuality::High, ExportQuality::Lossless}) {
        auto const settings     = makeHdSettings(ExportVideoCodec::H264, quality);
        auto const qualityRange = estimateOutputBytes(settings, 600, "libx264");
        EXPECT_GT(qualityRange.high, previous);
        previous = qualityRange.high;
    }

    auto small        = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    small.resolutionX = 1280;
    small.resolutionY = 720;
    auto large        = small;
    large.resolutionX = 3840;
    large.resolutionY = 2160;
    auto const mid    = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    auto const h265   = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    EXPECT_LT(estimateOutputBytes(small, 600, "").high, estimateOutputBytes(mid, 600, "").high);
    EXPECT_LT(estimateOutputBytes(mid, 600, "").high, estimateOutputBytes(large, 600, "").high);
    EXPECT_LT(estimateOutputBytes(mid, 600, "").high, estimateOutputBytes(mid, 1200, "").high);
    EXPECT_LT(estimateOutputBytes(h265, 600, "").high, estimateOutputBytes(mid, 600, "").high);
}

TEST(ExportEstimateTest, EstimatesProResHqAndAlphaOutputByteRanges) {
    auto prores   = makeHdSettings(ExportVideoCodec::ProRes, ExportQuality::High);
    prores.audio  = false;
    auto const hq = estimateOutputBytes(prores, 60, "prores_ks");
    // 424 Mb/s for one second.
    EXPECT_LE(hq.low, 53'000'000u);
    EXPECT_GE(hq.high, 53'000'000u);
    // A measured export: 180 frames of 1080p 60 in ProRes 422 HQ (yuv422p10le) came to 159.1 MB.
    auto const     measuredHq = estimateOutputBytes(prores, 180, "prores_ks");
    uint64_t const midHq      = estimateVideoMidpointBytes(prores, 180, "prores_ks");
    EXPECT_LE(measuredHq.low, 159'100'000u);
    EXPECT_GE(measuredHq.high, 159'100'000u);
    EXPECT_GE(midHq, 155'000'000u);
    EXPECT_LE(midHq, 163'000'000u);
    // A correction learned for 4444 with alpha leaves 422 HQ alone.
    EXPECT_EQ(sizeCorrectionKey(prores), "prores-hq");
    ExportStats alphaOnly;
    alphaOnly.sizeCorrection["prores-alpha"] = 4.0;
    EXPECT_EQ(estimateOutputBytes(prores, 180, "prores_ks", &alphaOnly).high, measuredHq.high);

    prores.transparentBackground = true;
    auto const alpha             = estimateOutputBytes(prores, 60, "prores_ks");
    EXPECT_LE(alpha.low, 196'625'000u);
    EXPECT_GE(alpha.high, 196'625'000u);
    EXPECT_EQ(sizeCorrectionKey(prores), "prores-alpha");
    EXPECT_LT(hq.high, alpha.high);

    // A measured export: 90 frames of 1080p 60 in ProRes 4444 with alpha came to 294,966,702 bytes.
    auto const     measured4444 = estimateOutputBytes(prores, 90, "prores_ks");
    uint64_t const mid4444      = estimateVideoMidpointBytes(prores, 90, "prores_ks");
    EXPECT_LE(measured4444.low, 294'966'702u);
    EXPECT_GE(measured4444.high, 294'966'702u);
    EXPECT_GE(mid4444, 292'000'000u);
    EXPECT_LE(mid4444, 298'000'000u);
}

TEST(ExportEstimateTest, EstimatesPngSequenceAndGifOutputByteRanges) {
    auto png             = makeHdSettings(ExportVideoCodec::Png, ExportQuality::High);
    png.container        = ExportContainer::PngSequence;
    png.audio            = false;
    auto const opaquePng = estimateVideoMidpointBytes(png, 90, "png");
    // A measured export: 90 frames of 1080p RGBA PNG (SSAA 2x) came to 99.3 MB.
    png.transparentBackground = true;
    auto const     pngRange   = estimateOutputBytes(png, 90, "png");
    uint64_t const pngMid     = estimateVideoMidpointBytes(png, 90, "png");
    EXPECT_LE(pngRange.low, 99'300'000u);
    EXPECT_GE(pngRange.high, 99'300'000u);
    EXPECT_GE(pngMid, 97'000'000u);
    EXPECT_LE(pngMid, 102'000'000u);
    // The keyed sky of a transparent export compresses to almost nothing, so opaque frames are the larger ones.
    EXPECT_GT(opaquePng, pngMid * 7 / 5);
    // A measured export: 180 frames of opaque 1080p RGB PNG came to 306.2 MB.
    png.transparentBackground = false;
    auto const     rgbRange   = estimateOutputBytes(png, 180, "png");
    uint64_t const rgbMid     = estimateVideoMidpointBytes(png, 180, "png");
    EXPECT_LE(rgbRange.low, 306'200'000u);
    EXPECT_GE(rgbRange.high, 306'200'000u);
    EXPECT_GE(rgbMid, 300'000'000u);
    EXPECT_LE(rgbMid, 315'000'000u);

    ExportSettings gif;
    applyPreset(gif, builtInExportPresets()[3]);
    auto const gifRange = estimateOutputBytes(gif, 90, "gif");
    EXPECT_GT(gifRange.low, 0u);
    EXPECT_LT(gifRange.low, gifRange.high);
    EXPECT_LT(static_cast<double>(gifRange.high), 40 * kMegabyte);
}

TEST(ExportEstimateTest, AddsAudioByteEstimatesAndFormatsByteRanges) {
    auto const h265   = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    auto       silent = h265;
    silent.audio      = false;
    auto flac         = h265;
    flac.audioCodec   = AudioCodec::Flac;
    auto const base   = estimateOutputBytes(silent, 600, "libx265").low;
    // 10 s of 192 kb/s AAC and of ~900 kb/s FLAC, give or take rounding.
    EXPECT_LE(estimateOutputBytes(h265, 600, "libx265").low - base - 240'000 + 1, 2u);
    EXPECT_LE(estimateOutputBytes(flac, 600, "libx265").low - base - 1'125'000 + 1, 2u);
    EXPECT_EQ(estimateOutputBytes(h265, 0, "libx265").high, 0u);

    EXPECT_EQ(formatBytes(8 * 1024 * 1024), "8 MB");
    EXPECT_EQ(formatBytes(1288490189), "1.2 GB");
    EXPECT_EQ(formatBytes(512), "512 B");
    EXPECT_EQ(
        formatByteRange({static_cast<uint64_t>(5.5 * kMegabyte), static_cast<uint64_t>(9 * kMegabyte)}),
        "5.5-9 MB"
    );
}

TEST(ExportEstimateTest, ComputesExportWorkPixelsAndEstimatedDuration) {
    auto        settings = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    ExportStats stats;
    EXPECT_FALSE(estimateDurationSeconds(settings, 600, stats).has_value());
    settings.warmupFrames = 0;
    settings.ssaa         = 2;
    EXPECT_EQ(exportWorkPixels(settings, 10), 1920ull * 1080 * 4 * 10);
    settings.extraRenders = 1;
    settings.warmupFrames = 5;
    EXPECT_EQ(exportWorkPixels(settings, 10), 1920ull * 1080 * 4 * 25);
    stats.pixelsPerSecond = 1920.0 * 1080 * 4 * 25 / 2.0;
    auto const seconds    = estimateDurationSeconds(settings, 10, stats);
    ASSERT_TRUE(seconds.has_value());
    EXPECT_EQ(*seconds, 2.0);
}

TEST(ExportNamingTest, SanitizesExportFileNamesAndBuildsAudioCaptureNames) {
    using std::chrono::day;
    using std::chrono::month;
    using std::chrono::year;
    using std::chrono::year_month_day;

    year_month_day const date{year{2026}, month{11}, day{24}};
    EXPECT_EQ(buildDefaultExportName("风扇", date, "场景 1"), "风扇 2026-11-24 场景 1");
    EXPECT_EQ(buildDefaultExportName("", date, ""), "2026-11-24");
    EXPECT_EQ(buildDefaultExportName("a/b:c", date, ""), "abc 2026-11-24");

    EXPECT_EQ(sanitizeFileName("a<b>c:d\"e/f\\g|h?i*j"), "abcdefghij");
    EXPECT_EQ(sanitizeFileName("tab\there\x01"), "tabhere");
    EXPECT_EQ(sanitizeFileName("  name. . "), "name");
    EXPECT_EQ(sanitizeFileName("..."), "replay-export");
    EXPECT_EQ(sanitizeFileName(""), "replay-export");
    EXPECT_EQ(sanitizeFileName("CON"), "_CON");
    EXPECT_EQ(sanitizeFileName("con.txt"), "_con.txt");
    EXPECT_EQ(sanitizeFileName("Com7"), "_Com7");
    EXPECT_EQ(sanitizeFileName("LPT9"), "_LPT9");
    EXPECT_EQ(sanitizeFileName("COM0"), "COM0");
    EXPECT_EQ(sanitizeFileName("CONSOLE"), "CONSOLE");
    EXPECT_EQ(sanitizeFileName("NUL "), "_NUL");

    std::string longName;
    for (int i = 0; i < 60; ++i) longName += "风";
    auto const capped = sanitizeFileName(longName);
    EXPECT_LE(capped.size(), MaxExportFileNameBytes);
    EXPECT_EQ(capped.size() % 3, 0u);
    EXPECT_GE(capped.size(), 117u);

    ExportSettings capture;
    capture.outputName = "scene";
    capture.container  = ExportContainer::WebM;
    EXPECT_EQ(audioCaptureFileName(capture), "scene.audio.tmp.wav");
    capture.outputName = "../bad/name:1?.mp4";
    EXPECT_EQ(audioCaptureFileName(capture), "..badname1.audio.tmp.wav");
    capture.outputName = "  ...  ";
    EXPECT_EQ(audioCaptureFileName(capture), "replay-export.audio.tmp.wav");
    capture.outputName = "CON";
    EXPECT_EQ(audioCaptureFileName(capture), "_CON.audio.tmp.wav");
    capture.outputName = "scene";
    capture.container  = ExportContainer::PngSequence;
    capture.format     = ExportFormat::PngSequence;
    EXPECT_EQ(audioCaptureFileName(capture), "scene.audio.wav");
    capture.container = ExportContainer::Gif;
    capture.format    = ExportFormat::Mp4Video;
    EXPECT_EQ(audioCaptureFileName(capture), "scene.audio.wav");
}

TEST(ExportSummaryTest, FormatsExportSummaryAndResolutionLabels) {
    auto settings = makeHdSettings(ExportVideoCodec::H265, ExportQuality::High);
    EXPECT_EQ(exportSummary(settings, "hevc_nvenc"), "1080p 60 FPS \u00b7 H.265 \u00b7 NVENC");
    EXPECT_EQ(exportSummary(settings, "libx265"), "1080p 60 FPS \u00b7 H.265");
    EXPECT_EQ(exportSummary(settings, "libx265", "Software"), "1080p 60 FPS \u00b7 H.265 \u00b7 Software");
    EXPECT_EQ(exportSummary(settings, ""), "1080p 60 FPS \u00b7 H.265");
    settings.resolutionX = 3840;
    settings.resolutionY = 2160;
    settings.frameRate   = {30000, 1001};
    EXPECT_TRUE(exportSummary(settings, "h264_amf").starts_with("4K 29.97 FPS"));
    EXPECT_EQ(resolutionLabel(2560, 1440), "1440p");
    EXPECT_EQ(resolutionLabel(1280, 720), "720p");
    EXPECT_EQ(resolutionLabel(1000, 1000), "1000\u00d71000");
    EXPECT_STREQ(codecDisplayName(ExportVideoCodec::ProRes), "ProRes");
}

TEST(ExportSummaryTest, NativeResolutionUsesHintOrNativeLabel) {
    auto settings        = makeHdSettings(ExportVideoCodec::Png, ExportQuality::Lossless);
    settings.resolutionX = 0;
    settings.resolutionY = 0;
    settings.container   = ExportContainer::PngSequence;
    settings.videoCodec  = ExportVideoCodec::Png;
    EXPECT_EQ(exportSummary(settings, "png"), "native 60 FPS \u00b7 PNG");
    EXPECT_EQ(exportSummary(settings, "png", {}, 1280, 720), "720p 60 FPS \u00b7 PNG");
    EXPECT_EQ(resolutionLabel(0, 0), "native");
    EXPECT_EQ(exportSummary(settings, "png", {}, 800, 600), "800\u00d7600 60 FPS \u00b7 PNG");
}

TEST(ExportEstimateTest, NativeResolutionEstimatesFromHintAndStaysEmptyWithoutOne) {
    auto settings        = makeHdSettings(ExportVideoCodec::Png, ExportQuality::Lossless);
    settings.audio       = false;
    settings.resolutionX = 0;
    settings.resolutionY = 0;
    settings.container   = ExportContainer::PngSequence;
    settings.videoCodec  = ExportVideoCodec::Png;

    EXPECT_EQ(estimateOutputBytes(settings, 60, "png").high, 0u);
    EXPECT_EQ(estimateVideoMidpointBytes(settings, 60, "png"), 0u);
    EXPECT_EQ(exportWorkPixels(settings, 60), 0u);

    auto const hinted = estimateOutputBytes(settings, 60, "png", nullptr, 1280, 720);
    EXPECT_GT(hinted.high, 0u);
    EXPECT_GT(estimateVideoMidpointBytes(settings, 60, "png", 1280, 720), 0u);
    EXPECT_EQ(exportWorkPixels(settings, 60, 1280, 720), 1280ull * 720 * (60 + settings.warmupFrames));

    auto const explicitSize = settings;
    auto       sized        = explicitSize;
    sized.resolutionX       = 1280;
    sized.resolutionY       = 720;
    EXPECT_EQ(estimateOutputBytes(sized, 60, "png").high, hinted.high);
}

TEST(ExportPipelineConfigTest, MediaCodecBackendCatalogSummaryAndPresetRoundtrip) {
    EXPECT_STREQ(backendName(ExportEncoderBackend::MediaCodec), "mediacodec");

    EXPECT_STREQ(encoderNameFor(ExportVideoCodec::H264, ExportEncoderBackend::MediaCodec), "h264_mediacodec");
    EXPECT_STREQ(encoderNameFor(ExportVideoCodec::H265, ExportEncoderBackend::MediaCodec), "hevc_mediacodec");
    EXPECT_STREQ(encoderNameFor(ExportVideoCodec::Vp9, ExportEncoderBackend::MediaCodec), "vp9_mediacodec");
    EXPECT_STREQ(encoderNameFor(ExportVideoCodec::Av1, ExportEncoderBackend::MediaCodec), "av1_mediacodec");

    EXPECT_EQ(backendOfEncoder("h264_mediacodec"), ExportEncoderBackend::MediaCodec);
    EXPECT_EQ(backendOfEncoder("hevc_mediacodec"), ExportEncoderBackend::MediaCodec);
    EXPECT_EQ(backendOfEncoder("vp9_mediacodec"), ExportEncoderBackend::MediaCodec);
    EXPECT_EQ(backendOfEncoder("av1_mediacodec"), ExportEncoderBackend::MediaCodec);

    auto caps = makeSoftwareOnlyEncoders();
    caps.encoders.insert("h264_mediacodec");
    caps.encoders.insert("vp9_mediacodec");
    EXPECT_EQ(resolveEncoder(ExportVideoCodec::H264, ExportEncoderBackend::Auto, caps, false), "h264_mediacodec");
    EXPECT_EQ(resolveEncoder(ExportVideoCodec::Vp9, ExportEncoderBackend::Auto, caps, false), "vp9_mediacodec");
    EXPECT_EQ(resolveEncoder(ExportVideoCodec::Vp9, ExportEncoderBackend::Auto, caps, true), "libvpx-vp9");

    auto const settings = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    EXPECT_EQ(exportSummary(settings, "h264_mediacodec"), "1080p 60 FPS \u00b7 H.264 \u00b7 MediaCodec");

    auto const      presetPath = std::filesystem::temp_directory_path() / "pb_mediacodec_presets_roundtrip.json";
    std::error_code ec;
    std::filesystem::remove(presetPath, ec);

    ExportPresetStore store(presetPath);
    ExportSettings    mcSettings = makeHdSettings(ExportVideoCodec::H265, ExportQuality::Medium);
    mcSettings.encoder           = ExportEncoderBackend::MediaCodec;
    auto const&       added      = store.add(capturePreset(mcSettings, "Android MC"));
    std::string const addedId    = added.id;
    ASSERT_TRUE(store.save());

    ExportPresetStore reloaded(presetPath);
    ASSERT_TRUE(reloaded.load());
    ASSERT_EQ(reloaded.presets().size(), 1u);
    EXPECT_EQ(reloaded.presets()[0].id, addedId);
    EXPECT_EQ(reloaded.presets()[0].encoder, ExportEncoderBackend::MediaCodec);
    std::filesystem::remove(presetPath, ec);
}

TEST(ExportPipelineConfigTest, BuildsStructuredVideoEncoderPlan) {
    auto x264Crf        = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    x264Crf.videoCrf    = 21;
    auto const x264Plan = buildVideoEncoderPlan(x264Crf, "libx264");
    EXPECT_EQ(x264Plan.encoderName, "libx264");
    EXPECT_EQ(x264Plan.muxerName, "mp4");
    EXPECT_EQ(x264Plan.pixelFormatName, "yuv420p");
    EXPECT_TRUE(x264Plan.padToEven);
    EXPECT_TRUE(hasOptionKey(x264Plan.codecOptions, "preset"));
    EXPECT_TRUE(hasOption(x264Plan.codecOptions, "crf", "21"));
    EXPECT_TRUE(hasOption(x264Plan.muxerOptions, "movflags", "+faststart"));

    auto x264Lossless       = x264Crf;
    x264Lossless.quality    = ExportQuality::Lossless;
    auto const losslessPlan = buildVideoEncoderPlan(x264Lossless, "libx264");
    EXPECT_TRUE(hasOption(losslessPlan.codecOptions, "qp", "0"));
    EXPECT_FALSE(hasOptionKey(losslessPlan.codecOptions, "crf"));

    auto prores          = makeHdSettings(ExportVideoCodec::ProRes, ExportQuality::High);
    prores.container     = ExportContainer::Mov;
    auto const prores422 = buildVideoEncoderPlan(prores, "prores_ks");
    EXPECT_TRUE(prores422.padToEven);
    EXPECT_TRUE(prores422.profile.has_value());
    EXPECT_NE(prores422.pixelFormatName, "yuva444p10le");

    prores.transparentBackground = true;
    auto const prores4444        = buildVideoEncoderPlan(prores, "prores_ks");
    EXPECT_EQ(prores4444.pixelFormatName, "yuva444p10le");
    EXPECT_FALSE(prores4444.padToEven);
    EXPECT_EQ(prores4444.profile, 4);

    auto vp9Alpha                  = makeHdSettings(ExportVideoCodec::Vp9, ExportQuality::High);
    vp9Alpha.container             = ExportContainer::WebM;
    vp9Alpha.transparentBackground = true;
    auto const vp9AlphaPlan        = buildVideoEncoderPlan(vp9Alpha, "libvpx-vp9");
    EXPECT_EQ(vp9AlphaPlan.pixelFormatName, "yuva420p");

    auto vp9Lossless     = vp9Alpha;
    vp9Lossless.quality  = ExportQuality::Lossless;
    auto const vp9LsPlan = buildVideoEncoderPlan(vp9Lossless, "libvpx-vp9");
    EXPECT_TRUE(hasOption(vp9LsPlan.codecOptions, "lossless", "1"));

    ExportSettings gif;
    applyPreset(gif, builtInExportPresets()[3]);
    auto const gifPlan = buildVideoEncoderPlan(gif, "gif");
    EXPECT_EQ(gifPlan.muxerName, "gif");
    EXPECT_EQ(gifPlan.pixelFormatName, "pal8");
    EXPECT_FALSE(gifPlan.padToEven);

    auto const mc     = makeHdSettings(ExportVideoCodec::H264, ExportQuality::High);
    auto const mcPlan = buildVideoEncoderPlan(mc, "h264_mediacodec");
    EXPECT_EQ(mcPlan.encoderName, "h264_mediacodec");
    EXPECT_EQ(mcPlan.pixelFormatName, "nv12");
    EXPECT_TRUE(mcPlan.padToEven);
    EXPECT_GT(mcPlan.bitRate, 0);
    EXPECT_TRUE(hasOption(mcPlan.codecOptions, "bitrate_mode", "vbr"));
}

TEST(ExportPipelineConfigTest, BuildsStructuredAudioEncoderPlan) {
    auto const aacMp4 = buildAudioEncoderPlan(ExportContainer::Mp4, AudioCodec::Aac, 192);
    EXPECT_EQ(aacMp4.encoderName, "aac");
    EXPECT_GT(aacMp4.bitRate, 0);
    EXPECT_FALSE(aacMp4.experimental);
    EXPECT_TRUE(hasOption(aacMp4.muxerOptions, "movflags", "+faststart"));

    auto const aacMov = buildAudioEncoderPlan(ExportContainer::Mov, AudioCodec::Aac, 256);
    EXPECT_EQ(aacMov.encoderName, "aac");
    EXPECT_FALSE(aacMov.experimental);
    EXPECT_TRUE(hasOption(aacMov.muxerOptions, "movflags", "+faststart"));

    auto const opusWebm = buildAudioEncoderPlan(ExportContainer::WebM, AudioCodec::Opus, 128);
    EXPECT_EQ(opusWebm.encoderName, "opus");
    EXPECT_TRUE(opusWebm.experimental);
    EXPECT_GT(opusWebm.bitRate, 0);
    EXPECT_FALSE(hasOptionKey(opusWebm.muxerOptions, "movflags"));

    auto const flacMkv = buildAudioEncoderPlan(ExportContainer::Mkv, AudioCodec::Flac, 192);
    EXPECT_EQ(flacMkv.encoderName, "flac");
    EXPECT_TRUE(flacMkv.experimental);
    EXPECT_FALSE(flacMkv.bitRate.has_value());
}

} // namespace
} // namespace playback::exporting
