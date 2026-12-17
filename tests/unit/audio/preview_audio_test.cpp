#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/ports/GameAudioGainStage.h"
#include "playback/ports/PcmAudioOutput.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace playback::audio {
namespace {

class RecordingGainStage final : public ports::IGameAudioGainStage {
public:
    [[nodiscard]] bool apply(float gain, bool active) noexcept override {
        lastTargetGain       = gain;
        lastAllowStageChange = active;
        ++applyCount;
        return applyResult;
    }

    [[nodiscard]] bool reset() noexcept override {
        ++resetCount;
        return resetResult;
    }

    bool  applyResult{true};
    bool  resetResult{true};
    float lastTargetGain{0.0f};
    bool  lastAllowStageChange{false};
    int   applyCount{0};
    int   resetCount{0};
};

class FakePcmAudioOutput final : public ports::IPcmAudioOutput {
public:
    [[nodiscard]] bool isOpen() const noexcept override { return open_; }

    [[nodiscard]] bool open(ports::PcmAudioSpec const& spec) override {
        lastSpec = spec;
        open_    = true;
        ++openCount;
        return true;
    }

    void close() override {
        if (open_) {
            open_ = false;
            ++closeCount;
        }
    }

    void reset() override { ++resetCount; }

    void reclaimCompleted() override { ++reclaimCount; }

    [[nodiscard]] std::size_t inFlightCount() const noexcept override { return 0; }

    [[nodiscard]] std::size_t availableSlotCount() const noexcept override { return slots; }

    [[nodiscard]] bool submitBuffer(int16_t const*, std::size_t) override {
        ++submitCount;
        return true;
    }

    ports::PcmAudioSpec lastSpec{};
    std::size_t         slots{0};
    bool                open_{false};
    int                 openCount{0};
    int                 closeCount{0};
    int                 resetCount{0};
    int                 reclaimCount{0};
    int                 submitCount{0};
};

class ScopedPreviewAudioGuard {
public:
    explicit ScopedPreviewAudioGuard(ports::IGameAudioGainStage* stage)
    : prevStage_(ports::tryGameAudioGainStage()),
      prevExportActive_(exporting::isExportActivityActive()) {
        (void)exporting::setExportActivityActive(false);
        preview::resetState();
        ports::setGameAudioGainStage(stage);
    }

    ~ScopedPreviewAudioGuard() {
        preview::resetState();
        (void)exporting::setExportActivityActive(prevExportActive_);
        ports::setGameAudioGainStage(prevStage_);
    }

    ScopedPreviewAudioGuard(ScopedPreviewAudioGuard const&)            = delete;
    ScopedPreviewAudioGuard& operator=(ScopedPreviewAudioGuard const&) = delete;

private:
    ports::IGameAudioGainStage* prevStage_{nullptr};
    bool                        prevExportActive_{false};
};

class ScopedPcmAudioOutputGuard {
public:
    explicit ScopedPcmAudioOutputGuard(ports::IPcmAudioOutput* output) : prevOutput_(ports::tryPcmAudioOutput()) {
        external::shutdownPreview();
        external::shutdownAudioCache();
        ports::setPcmAudioOutput(output);
        external::startupAudioCache();
        external::startupPreview();
    }

    ~ScopedPcmAudioOutputGuard() {
        external::shutdownPreview();
        external::shutdownAudioCache();
        ports::setPcmAudioOutput(prevOutput_);
        external::startupAudioCache();
        external::startupPreview();
    }

    ScopedPcmAudioOutputGuard(ScopedPcmAudioOutputGuard const&)            = delete;
    ScopedPcmAudioOutputGuard& operator=(ScopedPcmAudioOutputGuard const&) = delete;

private:
    ports::IPcmAudioOutput* prevOutput_{nullptr};
};

state::editing::model::EditorStateExt makePlayableProject() {
    state::editing::model::EditorStateExt project{};
    project.totalTicks = 200;

    state::editing::model::AudioClip clip{};
    clip.id       = "clip-1";
    clip.name     = "bgm";
    clip.filePath = "in_memory_stub.wav";
    clip.volume   = 1.0f;
    clip.muted    = false;

    state::editing::model::AudioTrack track{};
    track.id      = "track-1";
    track.name    = "Music";
    track.enabled = true;
    track.muted   = false;
    track.volume  = 1.0f;
    track.clips.push_back(clip);

    project.audioTracks.push_back(track);
    return project;
}

TEST(PreviewAudioTest, GainOperationsReturnFalseWithoutRegisteredStage) {
    ScopedPreviewAudioGuard guard(nullptr);
    EXPECT_FALSE(ports::applyGameAudioGain(0.4f, true));
    EXPECT_FALSE(ports::resetGameAudioGain());
}

TEST(PreviewAudioTest, PreviewRetriesFailedGainUntilRegisteredStageRecovers) {
    testing::fakes::FakePlatformHost       host;
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    RecordingGainStage                     stage;
    ScopedPreviewAudioGuard                guard(&stage);
    preview::reset();
    preview::setVolume(0.4f);
    stage.applyResult = false;
    EXPECT_FALSE(ports::applyGameAudioGain(0.4f, true));
    EXPECT_EQ(stage.applyCount, 1);

    preview::update(true, false, false, false);
    EXPECT_EQ(stage.applyCount, 2);
    ASSERT_EQ(host.logs.size(), 1u);
    EXPECT_EQ(host.logs.front().first, ports::LogLevel::Warn);
    preview::update(true, false, false, false);
    EXPECT_EQ(stage.applyCount, 3);
    EXPECT_EQ(host.logs.size(), 1u);

    stage.applyResult = true;
    preview::update(true, false, false, false);
    EXPECT_EQ(stage.applyCount, 4);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 0.4f);
    EXPECT_TRUE(stage.lastAllowStageChange);
    EXPECT_EQ(host.logs.size(), 1u);

    // A successful update clears the warning latch for the next failure.
    stage.applyResult = false;
    preview::update(true, false, false, false);
    EXPECT_EQ(host.logs.size(), 2u);
    preview::reset();
}

TEST(PreviewAudioTest, PreviewRecoversWhenGainStageRegistersLate) {
    testing::fakes::FakePlatformHost       host;
    testing::fakes::ScopedFakePlatformHost scopedHost(host);
    RecordingGainStage                     stage;
    ScopedPreviewAudioGuard                guard(nullptr);
    preview::setVolume(0.4f);
    preview::update(true, true, false, false);
    EXPECT_TRUE(preview::shouldDropNewSounds());
    preview::reset();
    EXPECT_FALSE(preview::shouldDropNewSounds());
    preview::update(true, false, false, false);

    ports::setGameAudioGainStage(&stage);
    preview::update(true, false, false, false);
    EXPECT_EQ(stage.applyCount, 1);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 0.4f);
    EXPECT_TRUE(stage.lastAllowStageChange);
    preview::reset();
    EXPECT_EQ(stage.resetCount, 1);
}

TEST(PreviewAudioTest, UpdateComputesGainAndDropSoundsAcrossPlaybackStates) {
    RecordingGainStage      stage;
    ScopedPreviewAudioGuard guard(&stage);

    // Inactive replay -> unity gain, stage changes allowed, do not drop sounds.
    preview::update(/*replayActive=*/false, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 1.0f);
    EXPECT_TRUE(stage.lastAllowStageChange);
    EXPECT_FALSE(preview::shouldDropNewSounds());

    // Active playing with custom volume.
    preview::setVolume(0.4f);
    preview::update(/*replayActive=*/true, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 0.4f);
    EXPECT_TRUE(stage.lastAllowStageChange);
    EXPECT_FALSE(preview::shouldDropNewSounds());

    // Active paused with silentWhilePaused=true drops new sounds; toggling false stops dropping.
    preview::setSilentWhilePaused(true);
    preview::update(/*replayActive=*/true, /*replayPaused=*/true, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_TRUE(preview::shouldDropNewSounds());

    preview::setSilentWhilePaused(false);
    preview::update(/*replayActive=*/true, /*replayPaused=*/true, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FALSE(preview::shouldDropNewSounds());

    // Seeking with silentWhilePaused=true drops new sounds.
    preview::setSilentWhilePaused(true);
    preview::update(/*replayActive=*/true, /*replayPaused=*/false, /*replaySeeking=*/true, /*exporting=*/false);
    EXPECT_TRUE(preview::shouldDropNewSounds());

    // User mute and clip mute both force gain to 0.0f.
    preview::setMuted(true);
    preview::update(/*replayActive=*/true, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 0.0f);

    preview::setMuted(false);
    preview::setClipMuted(true);
    preview::update(/*replayActive=*/true, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 0.0f);
    preview::setClipMuted(false);

    // Exporting restores unity gain, disallows stage changes, and does not drop sounds.
    preview::update(/*replayActive=*/true, /*replayPaused=*/true, /*replaySeeking=*/true, /*exporting=*/true);
    EXPECT_FLOAT_EQ(stage.lastTargetGain, 1.0f);
    EXPECT_FALSE(stage.lastAllowStageChange);
    EXPECT_FALSE(preview::shouldDropNewSounds());

    // Active ExportActivity overrides shouldDropNewSounds() to false.
    preview::update(/*replayActive=*/true, /*replayPaused=*/true, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_TRUE(preview::shouldDropNewSounds());
    (void)exporting::setExportActivityActive(true);
    EXPECT_FALSE(preview::shouldDropNewSounds());
    (void)exporting::setExportActivityActive(false);
    EXPECT_TRUE(preview::shouldDropNewSounds());
}

TEST(PreviewAudioTest, ResetPreservesUserPrefsAndResetsGainStage) {
    RecordingGainStage      stage;
    ScopedPreviewAudioGuard guard(&stage);

    preview::setMuted(true);
    preview::setClipMuted(true);
    preview::setVolume(0.35f);
    preview::setSilentWhilePaused(false);
    preview::setShouldDropNewSounds(true);
    EXPECT_TRUE(preview::shouldDropNewSounds());

    preview::reset();
    EXPECT_FALSE(preview::isClipMuted());
    EXPECT_FALSE(preview::shouldDropNewSounds());
    EXPECT_EQ(stage.resetCount, 1);
    EXPECT_TRUE(preview::isMuted());
    EXPECT_FLOAT_EQ(preview::volume(), 0.35f);
    EXPECT_FALSE(preview::isSilentWhilePaused());

    preview::resetState();
    EXPECT_FALSE(preview::isMuted());
    EXPECT_FALSE(preview::isClipMuted());
    EXPECT_FLOAT_EQ(preview::volume(), 1.0f);
    EXPECT_TRUE(preview::isSilentWhilePaused());
    EXPECT_FALSE(preview::shouldDropNewSounds());
}

TEST(PreviewAudioTest, ExternalPreviewSkipsOpenWithoutPortOrPlayableTracks) {
    auto const playableProject = makePlayableProject();

    {
        ScopedPcmAudioOutputGuard noPortGuard(nullptr);
        EXPECT_FALSE(ports::hasPcmAudioOutput());
        external::updatePreview(
            playableProject,
            /*replayTick=*/0.0L,
            /*playing=*/true,
            /*seeking=*/false,
            /*exporting=*/false,
            /*masterVolume=*/1.0f,
            /*masterMuted=*/false
        );
        external::stopPreview();
        external::shutdownPreview();
    }

    FakePcmAudioOutput        fakeOutput;
    ScopedPcmAudioOutputGuard outputGuard(&fakeOutput);

    state::editing::model::EditorStateExt emptyProject{};
    emptyProject.totalTicks = 200;

    external::updatePreview(emptyProject, 0.0L, true, false, false, 1.0f, false);
    external::updatePreview(playableProject, 0.0L, /*playing=*/false, false, false, 1.0f, false);
    external::updatePreview(playableProject, 0.0L, true, /*seeking=*/true, false, 1.0f, false);
    external::updatePreview(playableProject, 0.0L, true, false, /*exporting=*/true, 1.0f, false);
    external::updatePreview(playableProject, 0.0L, true, false, false, 1.0f, /*masterMuted=*/true);

    EXPECT_EQ(fakeOutput.openCount, 0);
    EXPECT_FALSE(fakeOutput.isOpen());
    EXPECT_EQ(fakeOutput.resetCount, 0);
    EXPECT_EQ(fakeOutput.closeCount, 0);

    // Playable active state opens the output and anchors the stream without touching disk.
    external::updatePreview(playableProject, 20.0L, true, false, false, 1.0f, false);
    EXPECT_EQ(fakeOutput.openCount, 1);
    EXPECT_TRUE(fakeOutput.isOpen());
    EXPECT_EQ(fakeOutput.resetCount, 1);
    EXPECT_EQ(fakeOutput.submitCount, 0);

    external::stopPreview();
    EXPECT_EQ(fakeOutput.resetCount, 2);
    EXPECT_TRUE(fakeOutput.isOpen());
    EXPECT_EQ(fakeOutput.closeCount, 0);

    external::shutdownPreview();
    EXPECT_EQ(fakeOutput.closeCount, 1);
    EXPECT_FALSE(fakeOutput.isOpen());
}

TEST(PreviewAudioTest, CacheRejectsUncachedRequestsUntilExplicitRestart) {
    ScopedPcmAudioOutputGuard guard(nullptr);
    constexpr char            path[] = "missing_cache_stub.ogg";
    external::shutdownAudioCache();
    auto rejected = external::getOrRequestAudioAsset(path);
    ASSERT_TRUE(rejected && rejected->state == external::AudioLoadState::Failed);
    std::weak_ptr<external::DecodedAudioAsset const> weak = rejected;
    rejected.reset();
    EXPECT_TRUE(weak.expired());

    external::startupAudioCache();
    auto const pending = external::getOrRequestAudioAsset(path);
    ASSERT_TRUE(pending && pending->state == external::AudioLoadState::Pending);
}

TEST(PreviewAudioTest, PreviewRequiresExplicitRestartAfterShutdown) {
    FakePcmAudioOutput        output;
    ScopedPcmAudioOutputGuard guard(&output);
    auto const                project = makePlayableProject();
    auto                      update = [&] { external::updatePreview(project, 0.0L, true, false, false, 1.0f, false); };

    update();
    ASSERT_TRUE(output.isOpen());
    external::shutdownPreview();
    output.slots = 1;
    update();
    EXPECT_FALSE(output.isOpen());
    EXPECT_EQ(output.openCount, 1);
    EXPECT_EQ(output.submitCount, 0);
    auto const pending = external::getOrRequestAudioAsset(project.audioTracks.front().clips.front().filePath);
    ASSERT_TRUE(pending && pending->state == external::AudioLoadState::Pending);
    external::startupPreview();
    update();
    EXPECT_TRUE(output.isOpen());
    EXPECT_EQ(output.openCount, 2);
    EXPECT_EQ(output.resetCount, 2);
    EXPECT_EQ(output.submitCount, 1);
}

} // namespace
} // namespace playback::audio
