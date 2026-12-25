#include "playback/audio/ExportAudioWav.h"
#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/WavDecode.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/models/Track.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback {
namespace {

using audio::exportcap::WavWriter;
using audio::external::AudioLoadState;
using audio::external::DecodedAudioAsset;
using audio::external::mixExternalAudioForExportWithLoader;
using exporting::CompiledExportPlan;
using exporting::CompiledExportSegment;
using exporting::findAvailableExportPath;
using state::editing::model::AudioClip;
using state::editing::model::AudioTrack;
using testing::ScopedTempDir;

[[nodiscard]] std::vector<uint8_t> readAllBytes(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return {};
    auto const size = in.tellg();
    if (size <= 0) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(bytes.data()), size);
    return bytes;
}

[[nodiscard]] uint16_t readU16Le(std::vector<uint8_t> const& bytes, size_t offset) {
    uint16_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

[[nodiscard]] uint32_t readU32Le(std::vector<uint8_t> const& bytes, size_t offset) {
    uint32_t value = 0;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

[[nodiscard]] float readF32Le(std::vector<uint8_t> const& bytes, size_t offset) {
    float value = 0.0f;
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

[[nodiscard]] bool hasTag(std::vector<uint8_t> const& bytes, size_t offset, char const* tag) {
    return bytes.size() >= offset + 4 && std::memcmp(bytes.data() + offset, tag, 4) == 0;
}

[[nodiscard]] std::shared_ptr<DecodedAudioAsset const>
makeConstantAsset(std::string path, size_t frames, float left, float right) {
    auto asset             = std::make_shared<DecodedAudioAsset>();
    asset->state           = AudioLoadState::Ready;
    asset->filePath        = std::move(path);
    asset->durationSeconds = static_cast<double>(frames) / static_cast<double>(DecodedAudioAsset::SampleRate);
    asset->pcmInterleaved.resize(frames * DecodedAudioAsset::Channels);
    for (size_t i = 0; i < frames; ++i) {
        asset->pcmInterleaved[i * 2]     = left;
        asset->pcmInterleaved[i * 2 + 1] = right;
    }
    return asset;
}

TEST(AudioExportWavTest, WritesValidFloat32StereoAndMonoWavHeaders) {
    ScopedTempDir const tempDir("audio_wav_headers");

    auto const stereoPath = tempDir.child("stereo.wav");
    {
        WavWriter writer;
        ASSERT_TRUE(writer.open(stereoPath, 2));
        std::vector<float> const samples = {0.25f, -0.25f, 0.5f, -0.5f};
        ASSERT_TRUE(writer.append(samples.data(), samples.size()));
        ASSERT_TRUE(writer.padTo(5));
        ASSERT_TRUE(writer.finalize());
        EXPECT_TRUE(writer.finalize());
        EXPECT_EQ(writer.channels(), uint16_t{2});
        EXPECT_EQ(writer.samplesPerChannel(), uint64_t{5});
    }

    auto const stereoBytes = readAllBytes(stereoPath);
    ASSERT_EQ(stereoBytes.size(), size_t{44 + 5 * 2 * 4});
    EXPECT_TRUE(hasTag(stereoBytes, 0, "RIFF"));
    EXPECT_EQ(readU32Le(stereoBytes, 4), uint32_t{36 + 40});
    EXPECT_TRUE(hasTag(stereoBytes, 8, "WAVE"));
    EXPECT_TRUE(hasTag(stereoBytes, 12, "fmt "));
    EXPECT_EQ(readU32Le(stereoBytes, 16), uint32_t{16});
    EXPECT_EQ(readU16Le(stereoBytes, 20), uint16_t{3});
    EXPECT_EQ(readU16Le(stereoBytes, 22), uint16_t{2});
    EXPECT_EQ(readU32Le(stereoBytes, 24), uint32_t{48000});
    EXPECT_EQ(readU32Le(stereoBytes, 28), uint32_t{48000 * 2 * 4});
    EXPECT_EQ(readU16Le(stereoBytes, 32), uint16_t{8});
    EXPECT_EQ(readU16Le(stereoBytes, 34), uint16_t{32});
    EXPECT_TRUE(hasTag(stereoBytes, 36, "data"));
    EXPECT_EQ(readU32Le(stereoBytes, 40), uint32_t{40});

    EXPECT_NEAR(readF32Le(stereoBytes, 44), 0.25f, 1e-6f);
    EXPECT_NEAR(readF32Le(stereoBytes, 48), -0.25f, 1e-6f);
    EXPECT_NEAR(readF32Le(stereoBytes, 52), 0.5f, 1e-6f);
    EXPECT_NEAR(readF32Le(stereoBytes, 56), -0.5f, 1e-6f);
    for (size_t i = 4; i < 10; ++i) {
        EXPECT_NEAR(readF32Le(stereoBytes, 44 + i * sizeof(float)), 0.0f, 1e-6f);
    }

    auto const monoPath = tempDir.child("mono.wav");
    {
        WavWriter writer;
        ASSERT_TRUE(writer.open(monoPath, 1));
        std::vector<float> const samples = {-0.75f, 0.125f};
        ASSERT_TRUE(writer.append(samples.data(), samples.size()));
        ASSERT_TRUE(writer.padTo(4));
        ASSERT_TRUE(writer.finalize());
        EXPECT_EQ(writer.channels(), uint16_t{1});
        EXPECT_EQ(writer.samplesPerChannel(), uint64_t{4});
    }

    auto const monoBytes = readAllBytes(monoPath);
    ASSERT_EQ(monoBytes.size(), size_t{44 + 4 * 1 * 4});
    EXPECT_TRUE(hasTag(monoBytes, 0, "RIFF"));
    EXPECT_EQ(readU32Le(monoBytes, 4), uint32_t{36 + 16});
    EXPECT_TRUE(hasTag(monoBytes, 8, "WAVE"));
    EXPECT_TRUE(hasTag(monoBytes, 12, "fmt "));
    EXPECT_EQ(readU16Le(monoBytes, 20), uint16_t{3});
    EXPECT_EQ(readU16Le(monoBytes, 22), uint16_t{1});
    EXPECT_EQ(readU32Le(monoBytes, 24), uint32_t{48000});
    EXPECT_EQ(readU32Le(monoBytes, 28), uint32_t{48000 * 4});
    EXPECT_EQ(readU16Le(monoBytes, 32), uint16_t{4});
    EXPECT_EQ(readU16Le(monoBytes, 34), uint16_t{32});
    EXPECT_TRUE(hasTag(monoBytes, 36, "data"));
    EXPECT_EQ(readU32Le(monoBytes, 40), uint32_t{16});

    EXPECT_NEAR(readF32Le(monoBytes, 44), -0.75f, 1e-6f);
    EXPECT_NEAR(readF32Le(monoBytes, 48), 0.125f, 1e-6f);
    EXPECT_NEAR(readF32Le(monoBytes, 52), 0.0f, 1e-6f);
    EXPECT_NEAR(readF32Le(monoBytes, 56), 0.0f, 1e-6f);
}

TEST(AudioExportWavTest, InvalidAppendAndPaddingOverflowKeepFailureAndFrameCount) {
    ScopedTempDir const tempDir("audio_write_failure");
    float const         frame[] = {0.25f, -0.25f};
    for (bool overflow : {false, true}) {
        WavWriter writer;
        ASSERT_TRUE(writer.open(tempDir.child(overflow ? "overflow.wav" : "partial_frame.wav"), 2));
        ASSERT_TRUE(writer.append(frame, 2));
        if (overflow) {
            EXPECT_FALSE(writer.padTo(UINT64_MAX));
        } else {
            EXPECT_FALSE(writer.append(frame, 1));
        }
        EXPECT_TRUE(writer.failed());
        EXPECT_FALSE(writer.append(frame, 2));
        EXPECT_FALSE(writer.padTo(2));
        EXPECT_FALSE(writer.finalize());
        EXPECT_FALSE(writer.finalize());
        EXPECT_EQ(writer.samplesPerChannel(), uint64_t{1});
    }
}

[[nodiscard]] CompiledExportPlan oneSecondPlan() {
    CompiledExportPlan plan;
    plan.settings.frameRate   = {60, 1};
    plan.settings.audio       = true;
    plan.settings.audioStereo = true;
    plan.frameCount           = 60;
    CompiledExportSegment seg;
    seg.inTick               = 0;
    seg.outTick              = 20;
    seg.firstFrame           = 0;
    seg.frameCount           = 60;
    seg.replayStartNumerator = 0;
    seg.replayStepNumerator  = 1;
    seg.replayDenominator    = 3;
    plan.segments.push_back(seg);
    return plan;
}

TEST(AudioExportWavTest, MixesGameAndExternalTracksWithGainAndFades) {
    ScopedTempDir const tempDir("audio_mix");
    auto const          gameSidecarPath = tempDir.child("game_sidecar.wav");
    auto const          outputWavPath   = tempDir.child("mixed_out.wav");
    auto const          plan            = oneSecondPlan();

    WavWriter sidecarWriter;
    ASSERT_TRUE(sidecarWriter.open(gameSidecarPath, 2));
    std::vector<float> const samples(48000 * 2, 0.1f);
    ASSERT_TRUE(sidecarWriter.append(samples.data(), samples.size()));
    ASSERT_TRUE(sidecarWriter.finalize());

    AudioTrack activeTrack;
    activeTrack.id      = "track-1";
    activeTrack.enabled = true;
    activeTrack.muted   = false;
    activeTrack.volume  = 0.5f;
    AudioClip activeClip;
    activeClip.id              = "clip-1";
    activeClip.filePath        = "virtual://bgm.wav";
    activeClip.startTick       = 0;
    activeClip.durationSeconds = 0.5;
    activeClip.volume          = 0.5f;
    activeClip.muted           = false;
    activeTrack.clips.push_back(activeClip);

    AudioTrack mutedTrack;
    mutedTrack.id      = "track-2";
    mutedTrack.enabled = true;
    mutedTrack.muted   = true;
    mutedTrack.volume  = 1.0f;
    AudioClip mutedClip;
    mutedClip.id              = "clip-2";
    mutedClip.filePath        = "virtual://muted.wav";
    mutedClip.startTick       = 0;
    mutedClip.durationSeconds = 1.0;
    mutedClip.volume          = 1.0f;
    mutedClip.muted           = false;
    mutedTrack.clips.push_back(mutedClip);

    std::vector<AudioTrack> const tracks = {activeTrack, mutedTrack};

    auto const bgmAsset   = makeConstantAsset("virtual://bgm.wav", 48000, 0.4f, -0.4f);
    auto const mutedAsset = makeConstantAsset("virtual://muted.wav", 48000, 0.5f, 0.5f);

    auto const loader = [&](std::string const& path) -> std::shared_ptr<DecodedAudioAsset const> {
        if (path == "virtual://bgm.wav") return bgmAsset;
        if (path == "virtual://muted.wav") return mutedAsset;
        return nullptr;
    };

    ASSERT_TRUE(mixExternalAudioForExportWithLoader(plan, tracks, gameSidecarPath, outputWavPath, loader));

    auto const       mixedBytes        = readAllBytes(outputWavPath);
    constexpr size_t expectedFrames    = 48000;
    constexpr size_t expectedDataBytes = expectedFrames * 2 * sizeof(float);
    ASSERT_EQ(mixedBytes.size(), size_t{44 + expectedDataBytes});
    EXPECT_TRUE(hasTag(mixedBytes, 0, "RIFF"));
    EXPECT_TRUE(hasTag(mixedBytes, 8, "WAVE"));
    EXPECT_EQ(readU16Le(mixedBytes, 20), uint16_t{3});
    EXPECT_EQ(readU16Le(mixedBytes, 22), uint16_t{2});
    EXPECT_EQ(readU32Le(mixedBytes, 24), uint32_t{48000});
    EXPECT_EQ(readU32Le(mixedBytes, 40), static_cast<uint32_t>(expectedDataBytes));

    // Frame 0: game (0.1, 0.1) + bgm (0.4 * 0.25, -0.4 * 0.25) = (0.2, 0.0); muted track adds 0.
    EXPECT_NEAR(readF32Le(mixedBytes, 44), 0.2f, 1e-5f);
    EXPECT_NEAR(readF32Le(mixedBytes, 48), 0.0f, 1e-5f);

    // Frame 36000 (0.75s): after 0.5s bgm clip ends, only game audio (0.1, 0.1) remains.
    size_t const tailOffset = 44 + size_t{36000} * 2 * sizeof(float);
    EXPECT_NEAR(readF32Le(mixedBytes, tailOffset), 0.1f, 1e-5f);
    EXPECT_NEAR(readF32Le(mixedBytes, tailOffset + sizeof(float)), 0.1f, 1e-5f);
}

TEST(AudioExportWavTest, MissingOrTruncatedGameWavFailsWithoutOutput) {
    ScopedTempDir const tempDir("audio_bad_game");
    auto const          game   = tempDir.child("game.wav");
    auto const          output = tempDir.child("mixed.wav");
    auto const          plan   = oneSecondPlan();
    std::string         error;
    EXPECT_FALSE(mixExternalAudioForExportWithLoader(plan, {}, game, output, {}, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(std::filesystem::exists(output));

    WavWriter writer;
    ASSERT_TRUE(writer.open(game, 2));
    ASSERT_TRUE(writer.padTo(48000));
    ASSERT_TRUE(writer.finalize());
    std::filesystem::resize_file(game, 44 + 16 * 2 * sizeof(float));
    error.clear();
    EXPECT_FALSE(mixExternalAudioForExportWithLoader(plan, {}, game, output, {}, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(std::filesystem::exists(output));
}

TEST(AudioExportWavTest, TruncatedExternalPcmWavFailsWithoutPaddedMix) {
    ScopedTempDir const tempDir("audio_truncated_pcm");
    auto const          output = tempDir.child("mixed.wav");
    auto                plan   = oneSecondPlan();
    plan.settings.audio        = false;
    AudioTrack track;
    auto&      clip = track.clips.emplace_back();
    clip.filePath   = "external.wav";
    clip.startTick  = 15;

    // Two stereo PCM16 frames at 48 kHz. Keep the declared sizes when dropping the last frame.
    uint8_t const     pcm[] = {'R', 'I', 'F', 'F', 44, 0, 0,    0,    'W', 'A', 'V', 'E',  'f', 'm', 't', ' ', 16, 0,
                               0,   0,   1,   0,   2,  0, 0x80, 0xbb, 0,   0,   0,   0xee, 2,   0,   4,   0,   16, 0,
                               'd', 'a', 't', 'a', 8,  0, 0,    0,    0,   32,  0,   32,   0,   16,  0,   16};
    auto const        bytes = std::as_bytes(std::span{pcm});
    DecodedAudioAsset valid;
    ASSERT_EQ(audio::external::decodeWavBytes(bytes, valid).status, audio::external::WavDecodeStatus::Ok);
    int        loads  = 0;
    auto const loader = [&](std::string const&) {
        ++loads;
        auto       asset  = std::make_shared<DecodedAudioAsset>();
        auto const result = audio::external::decodeWavBytes(bytes.first(bytes.size() - 4), *asset);
        EXPECT_EQ(result.status, audio::external::WavDecodeStatus::Failed);
        asset->state =
            result.status == audio::external::WavDecodeStatus::Ok ? AudioLoadState::Ready : AudioLoadState::Failed;
        asset->errorMessage = result.errorMessage;
        return asset;
    };
    std::string error;
    EXPECT_FALSE(mixExternalAudioForExportWithLoader(plan, {track}, {}, output, loader, error));
    EXPECT_EQ(loads, 1);
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(std::filesystem::exists(output));
}

TEST(AudioExportWavTest, CorruptExternalClipFailsOnlyInRangeAndRemovesPartialMix) {
    ScopedTempDir const tempDir("audio_bad_clip");
    auto const          output = tempDir.child("mixed.wav");
    auto                plan   = oneSecondPlan();
    plan.settings.audio        = false;
    AudioTrack track;
    auto&      clip   = track.clips.emplace_back();
    clip.filePath     = "corrupt.wav";
    clip.startTick    = 15; // The first blocks have already been written when this clip starts.
    int        loads  = 0;
    auto const loader = [&](std::string const&) {
        ++loads;
        auto       asset     = std::make_shared<DecodedAudioAsset>();
        char const corrupt[] = "RIFFxxxxWAVE";
        auto const result    = audio::external::decodeWavBytes(std::as_bytes(std::span{corrupt}), *asset);
        EXPECT_EQ(result.status, audio::external::WavDecodeStatus::Failed);
        asset->state        = AudioLoadState::Failed;
        asset->errorMessage = result.errorMessage;
        return asset;
    };
    std::string error;
    EXPECT_FALSE(mixExternalAudioForExportWithLoader(plan, {track}, {}, output, loader, error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(loads, 1);
    EXPECT_FALSE(std::filesystem::exists(output));

    clip.startTick = 20; // Exclusive segment end.
    ASSERT_TRUE(mixExternalAudioForExportWithLoader(plan, {track}, {}, output, loader, error));
    EXPECT_TRUE(error.empty());
    EXPECT_EQ(loads, 1);
    EXPECT_EQ(std::filesystem::file_size(output), uint64_t{44 + 48000 * 2 * sizeof(float)});
}

TEST(AudioExportWavTest, StreamsNativeFloatGameWavAndKeepsExternalDecodeLimit) {
    ScopedTempDir const tempDir("audio_stream");
    auto const          game   = tempDir.child("game.wav");
    auto const          output = tempDir.child("mixed.wav");
    auto const          plan   = oneSecondPlan();
    WavWriter           writer;
    ASSERT_TRUE(writer.open(game, 2));
    ASSERT_TRUE(writer.padTo(47999));
    float const tail[] = {0.75f, -0.5f};
    ASSERT_TRUE(writer.append(tail, 2));
    ASSERT_TRUE(writer.finalize());

    // A 1 Hz clip exceeds the decoded frame limit with only a small input buffer.
    std::vector<float> const longClip(1801, 0.25f);
    int                      loads  = 0;
    auto const               loader = [&](std::string const&) {
        ++loads;
        auto asset = std::make_shared<DecodedAudioAsset>();
        auto err   = audio::external::normalizePcmToDecodedAsset(longClip, 1, 1, *asset);
        EXPECT_TRUE(err.has_value());
        EXPECT_TRUE(asset->pcmInterleaved.empty());
        if (err) {
            asset->state        = AudioLoadState::Failed;
            asset->errorMessage = *err;
        }
        return asset;
    };
    std::string error;
    ASSERT_TRUE(mixExternalAudioForExportWithLoader(plan, {}, game, output, loader, error));
    EXPECT_EQ(loads, 0);
    EXPECT_TRUE(readAllBytes(output) == readAllBytes(game));

    AudioTrack track;
    track.clips.emplace_back().filePath = "over_limit.wav";
    EXPECT_FALSE(mixExternalAudioForExportWithLoader(plan, {track}, game, tempDir.child("bad.wav"), loader, error));
    EXPECT_EQ(loads, 1);
    EXPECT_FALSE(error.empty());
}

TEST(AudioExportWavTest, ReservesDistinctScratchFilesWithoutReplacingExistingFiles) {
    ScopedTempDir const tempDir("audio_scratch");
    auto const          target = tempDir.child("export.mp4");
    auto const          legacy = tempDir.child("export.mux.mp4");
    std::ofstream(target, std::ios::binary) << "main";
    std::ofstream(legacy, std::ios::binary) << "keep";
    std::string error;
    auto const  first = exporting::reserveUniqueScratchPath(target, "mux", ".mp4", &error);
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(std::filesystem::is_regular_file(*first));
    std::ofstream(*first, std::ios::binary) << "busy";
    auto const second = exporting::reserveUniqueScratchPath(target, "mux", ".mp4", &error);
    ASSERT_TRUE(second.has_value());
    EXPECT_NE(*first, *second);
    EXPECT_TRUE(std::filesystem::is_regular_file(*second));
    EXPECT_TRUE(hasTag(readAllBytes(*first), 0, "busy"));
    EXPECT_TRUE(hasTag(readAllBytes(target), 0, "main"));
    EXPECT_TRUE(hasTag(readAllBytes(legacy), 0, "keep"));
}

TEST(AudioExportWavTest, FindsNextAvailableExportPathOnCollision) {
    ScopedTempDir const tempDir("export_path_collision");
    auto const          desired = tempDir.child("replay-export.mp4");

    EXPECT_EQ(findAvailableExportPath(desired), desired);

    {
        std::ofstream out(desired, std::ios::binary | std::ios::trunc);
        out << "occupied";
    }
    auto const firstCollision = findAvailableExportPath(desired);
    EXPECT_EQ(firstCollision, tempDir.child("replay-export (1).mp4"));

    {
        std::ofstream out(firstCollision, std::ios::binary | std::ios::trunc);
        out << "occupied";
    }
    auto const secondCollision = findAvailableExportPath(desired);
    EXPECT_EQ(secondCollision, tempDir.child("replay-export (2).mp4"));
}

} // namespace
} // namespace playback
