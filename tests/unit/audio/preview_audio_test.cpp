#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioPreview.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/audio/PcmAudioOutput.h"
#include "playback/game/Audio.h"
#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace playback::audio {
namespace {

struct OutputTrace {
    bool opened{};
    std::size_t slots{};
    int openCount{}, closeCount{}, resetCount{}, submitCount{};
    bool isOpen() const { return opened; }
};
OutputTrace* outputTrace{};
} // namespace

// The unit target links this device implementation in place of a platform audio driver.
struct PcmAudioOutput::Impl {
    bool opened{};
};
PcmAudioOutput::PcmAudioOutput() : mImpl(std::make_unique<Impl>()) {}
PcmAudioOutput::~PcmAudioOutput() = default;
bool PcmAudioOutput::isOpen() const noexcept { return mImpl->opened; }
bool PcmAudioOutput::open(PcmAudioSpec const& spec) {
    if (!outputTrace) return false;
    EXPECT_EQ(spec.sampleRate, 48000u);
    EXPECT_EQ(spec.channels, 2u);
    EXPECT_EQ(spec.bitsPerSample, 16u);
    ++outputTrace->openCount;
    outputTrace->opened = mImpl->opened = true;
    return true;
}
void PcmAudioOutput::close() {
    mImpl->opened = false;
    if (!outputTrace) return;
    ++outputTrace->closeCount;
    outputTrace->opened = false;
}
void PcmAudioOutput::reset() { if (outputTrace) ++outputTrace->resetCount; }
void PcmAudioOutput::reclaimCompleted() {}
std::size_t PcmAudioOutput::inFlightCount() const noexcept { return 0; }
std::size_t PcmAudioOutput::availableSlotCount() const noexcept { return outputTrace ? outputTrace->slots : 0; }
bool PcmAudioOutput::submitBuffer(int16_t const* samples, std::size_t count) {
    if (!outputTrace || !isOpen() || !samples || !count) return false;
    ++outputTrace->submitCount;
    return true;
}

namespace {

class ScopedPreviewAudioGuard {
public:
    game::Context& ctx = game::activeContext();
    ScopedPreviewAudioGuard() : prevExportActive_(exporting::isExportActivityActive()) {
        (void)exporting::setExportActivityActive(false);
        game::fake::reset(ctx);
        preview::resetState();
        (void)preview::reset();
        game::fake::clearTrace(ctx);
    }

    auto gain() const { return game::fake::activeMasterGain(ctx); }
    auto logs() const { return game::fake::logMessages(ctx); }
    auto gainCalls() const { return std::ranges::count(game::fake::traceSnapshot(ctx), "setMasterGain"); }
    void failGain() const { game::fake::failNextCall(ctx, "setMasterGain", game::ErrorCode::Unavailable); }

    ~ScopedPreviewAudioGuard() {
        preview::resetState();
        (void)exporting::setExportActivityActive(prevExportActive_);
        game::fake::reset(ctx);
    }

    ScopedPreviewAudioGuard(ScopedPreviewAudioGuard const&)            = delete;
    ScopedPreviewAudioGuard& operator=(ScopedPreviewAudioGuard const&) = delete;

private:
    bool                        prevExportActive_{false};
};

class ScopedPcmAudioOutputGuard {
public:
    explicit ScopedPcmAudioOutputGuard(OutputTrace* output) : prevOutput_(outputTrace) {
        external::shutdownPreview();
        external::shutdownAudioCache();
        outputTrace = output;
        external::startupAudioCache();
        external::startupPreview();
    }

    ~ScopedPcmAudioOutputGuard() {
        external::shutdownPreview();
        external::shutdownAudioCache();
        outputTrace = prevOutput_;
        external::startupAudioCache();
        external::startupPreview();
    }

    ScopedPcmAudioOutputGuard(ScopedPcmAudioOutputGuard const&)            = delete;
    ScopedPcmAudioOutputGuard& operator=(ScopedPcmAudioOutputGuard const&) = delete;

private:
    OutputTrace* prevOutput_{};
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

TEST(PreviewAudioTest, GainOperationsFailWhenUnavailable) {
    ScopedPreviewAudioGuard guard;
    guard.failGain();
    EXPECT_FALSE(game::isOk(game::audio::setMasterGain(guard.ctx, 0.4f)));
    guard.failGain();
    EXPECT_FALSE(preview::reset());
    auto const logs = guard.logs();
    ASSERT_EQ(logs.size(), 1u);
    EXPECT_EQ(logs.front(), "Preview audio: gain stage reset incomplete; retry before teardown");
    EXPECT_TRUE(preview::reset());
    EXPECT_EQ(guard.logs().size(), 1u);
}

TEST(PreviewAudioTest, PreviewRetriesFailedGainUntilStageRecovers) {
    ScopedPreviewAudioGuard guard;
    preview::setVolume(0.4f);
    guard.failGain();
    EXPECT_FALSE(game::isOk(game::audio::setMasterGain(guard.ctx, 0.4f)));
    EXPECT_EQ(guard.gainCalls(), 1);
    for (int calls : {2, 3}) {
        guard.failGain();
        preview::update(true, false, false, false);
        EXPECT_EQ(guard.gainCalls(), calls);
        EXPECT_FALSE(guard.gain().has_value());
        auto const logs = guard.logs();
        ASSERT_EQ(logs.size(), 1u);
        EXPECT_EQ(logs.front(), "Preview audio: game gain stage unavailable; gain changes not applied");
    }
    preview::update(true, false, false, false);
    EXPECT_EQ(guard.gainCalls(), 4);
    ASSERT_TRUE(guard.gain().has_value());
    EXPECT_FLOAT_EQ(guard.gain().value(), 0.4f);
    EXPECT_EQ(guard.logs().size(), 1u);
    guard.failGain();
    preview::update(true, false, false, false);
    EXPECT_EQ(guard.logs().size(), 2u);
    EXPECT_TRUE(preview::reset());
}

TEST(PreviewAudioTest, PreviewRecoversWhenGainStageBecomesAvailableLate) {
    ScopedPreviewAudioGuard guard;
    preview::setVolume(0.4f);
    guard.failGain();
    preview::update(true, true, false, false);
    EXPECT_TRUE(preview::shouldDropNewSounds());
    guard.failGain();
    EXPECT_FALSE(preview::reset());
    EXPECT_FALSE(preview::shouldDropNewSounds());
    guard.failGain();
    preview::update(true, false, false, false);
    EXPECT_FALSE(guard.gain().has_value());
    game::fake::clearTrace(guard.ctx);
    preview::update(true, false, false, false);
    EXPECT_EQ(guard.gainCalls(), 1);
    ASSERT_TRUE(guard.gain().has_value());
    EXPECT_FLOAT_EQ(guard.gain().value(), 0.4f);
    EXPECT_TRUE(preview::reset());
    EXPECT_EQ(guard.gainCalls(), 2);
    EXPECT_FALSE(guard.gain().has_value());
}

TEST(PreviewAudioTest, UpdateComputesGainAndDropSoundsAcrossPlaybackStates) {
    ScopedPreviewAudioGuard guard;

    // Inactive replay -> unity gain, stage changes allowed, do not drop sounds.
    preview::update(/*replayActive=*/false, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(guard.gain().value(), 1.0f);
    EXPECT_TRUE(guard.gain().has_value());
    EXPECT_FALSE(preview::shouldDropNewSounds());

    // Active playing with custom volume.
    preview::setVolume(0.4f);
    preview::update(/*replayActive=*/true, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(guard.gain().value(), 0.4f);
    EXPECT_TRUE(guard.gain().has_value());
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
    EXPECT_FLOAT_EQ(guard.gain().value(), 0.0f);

    preview::setMuted(false);
    preview::setClipMuted(true);
    preview::update(/*replayActive=*/true, /*replayPaused=*/false, /*replaySeeking=*/false, /*exporting=*/false);
    EXPECT_FLOAT_EQ(guard.gain().value(), 0.0f);
    preview::setClipMuted(false);

    // Exporting restores unity gain, disallows stage changes, and does not drop sounds.
    preview::update(/*replayActive=*/true, /*replayPaused=*/true, /*replaySeeking=*/true, /*exporting=*/true);
    EXPECT_FALSE(guard.gain().has_value());
    EXPECT_FLOAT_EQ(guard.gain().value_or(1.0f), 1.0f);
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
    ScopedPreviewAudioGuard guard;

    preview::setMuted(true);
    preview::setClipMuted(true);
    preview::setVolume(0.35f);
    preview::setSilentWhilePaused(false);
    preview::setShouldDropNewSounds(true);
    EXPECT_TRUE(preview::shouldDropNewSounds());

    EXPECT_TRUE(preview::reset());
    EXPECT_FALSE(preview::isClipMuted());
    EXPECT_FALSE(preview::shouldDropNewSounds());
    EXPECT_EQ(guard.gainCalls(), 1);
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

TEST(ExternalAudioPreviewTest, RepeatedShutdownClosesOnceAndStartupReopensDevice) {
    OutputTrace output;
    ScopedPcmAudioOutputGuard guard(&output);
    auto const project = makePlayableProject();
    external::ExternalAudioPreview preview;
    auto const update = [&] { preview.update(project, 0.0L, true, false, false, 1.0f, false); };
    for (int cycle = 1; cycle <= 2; ++cycle) {
        preview.startup();
        update();
        ASSERT_TRUE(output.isOpen());
        preview.shutdown();
        preview.shutdown();
        update();
        EXPECT_FALSE(output.isOpen());
        EXPECT_EQ(output.closeCount, cycle);
    }
}

TEST(PreviewAudioTest, ExternalPreviewSkipsOpenWithoutDeviceOrPlayableTracks) {
    auto const playableProject = makePlayableProject();

    {
        ScopedPcmAudioOutputGuard noDeviceGuard(nullptr);
        PcmAudioOutput device;
        EXPECT_FALSE(device.open({}));
        EXPECT_FALSE(device.isOpen());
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

    OutputTrace        fakeOutput;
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
    OutputTrace        output;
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
