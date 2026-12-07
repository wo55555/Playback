#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportNormalize.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSummary.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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

template <class T>
bool listed(std::vector<T> const& values, T value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

EncoderCapabilities softwareOnly() {
    EncoderCapabilities caps;
    for (char const* name : {"libx264", "libx265", "libsvtav1", "libvpx-vp9", "prores_ks", "gif", "png"}) {
        caps.encoders.insert(name);
    }
    return caps;
}

std::filesystem::path freshDir(char const* name) {
    auto            dir = std::filesystem::temp_directory_path() / "playback-export-tests" / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

void writeText(std::filesystem::path const& path, std::string const& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

constexpr double MB = 1024.0 * 1024.0;

ExportSettings hd(ExportVideoCodec codec, ExportQuality quality) {
    ExportSettings settings;
    settings.container   = codec == ExportVideoCodec::ProRes ? ExportContainer::Mov : ExportContainer::Mp4;
    settings.videoCodec  = codec;
    settings.quality     = quality;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
    settings.frameRate   = {60, 1};
    return settings;
}

void testBuiltInsAndApply() {
    auto const& presets = builtInExportPresets();
    CHECK(presets.size() == 4);
    for (auto const& preset : presets) {
        CHECK(preset.builtIn);
        ExportSettings settings;
        settings.outputName = "keep";
        settings.startTick  = 5;
        settings.videoCrf   = 20;
        applyPreset(settings, preset);
        CHECK(presetMatches(settings, preset));
        CHECK(settings.outputName == "keep");
        CHECK(settings.startTick == 5);
        CHECK(!settings.videoCrf);
        CHECK(settings.format == exportFormatForContainer(preset.container));
        CHECK(normalizeSettings(settings).empty());
    }
    CHECK(presets[1].resolutionX == 3840 && presets[1].videoCodec == ExportVideoCodec::H265);
    CHECK(presets[2].transparentBackground && presets[2].encoder == ExportEncoderBackend::Software);
    CHECK(presets[3].container == ExportContainer::Gif && !presets[3].audio && presets[3].frameRate.numerator == 30);

    ExportSettings settings;
    applyPreset(settings, presets[0]);
    settings.quality = ExportQuality::Low;
    CHECK(!presetMatches(settings, presets[0]));
    settings.quality   = ExportQuality::High;
    settings.frameRate = {120, 2};
    CHECK(presetMatches(settings, presets[0]));
    settings.outputDirectory = "elsewhere";
    settings.selectedClipIds = {"a"};
    CHECK(presetMatches(settings, presets[0]));

    auto captured = capturePreset(settings, "Mine");
    CHECK(captured.name == "Mine" && !captured.builtIn && presetMatches(settings, captured));
}

void testMachineAdaptation() {
    auto           caps     = softwareOnly();
    ExportSettings settings = hd(ExportVideoCodec::H265, ExportQuality::High);
    settings.encoder        = ExportEncoderBackend::Nvenc;
    auto result             = adaptToMachine(settings, caps);
    CHECK(result.backend == BackendAdaptation::SwitchedToAuto);
    CHECK(result.previousBackend == ExportEncoderBackend::Nvenc);
    CHECK(settings.encoder == ExportEncoderBackend::Auto);
    CHECK(std::string(backendAdaptationLangKey(result.backend)) == "adaptBackendAuto");

    caps.encoders.insert("hevc_nvenc");
    settings.encoder = ExportEncoderBackend::Nvenc;
    CHECK(!adaptToMachine(settings, caps).changed());
    CHECK(settings.encoder == ExportEncoderBackend::Nvenc);

    EncoderCapabilities none;
    settings.encoder = ExportEncoderBackend::Amf;
    CHECK(adaptToMachine(settings, none).backend == BackendAdaptation::SwitchedToSoftware);
    CHECK(settings.encoder == ExportEncoderBackend::Software);

    settings.encoder = ExportEncoderBackend::Auto;
    CHECK(adaptToMachine(settings, none).backend == BackendAdaptation::SwitchedToSoftware);

    ExportSettings alpha        = hd(ExportVideoCodec::H264, ExportQuality::High);
    alpha.transparentBackground = true;
    auto dropped                = adaptToMachine(alpha, softwareOnly());
    CHECK(dropped.alphaDropped && !alpha.transparentBackground && dropped.changed());

    ExportSettings keying;
    applyPreset(keying, builtInExportPresets()[2]);
    CHECK(!adaptToMachine(keying, softwareOnly()).changed());
    CHECK(keying.transparentBackground);
}

void testStoreRoundTrip() {
    auto const dir  = freshDir("roundtrip");
    auto const file = dir / "sub" / "export-presets.json";
    {
        ExportPresetStore store(file);
        CHECK(store.load());
        CHECK(store.presets().empty());
        ExportSettings settings = hd(ExportVideoCodec::H265, ExportQuality::Medium);
        settings.encoder        = ExportEncoderBackend::Nvenc;
        settings.audioCodec     = AudioCodec::Opus;
        settings.audioStereo    = false;
        settings.ssaa           = 2;
        settings.frameRate      = {30000, 1001};
        auto const& first       = store.add(capturePreset(settings, "Clip"));
        CHECK(first.name == "Clip" && first.id == "user.1");
        CHECK(store.add(capturePreset(settings, "Clip")).name == "Clip (2)");
        CHECK(store.add(capturePreset(settings, "Clip")).name == "Clip (3)");
        CHECK(store.rename("user.3", "Clip"));
        CHECK(store.find("user.3")->name == "Clip (3)");
        CHECK(store.rename("user.3", "Other"));
        CHECK(store.find("user.3")->name == "Other");
        CHECK(!store.rename("missing", "X"));
        auto const* copy = store.duplicate("user.1");
        CHECK(copy && copy->name == "Clip (3)" && copy->id == "user.4");
        auto const* gif = store.duplicate("builtin.gif", "GIF");
        CHECK(gif && !gif->builtIn && gif->container == ExportContainer::Gif && gif->name == "GIF");
        CHECK(store.remove("user.2"));
        CHECK(!store.remove("user.2"));
        store.recordThroughput(1000.0);
        store.recordThroughput(3000.0);
        store.recordSize("h264", 500, 1000);
        store.recordSize("h264", 1000, 1000);
        store.recordSize("vp9", 1000, 0);
        CHECK(store.save());
        CHECK(!std::filesystem::exists(file.string() + ".tmp"));
    }
    ExportPresetStore loaded(file);
    CHECK(loaded.load());
    CHECK(loaded.presets().size() == 4);
    auto const* clip = loaded.find("user.1");
    CHECK(clip != nullptr);
    if (clip) {
        CHECK(clip->videoCodec == ExportVideoCodec::H265 && clip->encoder == ExportEncoderBackend::Nvenc);
        CHECK(clip->quality == ExportQuality::Medium && clip->audioCodec == AudioCodec::Opus);
        CHECK(!clip->audioStereo && clip->ssaa == 2);
        CHECK(clip->frameRate.numerator == 30000 && clip->frameRate.denominator == 1001);
    }
    CHECK(loaded.stats().pixelsPerSecond && *loaded.stats().pixelsPerSecond == 2000.0);
    CHECK(loaded.stats().samples == 2);
    CHECK(loaded.stats().sizeCorrection.size() == 1);
    CHECK(sizeCorrection(loaded.stats(), "h264") == 0.75);
    CHECK(loaded.add(ExportPreset{}).id == "user.6");

    // Corrections saved against an older estimate model are dropped; the throughput stays.
    writeText(
        file,
        R"({"version":1,"presets":[],"stats":{"pixelsPerSecond":500,"samples":3,"sizeCorrection":{"prores":4.0}}})"
    );
    CHECK(loaded.load());
    CHECK(loaded.stats().sizeCorrection.empty());
    CHECK(loaded.stats().pixelsPerSecond && *loaded.stats().pixelsPerSecond == 500.0);
}

void testStoreCorruptAndTolerant() {
    auto const dir  = freshDir("corrupt");
    auto const file = dir / "export-presets.json";
    writeText(file, "{ not json");
    int               warnings = 0;
    ExportPresetStore store(file, [&](std::string const&) { ++warnings; });
    CHECK(!store.load());
    CHECK(store.presets().empty());
    CHECK(warnings == 1);
    CHECK(std::filesystem::exists(file.string() + ".bad"));

    writeText(
        file,
        R"({"version":1,"presets":[{"id":"user.7","name":"Odd","container":"avi","videoCodec":42,)"
        R"("encoder":"quantum","quality":"ultra","resolutionX":-5,"ssaa":99,"audioBitrateKbps":9000,)"
        R"("frameRateDenominator":0},{"name":"no id"},7],"stats":{"pixelsPerSecond":-1}})"
    );
    warnings = 0;
    CHECK(store.load());
    CHECK(warnings == 0);
    CHECK(store.presets().size() == 1);
    ExportPreset const defaults;
    auto const&        odd = store.presets().front();
    CHECK(odd.container == defaults.container && odd.videoCodec == defaults.videoCodec);
    CHECK(odd.encoder == defaults.encoder && odd.quality == defaults.quality);
    CHECK(odd.resolutionX == defaults.resolutionX && odd.ssaa == 1 && odd.audioBitrateKbps == 192);
    CHECK(odd.frameRate.denominator == 1);
    CHECK(!store.stats().pixelsPerSecond);
    CHECK(store.add(ExportPreset{}).id == "user.8");

    ExportPresetStore missing(dir / "none.json");
    CHECK(missing.load() && missing.presets().empty());
}

void testNormalize() {
    ExportSettings settings = hd(ExportVideoCodec::H265, ExportQuality::High);
    settings.audioCodec     = AudioCodec::Flac;
    settings.container      = ExportContainer::Mov;
    auto changes            = normalizeSettings(settings);
    CHECK(settings.videoCodec == ExportVideoCodec::H265 || settings.videoCodec == ExportVideoCodec::ProRes);
    CHECK(settings.audioCodec == AudioCodec::Aac);
    CHECK(listed(changes, NormalizeChange::AudioCodec));

    settings.container = ExportContainer::WebM;
    changes            = normalizeSettings(settings);
    CHECK(
        settings.videoCodec == defaultCodecForContainer(ExportContainer::WebM)
        || containerSupportsCodec(ExportContainer::WebM, settings.videoCodec)
    );
    CHECK(settings.audioCodec == AudioCodec::Opus);
    CHECK(listed(changes, NormalizeChange::VideoCodec) && listed(changes, NormalizeChange::AudioCodec));

    ExportSettings prores = hd(ExportVideoCodec::ProRes, ExportQuality::Lossless);
    prores.encoder        = ExportEncoderBackend::Nvenc;
    changes               = normalizeSettings(prores);
    CHECK(prores.encoder == ExportEncoderBackend::Auto && listed(changes, NormalizeChange::Backend));
    CHECK(prores.quality == ExportQuality::High && listed(changes, NormalizeChange::Quality));

    ExportSettings alpha        = hd(ExportVideoCodec::H264, ExportQuality::High);
    alpha.transparentBackground = true;
    changes                     = normalizeSettings(alpha);
    CHECK(!alpha.transparentBackground && listed(changes, NormalizeChange::TransparentBackground));

    ExportSettings png = hd(ExportVideoCodec::H264, ExportQuality::Lossless);
    png.container      = ExportContainer::PngSequence;
    changes            = normalizeSettings(png);
    CHECK(png.videoCodec == ExportVideoCodec::Png && png.format == ExportFormat::PngSequence);
    CHECK(!listed(changes, NormalizeChange::Quality));

    ExportSettings x264 = hd(ExportVideoCodec::H264, ExportQuality::Lossless);
    CHECK(normalizeSettings(x264).empty());
    auto caps = softwareOnly();
    caps.encoders.insert("h264_amf");
    x264.encoder = ExportEncoderBackend::Amf;
    changes      = normalizeSettings(x264, &caps);
    CHECK(x264.quality == ExportQuality::High && listed(changes, NormalizeChange::Quality));
    CHECK(std::string(normalizeChangeLangKey(NormalizeChange::Quality)) == "normalizeQuality");
}

void testEstimate() {
    auto h265 = hd(ExportVideoCodec::H265, ExportQuality::High);
    auto sw   = estimateOutputBytes(h265, 180, "libx265");
    CHECK(sw.low >= 0.15 * MB && sw.high <= 2 * MB && sw.low < sw.high);
    auto nv = estimateOutputBytes(h265, 180, "hevc_nvenc");
    CHECK(nv.low > sw.low && nv.high > sw.high);
    CHECK(nv.high <= 3 * MB);

    // A measured export: 240 frames of 1080p 60 through h264_nvenc at High came to 864,477 bytes with AAC 192.
    auto const     measured = hd(ExportVideoCodec::H264, ExportQuality::High);
    auto const     range    = estimateOutputBytes(measured, 240, "h264_nvenc");
    uint64_t const midpoint = estimateVideoMidpointBytes(measured, 240, "h264_nvenc") + 192'000 / 8 * 4;
    std::cout << "estimate 1080p60 h264_nvenc High 240 frames: " << range.low << "-" << range.high << " B, midpoint "
              << midpoint << " B (" << formatByteRange(range) << ")\n";
    CHECK(midpoint >= 1 * MB && midpoint <= 2 * MB);
    CHECK(range.low <= 864'477 && range.high >= 864'477);
    CHECK(range.high >= midpoint * 2 && range.low <= midpoint / 2);

    // The learned correction scales the video part only and stays within 0.25..4.
    ExportStats stats;
    CHECK(sizeCorrection(stats, "h264") == 1.0);
    auto const plain = estimateOutputBytes(measured, 240, "h264_nvenc", &stats);
    CHECK(plain.low == range.low && plain.high == range.high);
    stats.sizeCorrection["h264"] = 0.5;
    auto const halved            = estimateOutputBytes(measured, 240, "h264_nvenc", &stats);
    CHECK(halved.high < range.high && halved.high > range.high / 2);
    CHECK(estimateOutputBytes(h265, 180, "libx265", &stats).high == sw.high);
    stats.sizeCorrection["h264"] = 100.0;
    CHECK(sizeCorrection(stats, "h264") == 4.0);
    CHECK(blendSizeCorrection(std::nullopt, 10.0) == 4.0);
    CHECK(blendSizeCorrection(std::nullopt, 0.01) == 0.25);
    CHECK(blendSizeCorrection(2.0, 1.0) == 1.5);
    CHECK(blendSizeCorrection(0.25, 0.0) == 0.25);

    uint64_t previous = 0;
    for (auto quality : {ExportQuality::Low, ExportQuality::Medium, ExportQuality::High, ExportQuality::Lossless}) {
        auto settings = hd(ExportVideoCodec::H264, quality);
        auto range    = estimateOutputBytes(settings, 600, "libx264");
        CHECK(range.high > previous);
        previous = range.high;
    }

    auto small        = hd(ExportVideoCodec::H264, ExportQuality::High);
    small.resolutionX = 1280;
    small.resolutionY = 720;
    auto large        = small;
    large.resolutionX = 3840;
    large.resolutionY = 2160;
    auto mid          = hd(ExportVideoCodec::H264, ExportQuality::High);
    CHECK(estimateOutputBytes(small, 600, "").high < estimateOutputBytes(mid, 600, "").high);
    CHECK(estimateOutputBytes(mid, 600, "").high < estimateOutputBytes(large, 600, "").high);
    CHECK(estimateOutputBytes(mid, 600, "").high < estimateOutputBytes(mid, 1200, "").high);
    CHECK(estimateOutputBytes(h265, 600, "").high < estimateOutputBytes(mid, 600, "").high);

    auto prores  = hd(ExportVideoCodec::ProRes, ExportQuality::High);
    prores.audio = false;
    auto hq      = estimateOutputBytes(prores, 60, "prores_ks");
    // 424 Mb/s for one second.
    CHECK(hq.low <= 53'000'000 && hq.high >= 53'000'000);
    // A measured export: 180 frames of 1080p 60 in ProRes 422 HQ (yuv422p10le) came to 159.1 MB.
    auto const     measuredHq = estimateOutputBytes(prores, 180, "prores_ks");
    uint64_t const midHq      = estimateVideoMidpointBytes(prores, 180, "prores_ks");
    std::cout << "estimate 1080p60 prores 422 hq 180 frames: " << measuredHq.low << "-" << measuredHq.high
              << " B, midpoint " << midHq << " B (" << formatByteRange(measuredHq) << ")\n";
    CHECK(measuredHq.low <= 159'100'000 && measuredHq.high >= 159'100'000);
    CHECK(midHq >= 155'000'000 && midHq <= 163'000'000);
    // A correction learned for 4444 with alpha leaves 422 HQ alone.
    CHECK(sizeCorrectionKey(prores) == "prores-hq");
    ExportStats alphaOnly;
    alphaOnly.sizeCorrection["prores-alpha"] = 4.0;
    CHECK(estimateOutputBytes(prores, 180, "prores_ks", &alphaOnly).high == measuredHq.high);
    prores.transparentBackground = true;
    auto alpha                   = estimateOutputBytes(prores, 60, "prores_ks");
    CHECK(alpha.low <= 196'625'000 && alpha.high >= 196'625'000);
    CHECK(sizeCorrectionKey(prores) == "prores-alpha");
    CHECK(hq.high < alpha.high);

    // A measured export: 90 frames of 1080p 60 in ProRes 4444 with alpha came to 294,966,702 bytes.
    auto const     measured4444 = estimateOutputBytes(prores, 90, "prores_ks");
    uint64_t const mid4444      = estimateVideoMidpointBytes(prores, 90, "prores_ks");
    std::cout << "estimate 1080p60 prores 4444 alpha 90 frames: " << measured4444.low << "-" << measured4444.high
              << " B, midpoint " << mid4444 << " B (" << formatByteRange(measured4444) << ")\n";
    CHECK(measured4444.low <= 294'966'702 && measured4444.high >= 294'966'702);
    CHECK(mid4444 >= 292'000'000 && mid4444 <= 298'000'000);

    auto png      = hd(ExportVideoCodec::Png, ExportQuality::High);
    png.container = ExportContainer::PngSequence;
    png.audio     = false;
    auto const opaquePng = estimateVideoMidpointBytes(png, 90, "png");
    // A measured export: 90 frames of 1080p RGBA PNG (SSAA 2x) came to 99.3 MB.
    png.transparentBackground = true;
    auto const     pngRange   = estimateOutputBytes(png, 90, "png");
    uint64_t const pngMid     = estimateVideoMidpointBytes(png, 90, "png");
    std::cout << "estimate 1080p png rgba 90 frames: " << pngRange.low << "-" << pngRange.high << " B, midpoint "
              << pngMid << " B (" << formatByteRange(pngRange) << ")\n";
    CHECK(pngRange.low <= 99'300'000 && pngRange.high >= 99'300'000);
    CHECK(pngMid >= 97'000'000 && pngMid <= 102'000'000);
    // The keyed sky of a transparent export compresses to almost nothing, so opaque frames are the larger ones.
    CHECK(opaquePng > pngMid * 7 / 5);
    // A measured export: 180 frames of opaque 1080p RGB PNG came to 306.2 MB.
    png.transparentBackground = false;
    auto const     rgbRange   = estimateOutputBytes(png, 180, "png");
    uint64_t const rgbMid     = estimateVideoMidpointBytes(png, 180, "png");
    std::cout << "estimate 1080p png rgb 180 frames: " << rgbRange.low << "-" << rgbRange.high << " B, midpoint "
              << rgbMid << " B (" << formatByteRange(rgbRange) << ")\n";
    CHECK(rgbRange.low <= 306'200'000 && rgbRange.high >= 306'200'000);
    CHECK(rgbMid >= 300'000'000 && rgbMid <= 315'000'000);

    ExportSettings gif;
    applyPreset(gif, builtInExportPresets()[3]);
    auto gifRange = estimateOutputBytes(gif, 90, "gif");
    CHECK(gifRange.low > 0 && gifRange.low < gifRange.high && gifRange.high < 40 * MB);

    auto silent     = h265;
    silent.audio    = false;
    auto flac       = h265;
    flac.audioCodec = AudioCodec::Flac;
    auto const base = estimateOutputBytes(silent, 600, "libx265").low;
    // 10 s of 192 kb/s AAC and of ~900 kb/s FLAC, give or take rounding.
    CHECK(estimateOutputBytes(h265, 600, "libx265").low - base - 240'000 + 1 <= 2);
    CHECK(estimateOutputBytes(flac, 600, "libx265").low - base - 1'125'000 + 1 <= 2);
    CHECK(estimateOutputBytes(h265, 0, "libx265").high == 0);

    CHECK(formatBytes(8 * 1024 * 1024) == "8 MB");
    CHECK(formatBytes(1288490189) == "1.2 GB");
    CHECK(formatBytes(512) == "512 B");
    CHECK(formatByteRange({static_cast<uint64_t>(5.5 * MB), static_cast<uint64_t>(9 * MB)}) == "5.5-9 MB");
}

void testDuration() {
    auto        settings = hd(ExportVideoCodec::H264, ExportQuality::High);
    ExportStats stats;
    CHECK(!estimateDurationSeconds(settings, 600, stats));
    settings.warmupFrames = 0;
    settings.ssaa         = 2;
    CHECK(exportWorkPixels(settings, 10) == 1920ull * 1080 * 4 * 10);
    settings.extraRenders = 1;
    settings.warmupFrames = 5;
    CHECK(exportWorkPixels(settings, 10) == 1920ull * 1080 * 4 * 25);
    stats.pixelsPerSecond = 1920.0 * 1080 * 4 * 25 / 2.0;
    auto seconds          = estimateDurationSeconds(settings, 10, stats);
    CHECK(seconds && *seconds == 2.0);
}

void testNaming() {
    using namespace std::chrono;
    year_month_day const date{year{2026}, month{11}, day{24}};
    CHECK(buildDefaultExportName("风扇", date, "场景 1") == "风扇 2026-11-24 场景 1");
    CHECK(buildDefaultExportName("", date, "") == "2026-11-24");
    CHECK(buildDefaultExportName("a/b:c", date, "") == "abc 2026-11-24");

    CHECK(sanitizeFileName("a<b>c:d\"e/f\\g|h?i*j") == "abcdefghij");
    CHECK(sanitizeFileName("tab\there\x01") == "tabhere");
    CHECK(sanitizeFileName("  name. . ") == "name");
    CHECK(sanitizeFileName("...") == "replay-export");
    CHECK(sanitizeFileName("") == "replay-export");
    CHECK(sanitizeFileName("CON") == "_CON");
    CHECK(sanitizeFileName("con.txt") == "_con.txt");
    CHECK(sanitizeFileName("Com7") == "_Com7");
    CHECK(sanitizeFileName("LPT9") == "_LPT9");
    CHECK(sanitizeFileName("COM0") == "COM0");
    CHECK(sanitizeFileName("CONSOLE") == "CONSOLE");
    CHECK(sanitizeFileName("NUL ") == "_NUL");

    std::string longName;
    for (int i = 0; i < 60; ++i) longName += "风";
    auto const capped = sanitizeFileName(longName);
    CHECK(capped.size() <= MaxExportFileNameBytes && capped.size() % 3 == 0 && capped.size() >= 117);

    auto const dir = freshDir("naming");
    CHECK(uniqueOutputName(dir, "clip", ExportContainer::Mp4) == "clip");
    writeText(dir / "clip.mp4", "x");
    CHECK(uniqueOutputName(dir, "clip", ExportContainer::Mp4) == "clip (2)");
    writeText(dir / "clip (2).mp4", "x");
    CHECK(uniqueOutputName(dir, "clip", ExportContainer::Mp4) == "clip (3)");
    CHECK(uniqueOutputName(dir, "clip", ExportContainer::Mov) == "clip");
    CHECK(uniqueOutputName(dir, "clip", ExportContainer::PngSequence) == "clip");
    std::filesystem::create_directories(dir / "frames");
    CHECK(uniqueOutputName(dir, "frames", ExportContainer::PngSequence) == "frames (2)");
    writeText(dir / utf8Path("风扇.mp4"), "x");
    CHECK(uniqueOutputName(dir, "风扇", ExportContainer::Mp4) == "风扇 (2)");
    // A PNG sequence's kept audio sidecar holds its name for every later export.
    std::filesystem::create_directories(dir / "scene");
    writeText(dir / "scene.audio.wav", "x");
    CHECK(uniqueOutputName(dir, "scene", ExportContainer::WebM) == "scene (2)");
    writeText(dir / "mix.wav", "x");
    CHECK(uniqueOutputName(dir, "mix", ExportContainer::Mp4) == "mix (2)");

    ExportSettings capture;
    capture.outputName = "scene";
    capture.container  = ExportContainer::WebM;
    CHECK(audioCaptureFileName(capture) == "scene.audio.tmp.wav");
    capture.outputName = "../bad/name:1?.mp4";
    CHECK(audioCaptureFileName(capture) == "..badname1.audio.tmp.wav");
    capture.outputName = "  ...  ";
    CHECK(audioCaptureFileName(capture) == "replay-export.audio.tmp.wav");
    capture.outputName = "CON";
    CHECK(audioCaptureFileName(capture) == "_CON.audio.tmp.wav");
    capture.outputName = "scene";
    capture.container  = ExportContainer::PngSequence;
    capture.format    = ExportFormat::PngSequence;
    CHECK(audioCaptureFileName(capture) == "scene.audio.wav");
    capture.container = ExportContainer::Gif;
    capture.format    = ExportFormat::Mp4Video;
    CHECK(audioCaptureFileName(capture) == "scene.audio.wav");
}

void testSummary() {
    auto settings = hd(ExportVideoCodec::H265, ExportQuality::High);
    CHECK(exportSummary(settings, "hevc_nvenc") == "1080p 60 FPS \u00b7 H.265 \u00b7 NVENC");
    CHECK(exportSummary(settings, "libx265") == "1080p 60 FPS \u00b7 H.265");
    CHECK(exportSummary(settings, "libx265", "Software") == "1080p 60 FPS \u00b7 H.265 \u00b7 Software");
    CHECK(exportSummary(settings, "") == "1080p 60 FPS \u00b7 H.265");
    settings.resolutionX = 3840;
    settings.resolutionY = 2160;
    settings.frameRate   = {30000, 1001};
    CHECK(exportSummary(settings, "h264_amf").starts_with("4K 29.97 FPS"));
    CHECK(resolutionLabel(2560, 1440) == "1440p");
    CHECK(resolutionLabel(1280, 720) == "720p");
    CHECK(resolutionLabel(1000, 1000) == "1000\u00d71000");
    CHECK(std::string(codecDisplayName(ExportVideoCodec::ProRes)) == "ProRes");
}

} // namespace

void runExportPresetTests() {
    testBuiltInsAndApply();
    testMachineAdaptation();
    testStoreRoundTrip();
    testStoreCorruptAndTolerant();
    testNormalize();
    testEstimate();
    testDuration();
    testNaming();
    testSummary();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " export preset test(s) failed\n";
        std::exit(1);
    }
}
