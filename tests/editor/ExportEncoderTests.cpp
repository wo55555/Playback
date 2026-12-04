#include "playback/exporting/EncoderCatalog.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace playback::exporting;

int gFailureCount = 0;

void check(bool condition, char const* expr, int line) {
    if (condition) return;
    std::cerr << "FAIL line " << line << ": " << expr << '\n';
    ++gFailureCount;
}

#define CHECK(cond) check((cond), #cond, __LINE__)

std::string joined(std::vector<std::string> const& args) {
    std::string out;
    for (auto const& arg : args) {
        if (!out.empty()) out += ' ';
        out += arg;
    }
    return out;
}

bool contains(std::vector<std::string> const& args, std::string const& flag, std::string const& value) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == flag && args[i + 1] == value) return true;
    }
    return false;
}

bool hasFlag(std::vector<std::string> const& args, std::string const& flag) {
    return std::find(args.begin(), args.end(), flag) != args.end();
}

template <class T>
bool listed(std::vector<T> const& values, T value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

EncoderCapabilities allEncoders() {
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

EncoderCapabilities softwareOnly() {
    return EncoderCapabilities{
        {"libx264", "libx265", "libsvtav1", "libvpx-vp9", "prores_ks", "gif", "png", "h264_mf", "hevc_mf"}
    };
}

void testDefaultsReproduceLegacyWriterArgs() {
    ExportSettings const settings;
    CHECK(settings.container == ExportContainer::Mp4);
    CHECK(settings.videoCodec == ExportVideoCodec::H264);
    CHECK(settings.encoder == ExportEncoderBackend::Software);
    CHECK(settings.quality == ExportQuality::High);
    CHECK(!settings.transparentBackground);

    auto const caps    = allEncoders();
    auto const encoder = resolveEncoder(settings.videoCodec, settings.encoder, caps);
    CHECK(encoder == "libx264");
    // The output half of the fixed command line FfmpegVideoWriter builds today.
    CHECK(
        joined(buildVideoEncodeArgs(settings, encoder))
        == "-c:v libx264 -preset medium -crf 18 -vf pad=ceil(iw/2)*2:ceil(ih/2)*2 -pix_fmt yuv420p -movflags +faststart"
    );
    CHECK(validate(settings, caps).empty());

    ExportSettings fast;
    fast.encodeSpeed = VideoEncodeSpeed::Fastest;
    CHECK(contains(buildVideoEncodeArgs(fast, "libx264"), "-preset", "ultrafast"));

    CHECK(exportFormatForContainer(ExportContainer::Mp4) == ExportFormat::Mp4Video);
    CHECK(exportFormatForContainer(ExportContainer::WebM) == ExportFormat::Mp4Video);
    CHECK(exportFormatForContainer(ExportContainer::PngSequence) == ExportFormat::PngSequence);
    CHECK(containerForExportFormat(ExportFormat::Mp4Video) == ExportContainer::Mp4);
    CHECK(containerForExportFormat(ExportFormat::PngSequence) == ExportContainer::PngSequence);
}

void testContainerCodecTable() {
    using C = ExportVideoCodec;
    CHECK(containerSupportsCodec(ExportContainer::Mp4, C::H264));
    CHECK(containerSupportsCodec(ExportContainer::Mp4, C::H265));
    CHECK(containerSupportsCodec(ExportContainer::Mp4, C::Av1));
    CHECK(!containerSupportsCodec(ExportContainer::Mp4, C::Vp9));
    CHECK(!containerSupportsCodec(ExportContainer::Mp4, C::ProRes));
    CHECK(codecsForContainer(ExportContainer::Mkv).size() == 5);
    CHECK(!containerSupportsCodec(ExportContainer::Mkv, C::Gif));
    CHECK(containerSupportsCodec(ExportContainer::Mov, C::ProRes));
    CHECK(!containerSupportsCodec(ExportContainer::Mov, C::Av1));
    CHECK(containerSupportsCodec(ExportContainer::WebM, C::Vp9));
    CHECK(containerSupportsCodec(ExportContainer::WebM, C::Av1));
    CHECK(!containerSupportsCodec(ExportContainer::WebM, C::H264));
    CHECK((codecsForContainer(ExportContainer::Gif) == std::vector<C>{C::Gif}));
    CHECK((codecsForContainer(ExportContainer::PngSequence) == std::vector<C>{C::Png}));

    for (auto container :
         {ExportContainer::Mp4,
          ExportContainer::Mkv,
          ExportContainer::Mov,
          ExportContainer::WebM,
          ExportContainer::Gif,
          ExportContainer::PngSequence}) {
        CHECK(containerSupportsCodec(container, defaultCodecForContainer(container)));
    }
    CHECK(defaultCodecForContainer(ExportContainer::Mp4) == C::H264);

    CHECK(std::string(containerExtension(ExportContainer::Mp4)) == ".mp4");
    CHECK(std::string(containerExtension(ExportContainer::Mkv)) == ".mkv");
    CHECK(std::string(containerExtension(ExportContainer::Mov)) == ".mov");
    CHECK(std::string(containerExtension(ExportContainer::WebM)) == ".webm");
    CHECK(std::string(containerExtension(ExportContainer::Gif)) == ".gif");
    CHECK(std::string(containerExtension(ExportContainer::PngSequence)).empty());

    CHECK(supportsAlpha(ExportContainer::Mov, C::ProRes));
    CHECK(supportsAlpha(ExportContainer::Mkv, C::ProRes));
    CHECK(supportsAlpha(ExportContainer::WebM, C::Vp9));
    CHECK(supportsAlpha(ExportContainer::PngSequence, C::Png));
    CHECK(!supportsAlpha(ExportContainer::Mp4, C::H264));
    CHECK(!supportsAlpha(ExportContainer::Mov, C::H265));
    CHECK(!supportsAlpha(ExportContainer::WebM, C::Av1));
    CHECK(!supportsAlpha(ExportContainer::Gif, C::Gif));
}

void testAutoEncoderResolution() {
    using B = ExportEncoderBackend;
    using C = ExportVideoCodec;

    auto const all = allEncoders();
    CHECK(resolveEncoder(C::H264, B::Auto, all) == "h264_nvenc");
    CHECK(resolveEncoder(C::H265, B::Auto, all) == "hevc_nvenc");
    CHECK(resolveEncoder(C::Av1, B::Auto, all) == "av1_nvenc");
    CHECK(resolveEncoder(C::Vp9, B::Auto, all) == "libvpx-vp9");
    CHECK(resolveEncoder(C::ProRes, B::Auto, all) == "prores_ks");
    CHECK(resolveEncoder(C::Gif, B::Auto, all) == "gif");
    CHECK(resolveEncoder(C::Png, B::Auto, all) == "png");

    EncoderCapabilities const amfAndQsv{
        {"libx264", "h264_amf", "h264_qsv", "av1_qsv", "libsvtav1"}
    };
    CHECK(resolveEncoder(C::H264, B::Auto, amfAndQsv) == "h264_amf");
    CHECK(resolveEncoder(C::Av1, B::Auto, amfAndQsv) == "av1_qsv");
    CHECK(resolveEncoder(C::H265, B::Auto, amfAndQsv).empty());

    auto const software = softwareOnly();
    CHECK(resolveEncoder(C::H264, B::Auto, software) == "libx264");
    CHECK(resolveEncoder(C::Av1, B::Auto, software) == "libsvtav1");

    EncoderCapabilities const mfOnly{
        {"h264_mf", "hevc_mf"}
    };
    CHECK(resolveEncoder(C::H264, B::Auto, mfOnly) == "h264_mf");
    CHECK(resolveEncoder(C::Av1, B::Auto, mfOnly).empty());

    CHECK(resolveEncoder(C::H264, B::Nvenc, software).empty());
    CHECK(resolveEncoder(C::H264, B::Qsv, all) == "h264_qsv");
    CHECK(resolveEncoder(C::Vp9, B::Nvenc, all).empty());
    CHECK(resolveEncoder(C::ProRes, B::Amf, all).empty());
    CHECK(resolveEncoder(C::Av1, B::MediaFoundation, all).empty());
    CHECK(resolveEncoder(C::H264, B::Auto, EncoderCapabilities{}).empty());

    CHECK(
        (availableBackends(C::H264, all) == std::vector<B>{B::Nvenc, B::Amf, B::Qsv, B::Software, B::MediaFoundation})
    );
    CHECK((availableBackends(C::Av1, all) == std::vector<B>{B::Nvenc, B::Amf, B::Qsv, B::Software}));
    CHECK((availableBackends(C::Vp9, all) == std::vector<B>{B::Software}));
    CHECK((availableBackends(C::H264, amfAndQsv) == std::vector<B>{B::Amf, B::Qsv, B::Software}));
    CHECK(availableBackends(C::H265, amfAndQsv).empty());

    CHECK(backendOfEncoder("libx264") == B::Software);
    CHECK(backendOfEncoder("hevc_nvenc") == B::Nvenc);
    CHECK(backendOfEncoder("av1_amf") == B::Amf);
    CHECK(backendOfEncoder("h264_qsv") == B::Qsv);
    CHECK(backendOfEncoder("hevc_mf") == B::MediaFoundation);
}

void testAlphaForcesSoftware() {
    using B        = ExportEncoderBackend;
    using C        = ExportVideoCodec;
    auto const all = allEncoders();
    CHECK(resolveEncoder(C::H264, B::Auto, all, true) == "libx264");
    CHECK(resolveEncoder(C::H264, B::Nvenc, all, true).empty());
    CHECK(resolveEncoder(C::Vp9, B::Auto, all, true) == "libvpx-vp9");

    EncoderCapabilities const hardwareOnly{
        {"h264_nvenc", "h264_mf"}
    };
    CHECK(resolveEncoder(C::H264, B::Auto, hardwareOnly, true).empty());

    ExportSettings vp9;
    vp9.container             = ExportContainer::WebM;
    vp9.videoCodec            = C::Vp9;
    vp9.encoder               = B::Auto;
    vp9.transparentBackground = true;
    vp9.audioCodec            = AudioCodec::Opus;
    CHECK(validate(vp9, all).empty());
    auto const vp9Args = buildVideoEncodeArgs(vp9, "libvpx-vp9");
    CHECK(contains(vp9Args, "-pix_fmt", "yuva420p"));
    CHECK(!hasFlag(vp9Args, "-movflags"));

    ExportSettings prores;
    prores.container             = ExportContainer::Mov;
    prores.videoCodec            = C::ProRes;
    prores.transparentBackground = true;
    auto const proresArgs        = buildVideoEncodeArgs(prores, "prores_ks");
    CHECK(contains(proresArgs, "-profile:v", "4"));
    CHECK(contains(proresArgs, "-pix_fmt", "yuva444p10le"));
    CHECK(!hasFlag(proresArgs, "-vf"));
    CHECK(qualityParamLabel("prores_ks", ExportQuality::High, true) == "ProRes 4444");

    ExportSettings png;
    png.container             = ExportContainer::PngSequence;
    png.videoCodec            = C::Png;
    png.transparentBackground = true;
    CHECK(joined(buildVideoEncodeArgs(png, "png")) == "-c:v png -pix_fmt rgba");
    png.transparentBackground = false;
    CHECK(joined(buildVideoEncodeArgs(png, "png")) == "-c:v png -pix_fmt rgb24");
}

void testQualityArgsPerEncoder() {
    auto argsFor = [](ExportContainer container, ExportVideoCodec codec, ExportQuality quality, char const* encoder) {
        ExportSettings settings;
        settings.container  = container;
        settings.videoCodec = codec;
        settings.quality    = quality;
        return buildVideoEncodeArgs(settings, encoder);
    };
    using C        = ExportVideoCodec;
    using Q        = ExportQuality;
    auto const mp4 = ExportContainer::Mp4;

    CHECK(contains(argsFor(mp4, C::H264, Q::Low, "libx264"), "-crf", "28"));
    CHECK(contains(argsFor(mp4, C::H264, Q::Medium, "libx264"), "-crf", "23"));
    auto const x264Lossless = argsFor(mp4, C::H264, Q::Lossless, "libx264");
    CHECK(contains(x264Lossless, "-qp", "0"));
    CHECK(!hasFlag(x264Lossless, "-crf"));

    CHECK(contains(argsFor(mp4, C::H265, Q::High, "libx265"), "-crf", "18"));
    CHECK(contains(argsFor(mp4, C::H265, Q::Lossless, "libx265"), "-x265-params", "lossless=1"));

    auto const nvenc = argsFor(mp4, C::H264, Q::High, "h264_nvenc");
    CHECK(contains(nvenc, "-rc", "vbr"));
    CHECK(contains(nvenc, "-cq", "19"));
    CHECK(contains(nvenc, "-b:v", "0"));
    CHECK(contains(nvenc, "-preset", "p6"));
    auto const nvencLossless = argsFor(mp4, C::H265, Q::Lossless, "hevc_nvenc");
    CHECK(contains(nvencLossless, "-tune", "lossless"));
    CHECK(!hasFlag(nvencLossless, "-cq"));

    auto const amf = argsFor(mp4, C::H264, Q::Medium, "h264_amf");
    CHECK(contains(amf, "-rc", "cqp"));
    CHECK(contains(amf, "-qp_i", "23"));
    CHECK(contains(amf, "-qp_p", "23"));

    auto const qsv = argsFor(mp4, C::H264, Q::Low, "h264_qsv");
    CHECK(contains(qsv, "-global_quality", "28"));
    CHECK(contains(qsv, "-pix_fmt", "nv12"));

    auto const svt = argsFor(mp4, C::Av1, Q::High, "libsvtav1");
    CHECK(contains(svt, "-crf", "24"));
    CHECK(contains(svt, "-preset", "7"));
    ExportSettings svtFastest;
    svtFastest.videoCodec  = C::Av1;
    svtFastest.encodeSpeed = VideoEncodeSpeed::Fastest;
    CHECK(contains(buildVideoEncodeArgs(svtFastest, "libsvtav1"), "-preset", "9"));

    CHECK(contains(argsFor(mp4, C::Av1, Q::High, "av1_nvenc"), "-cq", "24"));
    CHECK(contains(argsFor(mp4, C::Av1, Q::Low, "av1_amf"), "-qp_i", "160"));

    auto const webm = ExportContainer::WebM;
    auto const vp9  = argsFor(webm, C::Vp9, Q::Low, "libvpx-vp9");
    CHECK(contains(vp9, "-crf", "40"));
    CHECK(contains(vp9, "-b:v", "0"));
    CHECK(contains(vp9, "-row-mt", "1"));
    CHECK(contains(vp9, "-pix_fmt", "yuv420p"));
    auto const vp9Lossless = argsFor(webm, C::Vp9, Q::Lossless, "libvpx-vp9");
    CHECK(contains(vp9Lossless, "-lossless", "1"));
    CHECK(!hasFlag(vp9Lossless, "-crf"));

    auto const mov = ExportContainer::Mov;
    CHECK(contains(argsFor(mov, C::ProRes, Q::Low, "prores_ks"), "-profile:v", "1"));
    CHECK(contains(argsFor(mov, C::ProRes, Q::Medium, "prores_ks"), "-profile:v", "2"));
    auto const proresHq = argsFor(mov, C::ProRes, Q::High, "prores_ks");
    CHECK(contains(proresHq, "-profile:v", "3"));
    CHECK(contains(proresHq, "-pix_fmt", "yuv422p10le"));
    CHECK(contains(proresHq, "-movflags", "+faststart"));

    CHECK(joined(argsFor(ExportContainer::Gif, C::Gif, Q::High, "gif")) == "-c:v gif");

    CHECK(listed(supportedQualities(C::H264, "libx264"), Q::Lossless));
    CHECK(listed(supportedQualities(C::H264, "h264_nvenc"), Q::Lossless));
    CHECK(!listed(supportedQualities(C::Av1, "av1_nvenc"), Q::Lossless));
    CHECK(!listed(supportedQualities(C::Av1, "libsvtav1"), Q::Lossless));
    CHECK(!listed(supportedQualities(C::ProRes, "prores_ks"), Q::Lossless));
    CHECK(!listed(supportedQualities(C::H264, "h264_mf"), Q::Lossless));
    CHECK(!listed(supportedQualities(C::H264, "h264_amf"), Q::Lossless));
    CHECK(supportedQualities(C::H264, "h264_qsv").size() == 3);
    CHECK(supportedQualities(C::Gif, "gif").empty());
    CHECK(supportedQualities(C::Png, "png").empty());

    CHECK(qualityParamLabel("libx264", Q::High) == "CRF 18");
    CHECK(qualityParamLabel("libx264", Q::Lossless) == "QP 0");
    CHECK(qualityParamLabel("h264_nvenc", Q::High) == "CQ 19");
    CHECK(qualityParamLabel("av1_nvenc", Q::Medium) == "CQ 32");
    CHECK(qualityParamLabel("hevc_amf", Q::High) == "QP 18");
    CHECK(qualityParamLabel("av1_amf", Q::High) == "QP 96");
    CHECK(qualityParamLabel("h264_qsv", Q::Medium) == "ICQ 23");
    CHECK(qualityParamLabel("libsvtav1", Q::Low) == "CRF 40");
    CHECK(qualityParamLabel("libvpx-vp9", Q::Lossless) == "Lossless");
    CHECK(qualityParamLabel("prores_ks", Q::High) == "ProRes 422 HQ");
    CHECK(qualityParamLabel("prores_ks", Q::Low) == "ProRes 422 LT");
}

void testValidationCodes() {
    using I        = ExportEncoderIssue;
    auto const all = allEncoders();

    ExportSettings incompatible;
    incompatible.container  = ExportContainer::Mp4;
    incompatible.videoCodec = ExportVideoCodec::Vp9;
    CHECK((validate(incompatible, all) == std::vector<I>{I::IncompatibleCodec}));

    ExportSettings alphaMp4;
    alphaMp4.transparentBackground = true;
    CHECK((validate(alphaMp4, all) == std::vector<I>{I::AlphaUnsupported}));

    ExportSettings missingEncoder;
    missingEncoder.videoCodec = ExportVideoCodec::H265;
    missingEncoder.encoder    = ExportEncoderBackend::Nvenc;
    CHECK((validate(missingEncoder, softwareOnly()) == std::vector<I>{I::EncoderUnavailable}));

    ExportSettings lossyOnly;
    lossyOnly.videoCodec = ExportVideoCodec::Av1;
    lossyOnly.quality    = ExportQuality::Lossless;
    CHECK((validate(lossyOnly, softwareOnly()) == std::vector<I>{I::QualityUnsupported}));

    ExportSettings proresAlphaInMp4;
    proresAlphaInMp4.videoCodec            = ExportVideoCodec::ProRes;
    proresAlphaInMp4.transparentBackground = true;
    CHECK((validate(proresAlphaInMp4, all) == std::vector<I>{I::IncompatibleCodec, I::AlphaUnsupported}));

    // A PNG sequence never needs ffmpeg.exe, so an empty encoder list is fine.
    ExportSettings png;
    png.container             = ExportContainer::PngSequence;
    png.videoCodec            = ExportVideoCodec::Png;
    png.transparentBackground = true;
    CHECK(validate(png, EncoderCapabilities{}).empty());

    ExportSettings gif;
    gif.container  = ExportContainer::Gif;
    gif.videoCodec = ExportVideoCodec::Gif;
    gif.quality    = ExportQuality::Lossless;
    CHECK(validate(gif, all).empty());
    CHECK((validate(gif, EncoderCapabilities{}) == std::vector<I>{I::EncoderUnavailable}));
}

void testLegacyDialogSettings() {
    ExportSettings mp4;
    mp4.format = ExportFormat::PngSequence;
    applyLegacyExportFormat(mp4, ExportFormat::Mp4Video);
    CHECK(mp4.container == ExportContainer::Mp4);
    CHECK(mp4.videoCodec == ExportVideoCodec::H264);
    CHECK(mp4.format == ExportFormat::Mp4Video);

    ExportSettings png;
    applyLegacyExportFormat(png, ExportFormat::PngSequence);
    CHECK(png.container == ExportContainer::PngSequence);
    CHECK(png.videoCodec == ExportVideoCodec::Png);
    CHECK(png.format == ExportFormat::PngSequence);
    CHECK(validate(png, EncoderCapabilities{}).empty());
    CHECK(validate(png).empty());

    // The dialog still passes its exact CRF; at the default 18 the command is unchanged.
    mp4.videoCrf = 18;
    CHECK(
        joined(buildVideoEncodeArgs(mp4, "libx264"))
        == "-c:v libx264 -preset medium -crf 18 -vf pad=ceil(iw/2)*2:ceil(ih/2)*2 -pix_fmt yuv420p -movflags +faststart"
    );
    mp4.videoCrf = 21;
    CHECK(contains(buildVideoEncodeArgs(mp4, "libx264"), "-crf", "21"));
    CHECK(contains(buildVideoEncodeArgs(mp4, "libx265"), "-crf", "18"));
    mp4.quality = ExportQuality::Lossless;
    CHECK(contains(buildVideoEncodeArgs(mp4, "libx264"), "-qp", "0"));
    CHECK(!hasFlag(buildVideoEncodeArgs(mp4, "libx264"), "-crf"));
}

void testAudioTable() {
    using A = AudioCodec;
    CHECK((audioCodecsForContainer(ExportContainer::Mp4) == std::vector<A>{A::Aac, A::Opus, A::Flac}));
    CHECK((audioCodecsForContainer(ExportContainer::Mkv) == std::vector<A>{A::Aac, A::Opus, A::Flac}));
    CHECK((audioCodecsForContainer(ExportContainer::Mov) == std::vector<A>{A::Aac}));
    CHECK((audioCodecsForContainer(ExportContainer::WebM) == std::vector<A>{A::Opus}));
    CHECK(audioCodecsForContainer(ExportContainer::Gif).empty());
    CHECK(audioCodecsForContainer(ExportContainer::PngSequence).empty());

    CHECK(supportsAudio(ExportContainer::Mp4, A::Opus));
    CHECK(!supportsAudio(ExportContainer::Mov, A::Flac));
    CHECK(!supportsAudio(ExportContainer::Mov, A::Opus));
    CHECK(!supportsAudio(ExportContainer::WebM, A::Aac));
    CHECK(!supportsAudio(ExportContainer::Gif, A::Aac));
    CHECK(containerMuxesAudio(ExportContainer::Mkv));
    CHECK(!containerMuxesAudio(ExportContainer::Gif));
    CHECK(!containerMuxesAudio(ExportContainer::PngSequence));
}

void testAudioMuxArgs() {
    ExportSettings const defaults;
    CHECK(
        joined(buildAudioMuxArgs(defaults.container, defaults.audioCodec, defaults.audioBitrateKbps))
        == "-c:v copy -c:a aac -b:a 192k -movflags +faststart"
    );
    CHECK(
        joined(buildAudioMuxArgs(ExportContainer::Mkv, AudioCodec::Opus, 96))
        == "-c:v copy -c:a opus -strict -2 -b:a 96k"
    );
    CHECK(joined(buildAudioMuxArgs(ExportContainer::Mkv, AudioCodec::Flac, 192)) == "-c:v copy -c:a flac -strict -2");
    CHECK(contains(buildAudioMuxArgs(ExportContainer::Mov, AudioCodec::Aac, 999), "-b:a", "320k"));
    CHECK(contains(buildAudioMuxArgs(ExportContainer::Mov, AudioCodec::Aac, 1), "-b:a", "64k"));
    CHECK(!hasFlag(buildAudioMuxArgs(ExportContainer::WebM, AudioCodec::Opus, 128), "-movflags"));
}

void testAudioValidation() {
    using I        = ExportEncoderIssue;
    auto const all = allEncoders();

    ExportSettings webmAac;
    webmAac.container  = ExportContainer::WebM;
    webmAac.videoCodec = ExportVideoCodec::Vp9;
    CHECK((validate(webmAac, all) == std::vector<I>{I::AudioIncompatible}));
    CHECK((validate(webmAac) == std::vector<I>{I::AudioIncompatible}));
    webmAac.audio = webmAac.externalAudio = false;
    CHECK(validate(webmAac, all).empty());
    CHECK(validate(webmAac, all, true).empty());

    ExportSettings movFlac;
    movFlac.container  = ExportContainer::Mov;
    movFlac.audioCodec = AudioCodec::Flac;
    CHECK((validate(movFlac, all) == std::vector<I>{I::AudioIncompatible}));
    // With game audio off, only playable external tracks would put audio in the file.
    movFlac.audio = false;
    CHECK(movFlac.externalAudio);
    CHECK(validate(movFlac, all).empty());
    CHECK(validate(movFlac).empty());
    CHECK((validate(movFlac, all, true) == std::vector<I>{I::AudioIncompatible}));
    CHECK((validate(movFlac, true) == std::vector<I>{I::AudioIncompatible}));
    movFlac.externalAudio = false;
    CHECK(validate(movFlac, all, true).empty());

    // Audio next to a GIF stays a sidecar WAV, so any codec setting is fine.
    ExportSettings gif;
    gif.container  = ExportContainer::Gif;
    gif.videoCodec = ExportVideoCodec::Gif;
    gif.audioCodec = AudioCodec::Flac;
    CHECK(validate(gif, all).empty());
}

void testValidationBeforeDetection() {
    using I = ExportEncoderIssue;
    CHECK(validate(ExportSettings{}).empty());

    ExportSettings hardware;
    hardware.videoCodec = ExportVideoCodec::H265;
    hardware.encoder    = ExportEncoderBackend::Nvenc;
    CHECK(validate(hardware).empty());

    ExportSettings lossyHardware;
    lossyHardware.videoCodec = ExportVideoCodec::Av1;
    lossyHardware.encoder    = ExportEncoderBackend::Nvenc;
    lossyHardware.quality    = ExportQuality::Lossless;
    CHECK((validate(lossyHardware) == std::vector<I>{I::QualityUnsupported}));
    lossyHardware.encoder = ExportEncoderBackend::Auto;
    CHECK((validate(lossyHardware) == std::vector<I>{I::QualityUnsupported}));

    ExportSettings av1Mf;
    av1Mf.videoCodec = ExportVideoCodec::Av1;
    av1Mf.encoder    = ExportEncoderBackend::MediaFoundation;
    CHECK((validate(av1Mf) == std::vector<I>{I::EncoderUnavailable}));

    ExportSettings vp9Nvenc;
    vp9Nvenc.container  = ExportContainer::WebM;
    vp9Nvenc.videoCodec = ExportVideoCodec::Vp9;
    vp9Nvenc.audioCodec = AudioCodec::Opus;
    vp9Nvenc.encoder    = ExportEncoderBackend::Nvenc;
    CHECK((validate(vp9Nvenc) == std::vector<I>{I::EncoderUnavailable}));

    ExportSettings alphaNvenc;
    alphaNvenc.container             = ExportContainer::Mov;
    alphaNvenc.videoCodec            = ExportVideoCodec::ProRes;
    alphaNvenc.encoder               = ExportEncoderBackend::Nvenc;
    alphaNvenc.transparentBackground = true;
    CHECK((validate(alphaNvenc) == std::vector<I>{I::EncoderUnavailable}));

    ExportSettings proresLossless;
    proresLossless.container  = ExportContainer::Mov;
    proresLossless.videoCodec = ExportVideoCodec::ProRes;
    proresLossless.encoder    = ExportEncoderBackend::Auto;
    proresLossless.quality    = ExportQuality::Lossless;
    CHECK((validate(proresLossless) == std::vector<I>{I::QualityUnsupported}));

    ExportSettings incompatible;
    incompatible.videoCodec            = ExportVideoCodec::Vp9;
    incompatible.transparentBackground = true;
    CHECK((validate(incompatible) == std::vector<I>{I::IncompatibleCodec, I::AlphaUnsupported}));
}

void testLogNames() {
    ExportSettings const defaults;
    CHECK(std::string(containerName(defaults.container)) == "mp4");
    CHECK(std::string(videoCodecName(defaults.videoCodec)) == "h264");
    CHECK(std::string(backendName(defaults.encoder)) == "software");
    CHECK(std::string(qualityName(defaults.quality)) == "high");
    CHECK(std::string(containerName(ExportContainer::PngSequence)) == "png-sequence");
    CHECK(std::string(videoCodecName(ExportVideoCodec::ProRes)) == "prores");
    CHECK(std::string(backendName(ExportEncoderBackend::MediaFoundation)) == "mediafoundation");
    CHECK(std::string(qualityName(ExportQuality::Lossless)) == "lossless");
    CHECK(std::string(containerName(static_cast<ExportContainer>(99))) == "unknown");
}

void testIssueLangKeys() {
    std::vector<std::string> keys;
    for (auto const issue :
         {ExportEncoderIssue::IncompatibleCodec,
          ExportEncoderIssue::AlphaUnsupported,
          ExportEncoderIssue::EncoderUnavailable,
          ExportEncoderIssue::QualityUnsupported,
          ExportEncoderIssue::AudioIncompatible}) {
        std::string const key = encoderIssueLangKey(issue);
        CHECK(key.starts_with("playback.refactorEditor.export."));
        CHECK(key != "playback.refactorEditor.export.invalidSettings");
        CHECK(!listed(keys, key));
        CHECK(std::string(encoderIssueMessage(issue)).size() > 0);
        keys.push_back(key);
    }
    CHECK(std::string(encoderIssueLangKey(ExportEncoderIssue::AudioIncompatible)).ends_with(".invalidAudioCodec"));
}

} // namespace

void runExportEncoderTests() {
    gFailureCount = 0;
    testDefaultsReproduceLegacyWriterArgs();
    testContainerCodecTable();
    testAutoEncoderResolution();
    testAlphaForcesSoftware();
    testQualityArgsPerEncoder();
    testValidationCodes();
    testLegacyDialogSettings();
    testAudioTable();
    testAudioMuxArgs();
    testAudioValidation();
    testValidationBeforeDetection();
    testIssueLangKeys();
    testLogNames();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " ExportEncoder test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
