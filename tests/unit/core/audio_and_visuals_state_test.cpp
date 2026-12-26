#include "playback/audio/ExternalAudioCache.h"
#include "playback/audio/ExternalAudioMixer.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/editor/graphics/ReplayUILayout.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "testing/test_framework.h"

namespace {

struct PreviewAudioStateGuard {
    PreviewAudioStateGuard() { playback::audio::preview::resetState(); }
    ~PreviewAudioStateGuard() { playback::audio::preview::resetState(); }
};

struct HudVisibilityStateGuard {
    std::array<bool, playback::visuals::HudElementCount> prevShown{};

    HudVisibilityStateGuard() {
        for (size_t i = 0; i < playback::visuals::HudElementCount; ++i) {
            auto const elem = static_cast<playback::visuals::HudElement>(i);
            prevShown[i]    = playback::visuals::isHudElementShown(elem);
        }
        (void)playback::exporting::setExportActivityActive(false);
    }

    ~HudVisibilityStateGuard() {
        for (size_t i = 0; i < playback::visuals::HudElementCount; ++i) {
            auto const elem = static_cast<playback::visuals::HudElement>(i);
            playback::visuals::setHudElementShown(elem, prevShown[i]);
        }
        playback::visuals::setHudHiddenForExport(false);
        (void)playback::exporting::setExportActivityActive(false);
        playback::visuals::setReplayHudContextActive(false);
        playback::visuals::setReplayHudContextProbe(nullptr);
    }
};

struct WorldEnvStateGuard {
    WorldEnvStateGuard() { reset(); }
    ~WorldEnvStateGuard() { reset(); }

    static void reset() noexcept {
        playback::visuals::setReplayWorldEnvActive(false);
        playback::visuals::setReplayWorldTimeOverride(std::nullopt);
        playback::visuals::setReplayWeatherOverride(playback::visuals::ReplayWeatherMode::Recorded);
        playback::visuals::setReplaySolidSky(false, 0x00FF00u);
        playback::visuals::setReplaySolidSkyHooksReady(false);
        playback::visuals::setReplaySolidSkySupportProbe(nullptr);
    }
};

struct IndicatorAndUiLayoutGuard {
    playback::configuration::RecordingIndicatorPosition prevIndicator;
    playback::core::ui::UiScaleTier                     prevScaleTier;
    playback::core::ui::LayoutPreference                prevLayoutPref;
    playback::core::ui::DisplayMetrics                  prevDisplayMetrics;
    playback::core::ui::UiMetrics                       prevUiMetrics;
    playback::core::ui::GestureOutput                   prevGesture;

    IndicatorAndUiLayoutGuard()
    : prevIndicator(playback::screen::recordingIndicatorPosition()),
      prevScaleTier(playback::editor::ui::currentUiScaleTier()),
      prevLayoutPref(playback::editor::ui::currentLayoutPreference()),
      prevDisplayMetrics(playback::editor::ui::currentDisplayMetrics()),
      prevUiMetrics(playback::editor::ui::currentUiMetrics()),
      prevGesture(playback::editor::ui::currentGestureOutput()) {}

    ~IndicatorAndUiLayoutGuard() {
        playback::screen::setRecordingIndicatorPosition(prevIndicator);
        playback::editor::ui::setCurrentUiScaleTier(prevScaleTier);
        playback::editor::ui::setCurrentLayoutPreference(prevLayoutPref);
        playback::editor::ui::setCurrentDisplayMetrics(prevDisplayMetrics);
        playback::editor::ui::setCurrentUiMetrics(prevUiMetrics);
        playback::editor::ui::setCurrentGestureOutput(prevGesture);
    }
};

bool probeTrue() noexcept { return true; }
bool probeFalse() noexcept { return false; }

TEST(PreviewAudioStateTest, ClampsVolumeHandlesNonFiniteAndResetsState) {
    PreviewAudioStateGuard guard;
    namespace preview = playback::audio::preview;

    preview::setMuted(true);
    preview::setClipMuted(true);
    preview::setSilentWhilePaused(false);
    preview::setShouldDropNewSounds(true);
    EXPECT_TRUE(preview::isMuted());
    EXPECT_TRUE(preview::isClipMuted());
    EXPECT_FALSE(preview::isSilentWhilePaused());
    EXPECT_TRUE(preview::shouldDropNewSounds());

    preview::setVolume(-0.5f);
    EXPECT_FLOAT_EQ(preview::volume(), 0.0f);
    preview::setVolume(2.0f);
    EXPECT_FLOAT_EQ(preview::volume(), 1.0f);
    preview::setVolume(0.42f);
    EXPECT_NEAR(preview::volume(), 0.42f, 1e-6f);
    preview::setVolume(std::numeric_limits<float>::quiet_NaN());
    EXPECT_FLOAT_EQ(preview::volume(), 1.0f);
    preview::setVolume(0.25f);
    preview::setVolume(std::numeric_limits<float>::infinity());
    EXPECT_FLOAT_EQ(preview::volume(), 1.0f);

    preview::resetState();
    EXPECT_FALSE(preview::isMuted());
    EXPECT_FALSE(preview::isClipMuted());
    EXPECT_FLOAT_EQ(preview::volume(), 1.0f);
    EXPECT_TRUE(preview::isSilentWhilePaused());
    EXPECT_FALSE(preview::shouldDropNewSounds());
}

TEST(AudioWaveformAndMixerQueryTest, SamplesPeakRangeAcrossBucketsAndClampsBounds) {
    playback::audio::external::DecodedAudioAsset emptyAsset;
    EXPECT_EQ(emptyAsset.samplePeakRange(0.0, 0.1), 0);

    playback::audio::external::DecodedAudioAsset asset;
    asset.state        = playback::audio::external::AudioLoadState::Ready;
    asset.peakEnvelope = {10, 40, 25, 180, 90, 220}; // 6 buckets = 0.06s at 100Hz

    EXPECT_EQ(asset.samplePeakRange(0.0, 0.02), 40);
    EXPECT_EQ(asset.samplePeakRange(0.01, 0.04), 180);
    EXPECT_EQ(asset.samplePeakRange(-1.0, 10.0), 220);
    EXPECT_EQ(asset.samplePeakRange(0.05, 0.01), 0);
    EXPECT_EQ(asset.samplePeakRange(std::numeric_limits<double>::quiet_NaN(), 0.05), 0);
}

TEST(AudioWaveformAndMixerQueryTest, ComputesEffectiveClipDurationAndDetectsPlayableTracks) {
    namespace ext   = playback::audio::external;
    namespace model = playback::state::editing::model;

    model::AudioClip clip;
    clip.filePath        = "music.wav";
    clip.durationSeconds = 3.5;
    EXPECT_DOUBLE_EQ(ext::effectiveAudioClipDurationSeconds(clip, nullptr), 3.5);

    ext::DecodedAudioAsset asset;
    asset.state           = ext::AudioLoadState::Pending;
    asset.durationSeconds = 10.0;
    EXPECT_DOUBLE_EQ(ext::effectiveAudioClipDurationSeconds(clip, &asset), 3.5);

    asset.state           = ext::AudioLoadState::Ready;
    clip.trimStartSeconds = 2.0;
    clip.durationSeconds  = 0.0;
    EXPECT_DOUBLE_EQ(ext::effectiveAudioClipDurationSeconds(clip, &asset), 8.0);

    clip.durationSeconds = 4.0;
    EXPECT_DOUBLE_EQ(ext::effectiveAudioClipDurationSeconds(clip, &asset), 4.0);

    clip.durationSeconds = 20.0;
    EXPECT_DOUBLE_EQ(ext::effectiveAudioClipDurationSeconds(clip, &asset), 8.0);

    model::AudioTrack track;
    track.clips.push_back(clip);
    EXPECT_TRUE(ext::hasPlayableExternalAudio({track}));

    track.enabled = false;
    EXPECT_FALSE(ext::hasPlayableExternalAudio({track}));
    track.enabled = true;
    track.muted   = true;
    EXPECT_FALSE(ext::hasPlayableExternalAudio({track}));
    track.muted  = false;
    track.volume = 0.0f;
    EXPECT_FALSE(ext::hasPlayableExternalAudio({track}));
    track.volume            = 1.0f;
    track.clips[0].filePath = "";
    EXPECT_FALSE(ext::hasPlayableExternalAudio({track}));
}

TEST(ReplayHudVisibilityStateTest, RespectsContextToggleProbeAndExportHide) {
    HudVisibilityStateGuard guard;
    namespace vis = playback::visuals;

    vis::setReplayHudContextProbe(nullptr);
    vis::setReplayHudContextActive(false);
    vis::setHudElementShown(vis::HudElement::Chat, false);
    vis::setHudElementShown(vis::HudElement::PlayerNameTags, false);
    vis::setHudElementShown(vis::HudElement::MobNameTags, true);
    EXPECT_FALSE(vis::isHudElementShown(vis::HudElement::Chat));
    EXPECT_FALSE(vis::isHudElementHiddenNow(vis::HudElement::Chat));
    EXPECT_FALSE(vis::isNameTagHiddenNow(true));

    vis::setReplayHudContextActive(true);
    EXPECT_TRUE(vis::isReplayHudContextActive());
    EXPECT_TRUE(vis::isHudElementHiddenNow(vis::HudElement::Chat));
    EXPECT_TRUE(vis::isNameTagHiddenNow(true));
    EXPECT_FALSE(vis::isNameTagHiddenNow(false));

    vis::setReplayHudContextProbe(&probeFalse);
    EXPECT_FALSE(vis::isReplayHudContextActive());
    EXPECT_FALSE(vis::isHudElementHiddenNow(vis::HudElement::Chat));

    vis::setReplayHudContextProbe(&probeTrue);
    vis::setHudHiddenForExport(true);
    (void)playback::exporting::setExportActivityActive(false);
    EXPECT_FALSE(vis::isWholeHudHiddenNow());

    (void)playback::exporting::setExportActivityActive(true);
    EXPECT_TRUE(vis::isWholeHudHiddenNow());

    vis::setHudHiddenForExport(false);
    EXPECT_FALSE(vis::isWholeHudHiddenNow());

    vis::setHudHiddenForExport(true);
    (void)playback::exporting::setExportActivityActive(false);
    EXPECT_FALSE(vis::isWholeHudHiddenNow());
    EXPECT_FALSE(vis::isNameTagHiddenNow(false));
}

TEST(PreviewAudioStateTest, ResetPlaybackStatePreservesUserPreferences) {
    PreviewAudioStateGuard guard;
    namespace preview = playback::audio::preview;

    preview::setMuted(true);
    preview::setClipMuted(true);
    preview::setVolume(0.35f);
    preview::setSilentWhilePaused(false);
    preview::setShouldDropNewSounds(true);

    preview::resetPlaybackState();

    EXPECT_FALSE(preview::isClipMuted());
    EXPECT_FALSE(preview::shouldDropNewSounds());
    EXPECT_TRUE(preview::isMuted());
    EXPECT_NEAR(preview::volume(), 0.35f, 1e-6f);
    EXPECT_FALSE(preview::isSilentWhilePaused());
}

TEST(ReplayWorldEnvCoreTest, ResolvesRecordedAndOverrideTimeWeatherAndSolidSky) {
    WorldEnvStateGuard guard;
    namespace vis = playback::visuals;

    int   whole = -1;
    float frac  = -1.0f;
    EXPECT_FALSE(vis::resolveReplayTimeOfDay(whole, frac));

    vis::setReplayWorldEnvActive(true);
    EXPECT_TRUE(vis::isReplayWorldEnvActive());
    vis::setReplayWorldTimeState(6000, true, 0.25f);
    EXPECT_TRUE(vis::resolveReplayTimeOfDay(whole, frac));
    EXPECT_EQ(whole, 6000);
    EXPECT_NEAR(frac, 0.25f, 1e-6f);

    vis::setReplayWorldTimeState(6000, false, 0.75f);
    EXPECT_TRUE(vis::resolveReplayTimeOfDay(whole, frac));
    EXPECT_FLOAT_EQ(frac, 0.0f);

    vis::setReplayWorldTimeOverride(24500.5);
    EXPECT_TRUE(vis::resolveReplayTimeOfDay(whole, frac));
    EXPECT_EQ(whole, 500);
    EXPECT_NEAR(frac, 0.5f, 1e-6f);

    vis::setReplayWeatherOverride(vis::ReplayWeatherMode::Overcast);
    EXPECT_EQ(vis::activeWeatherMode(), vis::ReplayWeatherMode::Overcast);
    EXPECT_TRUE(vis::isRainSuppressedMode(vis::ReplayWeatherMode::Clear));
    EXPECT_TRUE(vis::isRainSuppressedMode(vis::ReplayWeatherMode::Overcast));
    EXPECT_FALSE(vis::isRainSuppressedMode(vis::ReplayWeatherMode::Thunder));
    EXPECT_FLOAT_EQ(vis::targetFogLevelForMode(vis::ReplayWeatherMode::Clear), 0.0f);
    EXPECT_FLOAT_EQ(vis::targetFogLevelForMode(vis::ReplayWeatherMode::Rain), 1.0f);

    vis::setReplaySolidSky(true, 0x123456u);
    vis::setReplaySolidSkySupportProbe(&probeTrue);
    vis::setReplaySolidSkyHooksReady(true);
    vis::recordReplaySolidSkyEvaluation(true, vis::ReplaySkyInactiveReason::None);
    auto const sky = vis::getReplaySkyStatus();
    EXPECT_TRUE(sky.solid);
    EXPECT_TRUE(sky.active);
    EXPECT_EQ(sky.color, 0x123456u);
    EXPECT_EQ(vis::solidSkyClearRgba(), 0x123456FFu);
    EXPECT_EQ(vis::getReplaySolidSkyBlocker(), vis::ReplaySkyInactiveReason::None);

    auto const* outerBiome = reinterpret_cast<Biome const*>(0x1000);
    auto const* innerBiome = reinterpret_cast<Biome const*>(0x2000);
    EXPECT_FALSE(vis::isInTickRain());
    {
        vis::RainBiomeScope outer(outerBiome);
        EXPECT_TRUE(vis::isInTickRain());
        EXPECT_EQ(vis::rainFallbackBiome(), outerBiome);
        {
            vis::RainBiomeScope inner(innerBiome);
            EXPECT_EQ(vis::rainFallbackBiome(), innerBiome);
        }
        EXPECT_EQ(vis::rainFallbackBiome(), outerBiome);
    }
    EXPECT_FALSE(vis::isInTickRain());
    EXPECT_EQ(vis::rainFallbackBiome(), nullptr);
}

TEST(ReplayWorldEnvCoreTest, EvaluatesSolidSkyForDimensionLiquidAndRenderer) {
    namespace vis = playback::visuals;
    using Reason  = vis::ReplaySkyInactiveReason;
    vis::SolidSkyEvalInputs
         input{.active = true, .solidSkyEnabled = true, .rendererSupported = true, .hasDimension = true};
    auto check = [&](bool apply, Reason reason) {
        auto const result = vis::evaluateReplaySolidSky(input);
        EXPECT_EQ(result.apply, apply);
        EXPECT_EQ(result.reason, reason);
    };
    check(true, Reason::None);
    input.solidSkyEnabled = false;
    for (int dimension : {1, 2}) {
        input.dimensionId = dimension;
        check(false, Reason::Dimension);
    }
    input.dimensionId        = 0;
    input.solidSkyEnabled    = true;
    input.isEndDimensionView = true;
    check(false, Reason::Dimension);
    input.isEndDimensionView = false;
    input.cameraUnderLiquid  = true;
    check(false, Reason::UnderLiquid);
    input.cameraUnderLiquid = false;
    input.rendererSupported = false;
    check(false, Reason::Renderer);
}

TEST(ReplayWorldEnvCoreTest, SolidSkySuppressedWhenCameraUnderLiquid) {
    namespace vis = playback::visuals;
    using Reason  = vis::ReplaySkyInactiveReason;

    vis::SolidSkyEvalInputs input{
        .active            = true,
        .solidSkyEnabled   = true,
        .rendererSupported = true,
        .hasDimension      = true,
        .dimensionId       = 0,
        .cameraUnderLiquid = true,
    };
    auto const suppressed = vis::evaluateReplaySolidSky(input);
    EXPECT_FALSE(suppressed.apply);
    EXPECT_EQ(suppressed.reason, Reason::UnderLiquid);

    input.cameraUnderLiquid = false;
    auto const allowed      = vis::evaluateReplaySolidSky(input);
    EXPECT_TRUE(allowed.apply);
    EXPECT_EQ(allowed.reason, Reason::None);
}

TEST(RecordIndicatorAndUiLayoutTest, RestoresLastVisibleIndicatorPositionAndTracksLayoutMetrics) {
    IndicatorAndUiLayoutGuard guard;
    namespace cfg = playback::configuration;
    namespace scr = playback::screen;
    namespace ui  = playback::core::ui;
    namespace eui = playback::editor::ui;

    scr::setRecordingIndicatorPosition(cfg::RecordingIndicatorPosition::TopLeft);
    EXPECT_TRUE(scr::isRecordingIndicatorEnabled());
    scr::setRecordingIndicatorEnabled(false);
    EXPECT_FALSE(scr::isRecordingIndicatorEnabled());
    EXPECT_EQ(scr::recordingIndicatorPosition(), cfg::RecordingIndicatorPosition::Hidden);
    scr::setRecordingIndicatorEnabled(true);
    EXPECT_TRUE(scr::isRecordingIndicatorEnabled());
    EXPECT_EQ(scr::recordingIndicatorPosition(), cfg::RecordingIndicatorPosition::TopLeft);

    EXPECT_EQ(eui::resolveAutoTier(720.0f), ui::UiScaleTier::Medium);
    EXPECT_EQ(eui::resolveAutoTier(1080.0f), ui::UiScaleTier::Large);
    EXPECT_EQ(eui::resolveAutoTier(1440.0f), ui::UiScaleTier::Large);
    EXPECT_FLOAT_EQ(eui::calculateReplayUIScale(ui::UiScaleTier::Auto, 1080.0f), 1.5f);
    EXPECT_EQ(eui::steppedUiScaleTier(ui::UiScaleTier::Auto, 1, 1080.0f), ui::UiScaleTier::Huge);
    EXPECT_EQ(eui::steppedUiScaleTier(ui::UiScaleTier::Small, -1, 1080.0f), ui::UiScaleTier::Small);

    eui::setCurrentUiScaleTier(ui::UiScaleTier::Medium);
    eui::setCurrentLayoutPreference(ui::LayoutPreference::ForceCompactTouch);
    EXPECT_EQ(eui::currentUiScaleTier(), ui::UiScaleTier::Medium);
    EXPECT_EQ(eui::currentLayoutPreference(), ui::LayoutPreference::ForceCompactTouch);

    ui::DisplayMetrics dm{};
    dm.framebufferWidth  = 1280.0f;
    dm.framebufferHeight = 720.0f;
    eui::setCurrentDisplayMetrics(dm);
    EXPECT_FLOAT_EQ(eui::currentDisplayMetrics().framebufferWidth, 1280.0f);

    ui::UiMetrics um = ui::buildUiMetrics(dm, 1.25f);
    eui::setCurrentUiMetrics(um);
    EXPECT_FLOAT_EQ(eui::currentUiMetrics().scale, 1.25f);

    ui::GestureOutput go{};
    go.pinchActive     = true;
    go.pinchScaleDelta = 1.15f;
    eui::setCurrentGestureOutput(go);
    EXPECT_TRUE(eui::currentGestureOutput().pinchActive);
    EXPECT_FLOAT_EQ(eui::currentGestureOutput().pinchScaleDelta, 1.15f);
}

TEST(ReplayUILayoutTest, ComputesDensityDpiAndUiScaleAcrossTiers) {
    namespace ui  = playback::core::ui;
    namespace eui = playback::editor::ui;

    // Native density takes precedence and clamps to [1.0, 4.5].
    EXPECT_FLOAT_EQ(eui::resolveDisplayDpiScale(2.5f, 1920.0f, 1080.0f), 2.5f);
    EXPECT_FLOAT_EQ(eui::resolveDisplayDpiScale(0.5f, 1920.0f, 1080.0f), 1.0f);
    EXPECT_FLOAT_EQ(eui::resolveDisplayDpiScale(6.0f, 1920.0f, 1080.0f), 4.5f);

    // Fallback when native density <= 0 uses min(w/800, h/380) clamped to [1.0, 3.5].
    EXPECT_FLOAT_EQ(eui::resolveDisplayDpiScale(0.0f, 400.0f, 200.0f), 1.0f);
    EXPECT_FLOAT_EQ(eui::resolveDisplayDpiScale(0.0f, 1600.0f, 760.0f), 2.0f);
    EXPECT_FLOAT_EQ(eui::resolveDisplayDpiScale(-1.0f, 4000.0f, 2000.0f), 3.5f);

    // All 5 UiScaleTier values at dpiScale = 2.0f.
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Auto, 2.0f), 2.0f);
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Small, 2.0f), 1.70f);
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Medium, 2.0f), 2.0f);
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Large, 2.0f), 2.30f);
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Huge, 2.0f), 2.60f);

    // Min/max clamp boundaries: 0.85f lower bound and 5.5f upper bound.
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Small, 0.25f), 0.85f);
    EXPECT_FLOAT_EQ(eui::calculateDensityUiScale(ui::UiScaleTier::Huge, 4.5f), 5.5f);
}

TEST(ReplayUILayoutTest, AndroidBaseScalePrefersGameGuiScaleThenDensityThenViewport) {
    using playback::editor::ui::resolveAndroidBaseUiScale;

    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(2.5f, 3.0f, 1280.0f, 720.0f), 1.74f);
    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(2.5f, 5.0f, 1920.0f, 1080.0f), 2.90f);
    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(2.5f, 6.0f, 2780.0f, 1264.0f), 3.48f);
    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(2.5f, 1.0f, 1280.0f, 720.0f), 1.0f);
    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(2.5f, 9.0f, 2780.0f, 1264.0f), 4.5f);
    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(2.5f, 0.0f, 1920.0f, 1080.0f), 2.5f);
    EXPECT_FLOAT_EQ(resolveAndroidBaseUiScale(0.0f, -1.0f, 1600.0f, 760.0f), 2.0f);
}

TEST(ReplayUILayoutTest, CompactShellScaleFitsSafeViewport) {
    using playback::editor::ui::resolveCompactShellScale;

    EXPECT_FLOAT_EQ(resolveCompactShellScale(1.74f, 1280.0f, 720.0f), 1.2f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(2.90f, 1920.0f, 1080.0f), 2.0f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(3.48f, 2780.0f, 1264.0f), 2.4f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(0.5f, 1920.0f, 1080.0f), 1.5f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(5.5f, 1280.0f, 720.0f), 720.0f / 410.0f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(5.5f, 1020.0f, 1080.0f), 1.5f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(5.5f, 2780.0f, 1264.0f), 2.8f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(5.5f, 320.0f, 180.0f), 0.72f);
    EXPECT_FLOAT_EQ(resolveCompactShellScale(0.85f, 1280.0f, 720.0f), 0.72f);
}

} // namespace
