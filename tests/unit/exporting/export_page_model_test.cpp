#include "playback/editor/ui/panels/ExportPageLayout.h"
#include "playback/exporting/ExportPageModel.h"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

namespace export_layout = editor::ui::export_layout;

struct ScopedNativeSurface {
    game::fake::HostState previous = game::fake::hostState();
    explicit ScopedNativeSurface(bool enabled) {
        auto host = previous;
        host.traits.exportsAtNativeSurfaceSize = enabled;
        game::fake::setHostState(host);
    }
    ~ScopedNativeSurface() { game::fake::setHostState(previous); }
};

std::filesystem::path androidTestExportRoot() {
#ifdef _WIN32
    return std::filesystem::path("D:\\") / "android" / "data" / "exports";
#else
    return std::filesystem::path("/android/data/exports");
#endif
}

EncoderCapabilities makeSoftwareOnlyCaps() {
    EncoderCapabilities caps;
    for (char const* name : {"libx264", "libx265", "libsvtav1", "libvpx-vp9", "prores_ks", "gif", "png"}) {
        caps.encoders.insert(name);
    }
    return caps;
}

ExportPreset const* findBuiltInPreset(std::string_view id) {
    for (auto const& preset : builtInExportPresets()) {
        if (preset.id == id) return &preset;
    }
    return nullptr;
}

bool hasPresetNote(ExportPageState const& state, char const* key) {
    if (!state.preset) return false;
    for (char const* note : state.preset->notes) {
        if (note != nullptr && std::string_view(note) == key) return true;
    }
    return false;
}

TEST(ExportPageModelTest, TracksDefaultExportNameUntilUserEdits) {
    ExportNameDraft draft;
    applyDefaultName(draft, "World 2026-12-01 Scene 1");
    EXPECT_EQ(draft.name, "World 2026-12-01 Scene 1");
    EXPECT_FALSE(draft.edited);

    applyDefaultName(draft, "World 2026-12-01 Scene 2");
    EXPECT_EQ(draft.name, "World 2026-12-01 Scene 2");

    draft.name = "my clip";
    noteNameEdited(draft);
    EXPECT_TRUE(draft.edited);
    applyDefaultName(draft, "World 2026-12-01 Scene 3");
    EXPECT_EQ(draft.name, "my clip");
    EXPECT_EQ(effectiveName(draft), "my clip");

    // Typing the default back, or clearing the field, hands the name back to the default.
    draft.name = draft.defaultName;
    noteNameEdited(draft);
    EXPECT_FALSE(draft.edited);
    draft.name = "  ";
    noteNameEdited(draft);
    EXPECT_FALSE(draft.edited);
    EXPECT_EQ(effectiveName(draft), "World 2026-12-01 Scene 3");
    applyDefaultName(draft, "World 2026-12-01 Scene 4");
    EXPECT_EQ(draft.name, "World 2026-12-01 Scene 4");
}

TEST(ExportPageModelTest, FallsBackToDefaultSceneLabelWhenNameIsEmpty) {
    EXPECT_EQ(exportSceneLabel("Intro", "Scene 1"), "Intro");
    EXPECT_EQ(exportSceneLabel("", "Scene 1"), "Scene 1");
    EXPECT_EQ(exportSceneLabel("   ", "Scene 2"), "Scene 2");
}

TEST(ExportPageModelTest, KeepsNormalizeNoteVisibleUntilCleared) {
    // No timer: the note stays however long the settings stay as they were when it was shown.
    ExportSettings settings;
    NormalizeNote  note;
    EXPECT_FALSE(note.visible());
    note.show({NormalizeChange::VideoCodec}, settings);
    note.track(settings);
    EXPECT_TRUE(note.visible());
    note.track(settings);
    EXPECT_TRUE(note.visible());
    note.clear();
    EXPECT_FALSE(note.visible());
}

TEST(ExportPageModelTest, DismissesNormalizeNoteWhenUserChangesSettings) {
    // Only another change by the user takes it away.
    ExportSettings settings;
    NormalizeNote  note;
    note.show({NormalizeChange::VideoCodec, NormalizeChange::AudioCodec}, settings);
    settings.outputName = "renamed";
    note.track(settings);
    EXPECT_TRUE(note.visible());
    settings.resolutionX = settings.resolutionX == 1280 ? 1920 : 1280;
    note.track(settings);
    EXPECT_FALSE(note.visible());
}

TEST(ExportPageModelTest, PreservesScrollOffsetAcrossCardLayoutUpdates) {
    using export_layout::ScrollKeeper;
    ScrollKeeper keeper;
    EXPECT_FALSE(keeper.frame(400.0f, 900.0f).has_value());
    EXPECT_EQ(keeper.saved, 400.0f);

    // Three exports in a row, each started at 400px. A frame drawn on the way out with the content short must not
    // replace the position, and on the way back the scroll range cannot hold 400 for a few frames.
    for (int cycle = 0; cycle < 3; ++cycle) {
        EXPECT_FALSE(keeper.frame(400.0f, 900.0f).has_value());
        keeper.hold();
        EXPECT_FALSE(keeper.frame(0.0f, 0.0f).has_value());
        EXPECT_EQ(keeper.saved, 400.0f);
        EXPECT_TRUE(keeper.arm());
        EXPECT_FALSE(keeper.frame(0.0f, 0.0f).has_value());
        EXPECT_FALSE(keeper.frame(0.0f, 120.0f).has_value());
        auto const target = keeper.frame(0.0f, 900.0f);
        ASSERT_TRUE(target.has_value());
        EXPECT_EQ(*target, 400.0f);
        EXPECT_FALSE(keeper.frame(400.0f, 900.0f).has_value());
        EXPECT_FALSE(keeper.restoring());
        ASSERT_TRUE(keeper.outcome.has_value());
        EXPECT_TRUE(keeper.outcome->restored);
        EXPECT_EQ(keeper.outcome->attempts, 1);
        EXPECT_EQ(keeper.outcome->waited, 2);
        keeper.outcome.reset();
        EXPECT_FALSE(keeper.frame(380.0f, 900.0f).has_value());
        EXPECT_EQ(keeper.saved, 380.0f);
        EXPECT_FALSE(keeper.frame(400.0f, 900.0f).has_value());
        EXPECT_EQ(keeper.saved, 400.0f);
    }

    // A hold nothing arms runs out and saving resumes.
    keeper.hold();
    for (int i = 0; i < ScrollKeeper::HoldFrames; ++i) (void)keeper.frame(10.0f, 900.0f);
    EXPECT_EQ(keeper.saved, 400.0f);
    (void)keeper.frame(10.0f, 900.0f);
    EXPECT_EQ(keeper.saved, 10.0f);

    // A range that never grows back gives up and keeps what is there.
    keeper.saved = 400.0f;
    EXPECT_TRUE(keeper.arm());
    for (int i = 0; i < ScrollKeeper::MaxWaitFrames; ++i) EXPECT_FALSE(keeper.frame(0.0f, 50.0f).has_value());
    EXPECT_FALSE(keeper.frame(50.0f, 50.0f).has_value());
    EXPECT_FALSE(keeper.restoring());
    EXPECT_EQ(keeper.saved, 50.0f);
    ASSERT_TRUE(keeper.outcome.has_value());
    EXPECT_FALSE(keeper.outcome->restored);

    // A scroll that never reads the position back stops after the last attempt.
    keeper.saved = 400.0f;
    EXPECT_TRUE(keeper.arm());
    for (int i = 0; i < ScrollKeeper::Attempts; ++i) EXPECT_TRUE(keeper.frame(0.0f, 900.0f).has_value());
    EXPECT_FALSE(keeper.frame(0.0f, 900.0f).has_value());
    EXPECT_FALSE(keeper.restoring());

    // Nothing to restore at the top, and the wheel stops a restore.
    ScrollKeeper top;
    EXPECT_FALSE(top.arm());
    EXPECT_FALSE(top.restoring());
    keeper.saved = 300.0f;
    EXPECT_TRUE(keeper.arm());
    keeper.cancel();
    EXPECT_FALSE(keeper.frame(10.0f, 900.0f).has_value());
    EXPECT_EQ(keeper.saved, 10.0f);

    // The page can close before ImGui reads back the user's new position.
    EXPECT_TRUE(keeper.arm());
    keeper.setUserScroll(450.0f);
    EXPECT_FALSE(keeper.restoring());
    EXPECT_EQ(keeper.saved, 450.0f);
    EXPECT_TRUE(keeper.arm());
    auto const target = keeper.frame(0.0f, 900.0f);
    ASSERT_TRUE(target.has_value());
    EXPECT_EQ(*target, 450.0f);
}

TEST(ExportPageModelTest, DetectsPageResumeAfterExportCompletion) {
    using export_layout::ResumeWatch;
    ResumeWatch watch;
    double      now   = 0.0;
    int         frame = 1;
    auto        draw  = [&](int state, std::size_t output, double seconds = 0.016) {
        now += seconds;
        return watch.update(frame++, now, state, output);
    };
    EXPECT_FALSE(draw(5, 1));
    EXPECT_FALSE(draw(5, 1));
    EXPECT_FALSE(draw(5, 1, 0.8));

    // Three exports in a row that each end Completed, like the one before, on the next frame number.
    for (std::size_t output = 2; output < 5; ++output) {
        watch.startExport(5, output - 1);
        EXPECT_FALSE(draw(5, output - 1));
        EXPECT_TRUE(draw(5, output, 0.016));
        EXPECT_TRUE(watch.afterExport);
        EXPECT_FALSE(draw(5, output));
    }
    // One that keeps the output path still took time.
    watch.startExport(5, 4);
    EXPECT_TRUE(draw(5, 4, 3.0));
    EXPECT_TRUE(watch.afterExport);
    // One the page saw start, then end.
    watch.startExport(5, 4);
    EXPECT_TRUE(draw(2, 4));
    EXPECT_TRUE(watch.afterExport);
    EXPECT_TRUE(draw(5, 6, 4.0));
    EXPECT_TRUE(watch.afterExport);

    // Another page in between is a resume, but not after an export.
    ++frame;
    EXPECT_TRUE(draw(5, 6));
    EXPECT_FALSE(watch.afterExport);
    // A start that never happens stops waiting.
    watch.startExport(5, 6);
    for (int i = 0; i <= ResumeWatch::StartFrames; ++i) EXPECT_FALSE(draw(5, 6));
    EXPECT_FALSE(watch.pending);
}

TEST(ExportPageModelTest, ValidatesAndClampsEditedTickRangeBounds) {
    ExportTickRange const range{100, 200};
    // Typing 140 into the out field passes through 1 and 14, which must not move the in point.
    EXPECT_FALSE(editedTickRange(range, 1000, false, 1, false).has_value());
    EXPECT_FALSE(editedTickRange(range, 1000, false, 14, false).has_value());

    auto edited = editedTickRange(range, 1000, false, 140, false);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->in, 100);
    EXPECT_EQ(edited->out, 140);

    edited = editedTickRange(range, 1000, false, 140, true);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->in, 100);
    EXPECT_EQ(edited->out, 140);

    edited = editedTickRange(range, 1000, true, 150, true);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->in, 150);
    EXPECT_EQ(edited->out, 200);

    EXPECT_FALSE(editedTickRange(range, 1000, true, 250, false).has_value());

    edited = editedTickRange(range, 1000, true, 250, true);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->in, 250);
    EXPECT_EQ(edited->out, 1000);

    edited = editedTickRange(range, 1000, false, 50, true);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->in, 0);
    EXPECT_EQ(edited->out, 50);

    edited = editedTickRange(range, 1000, false, 5000, true);
    ASSERT_TRUE(edited.has_value());
    EXPECT_EQ(edited->in, 100);
    EXPECT_EQ(edited->out, 1000);

    EXPECT_FALSE(editedTickRange(range, 0, true, 5, true).has_value());
}

TEST(ExportPageModelTest, RestoresPreferredCodecsWhenReturningToSupportedContainer) {
    ExportSettings settings;
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H265;
    settings.audioCodec = AudioCodec::Aac;
    CodecChoice choice{};
    choice.video       = ExportVideoCodec::H265;
    settings.container = ExportContainer::WebM;
    (void)normalizeSettings(settings, nullptr, &choice);
    EXPECT_NE(settings.videoCodec, ExportVideoCodec::H265);
    EXPECT_EQ(settings.audioCodec, AudioCodec::Opus);

    settings.container = ExportContainer::Mp4;
    auto const changes = normalizeSettings(settings, nullptr, &choice);
    EXPECT_EQ(settings.videoCodec, ExportVideoCodec::H265);
    EXPECT_EQ(settings.audioCodec, AudioCodec::Aac);
    EXPECT_EQ(changes.size(), 2u);
    EXPECT_TRUE(normalizeSettings(settings, nullptr, &choice).empty());

    if (supportsAudio(ExportContainer::Mkv, AudioCodec::Flac)) {
        choice.audio       = AudioCodec::Flac;
        settings.container = ExportContainer::Mkv;
        (void)normalizeSettings(settings, nullptr, &choice);
        EXPECT_EQ(settings.audioCodec, AudioCodec::Flac);
        settings.container = ExportContainer::WebM;
        (void)normalizeSettings(settings, nullptr, &choice);
        EXPECT_EQ(settings.audioCodec, AudioCodec::Opus);
        settings.container = ExportContainer::Mkv;
        (void)normalizeSettings(settings, nullptr, &choice);
        EXPECT_EQ(settings.audioCodec, AudioCodec::Flac);
    }
}

TEST(ExportPageModelTest, RestoresPreferredEncoderBackendWhenCodecSupportsIt) {
    ExportSettings settings;
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    settings.encoder    = ExportEncoderBackend::Nvenc;
    CodecChoice choice{ExportVideoCodec::H264, std::nullopt, ExportEncoderBackend::Nvenc};

    // MOV ProRes has no NVENC encoder, so the backend falls back to Auto; MP4 H.264 brings NVENC back.
    settings.container  = ExportContainer::Mov;
    choice.video        = ExportVideoCodec::ProRes;
    settings.videoCodec = ExportVideoCodec::ProRes;
    auto changes        = normalizeSettings(settings, nullptr, &choice);
    EXPECT_EQ(settings.encoder, ExportEncoderBackend::Auto);
    EXPECT_TRUE(std::find(changes.begin(), changes.end(), NormalizeChange::Backend) != changes.end());

    settings.container  = ExportContainer::Mp4;
    choice.video        = ExportVideoCodec::H264;
    settings.videoCodec = ExportVideoCodec::H264;
    changes             = normalizeSettings(settings, nullptr, &choice);
    EXPECT_EQ(settings.encoder, ExportEncoderBackend::Nvenc);
    EXPECT_TRUE(std::find(changes.begin(), changes.end(), NormalizeChange::Backend) != changes.end());
    EXPECT_TRUE(normalizeSettings(settings, nullptr, &choice).empty());

    // A machine with NVENC detected gets it back too; one without it stays on Auto.
    EncoderCapabilities withNvenc;
    withNvenc.encoders = {"libx264", "h264_nvenc", "prores_ks"};
    EncoderCapabilities softwareCaps;
    softwareCaps.encoders = {"libx264", "prores_ks"};
    for (bool const hasNvenc : {true, false}) {
        auto const* caps    = hasNvenc ? &withNvenc : &softwareCaps;
        settings.container  = ExportContainer::Mov;
        choice.video        = ExportVideoCodec::ProRes;
        settings.videoCodec = ExportVideoCodec::ProRes;
        (void)normalizeSettings(settings, caps, &choice);
        EXPECT_EQ(settings.encoder, ExportEncoderBackend::Auto);
        settings.container  = ExportContainer::Mp4;
        choice.video        = ExportVideoCodec::H264;
        settings.videoCodec = ExportVideoCodec::H264;
        (void)normalizeSettings(settings, caps, &choice);
        EXPECT_EQ(settings.encoder, (hasNvenc ? ExportEncoderBackend::Nvenc : ExportEncoderBackend::Auto));
    }
}

TEST(ExportPageModelTest, ReportsDisabledReasonsForIncompatibleCodecsAndSidecarAudio) {
    EXPECT_STREQ(videoCodecDisabledReason(ExportContainer::Mp4, ExportVideoCodec::H264), nullptr);
    EXPECT_STREQ(
        videoCodecDisabledReason(ExportContainer::Gif, ExportVideoCodec::H264),
        "playback.refactorEditor.export.disabledCodecContainer"
    );
    EXPECT_STREQ(audioCodecDisabledReason(ExportContainer::Mp4, AudioCodec::Aac), nullptr);
    EXPECT_STREQ(
        audioCodecDisabledReason(ExportContainer::Gif, AudioCodec::Aac),
        "playback.refactorEditor.export.disabledAudioSidecar"
    );
    EXPECT_STREQ(
        audioCodecDisabledReason(ExportContainer::PngSequence, AudioCodec::Flac),
        "playback.refactorEditor.export.disabledAudioSidecar"
    );
}

TEST(ExportPageModelTest, ReportsDisabledReasonsForUnavailableEncoderBackends) {
    std::optional<EncoderCapabilities> const pending;
    std::optional<EncoderCapabilities> const software = makeSoftwareOnlyCaps();
    EXPECT_STREQ(backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Auto, pending), nullptr);
    EXPECT_STREQ(backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Software, pending), nullptr);
    EXPECT_STREQ(
        backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc, pending),
        "playback.refactorEditor.export.disabledBackendDetecting"
    );
    EXPECT_STREQ(
        backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc, software),
        "playback.refactorEditor.export.disabledBackendMissing"
    );
    auto withNvenc = makeSoftwareOnlyCaps();
    withNvenc.encoders.insert(encoderNameFor(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc));
    EXPECT_STREQ(backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc, withNvenc), nullptr);
    EXPECT_STREQ(
        backendDisabledReason(ExportVideoCodec::Gif, ExportEncoderBackend::Nvenc, withNvenc),
        "playback.refactorEditor.export.disabledBackendNoCodec"
    );
}

TEST(ExportPageModelTest, ReportsDisabledReasonsForFixedQualityFormats) {
    EXPECT_STREQ(qualityRowDisabledReason(ExportVideoCodec::H264, "libx264"), nullptr);
    EXPECT_STREQ(
        qualityRowDisabledReason(ExportVideoCodec::Gif, "gif"),
        "playback.refactorEditor.export.disabledQualityFixed"
    );
    EXPECT_STREQ(
        qualityDisabledReason(ExportVideoCodec::Png, "png", ExportQuality::High),
        "playback.refactorEditor.export.disabledQualityFixed"
    );
    for (auto quality : supportedQualities(ExportVideoCodec::H264, "libx264")) {
        EXPECT_STREQ(qualityDisabledReason(ExportVideoCodec::H264, "libx264", quality), nullptr);
    }
}

TEST(ExportPageModelTest, PrioritizesDisabledReasonsForTransparentBackground) {
    EXPECT_STREQ(transparentDisabledReason(TransparentBackgroundBlock::None), nullptr);
    EXPECT_STREQ(
        transparentDisabledReason(TransparentBackgroundBlock::Renderer),
        "playback.refactorEditor.export.disabledAlphaRenderer"
    );
    EXPECT_STREQ(
        transparentDisabledReason(TransparentBackgroundBlock::SkyInactive),
        "playback.refactorEditor.export.disabledAlphaSkyInactive"
    );
    EXPECT_STREQ(
        transparentDisabledReason(TransparentBackgroundBlock::FormatWithoutAlpha),
        "playback.refactorEditor.export.disabledAlphaFormat"
    );

    // The renderer wins over the format, so the page names the thing the user has to change first.
    EXPECT_STREQ(
        transparentDisabledReason(transparentBackgroundBlock(
            TransparentBackgroundConditions{
                .vanillaRenderer     = false,
                .skyApplicable       = true,
                .formatSupportsAlpha = false,
            }
        )),
        "playback.refactorEditor.export.disabledAlphaRenderer"
    );
    EXPECT_STREQ(
        transparentDisabledReason(transparentBackgroundBlock(
            TransparentBackgroundConditions{
                .vanillaRenderer     = true,
                .skyApplicable       = true,
                .formatSupportsAlpha = false,
            }
        )),
        "playback.refactorEditor.export.disabledAlphaFormat"
    );
    EXPECT_STREQ(transparentDisabledReason(transparentBackgroundBlock(TransparentBackgroundConditions{})), nullptr);
}

TEST(ExportPageModelTest, DisablesTransparentBackgroundWhenSwitchingToOpaqueFormat) {
    ExportSettings settings;
    settings.container             = ExportContainer::Mov;
    settings.videoCodec            = ExportVideoCodec::ProRes;
    settings.transparentBackground = true;
    auto const caps                = makeSoftwareOnlyCaps();
    (void)normalizeSettings(settings, &caps);
    EXPECT_TRUE(settings.transparentBackground);

    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    auto const changes  = normalizeSettings(settings, &caps);
    EXPECT_FALSE(settings.transparentBackground);
    EXPECT_FALSE(changes.empty());
}

TEST(ExportPageModelTest, ReportsExportReadinessFromClipsAndEncoderAvailability) {
    ExportSettings settings;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
    settings.endTick     = 200;
    auto const ready     = exportReadiness(settings, makeSoftwareOnlyCaps(), false, "Software");
    EXPECT_TRUE(ready.ready);
    EXPECT_STREQ(ready.issueLangKey, nullptr);
    EXPECT_FALSE(ready.summary.empty());

    settings.container  = ExportContainer::Gif;
    settings.videoCodec = ExportVideoCodec::H264;
    auto const broken   = exportReadiness(settings, makeSoftwareOnlyCaps(), false, "Software");
    EXPECT_FALSE(broken.ready);
    EXPECT_NE(broken.issueLangKey, nullptr);
}

TEST(ExportPageModelTest, UnavailableCaptureOrClockBlocksExport) {
    ExportSettings settings;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
    settings.endTick     = 200;
    settings.audio       = false;
    auto const caps      = makeSoftwareOnlyCaps();
    ASSERT_TRUE(exportReadiness(settings, caps, false).ready);

    auto const blocked = exportReadiness(
        settings,
        caps,
        false,
        "Software",
        TransparentBackgroundBlock::None,
        {.exportAvailable = false}
    );
    EXPECT_FALSE(blocked.ready);
    EXPECT_STREQ(blocked.issueLangKey, "playback.refactorEditor.export.captureUnavailable");
}

TEST(ExportPageModelTest, UnavailableGameAudioBlocksOnlyRequestedRealtimeCapture) {
    ExportSettings settings;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
    settings.endTick     = 200;
    settings.audio       = true;
    auto const caps      = makeSoftwareOnlyCaps();
    auto const readiness = [&] {
        return exportReadiness(
            settings,
            caps,
            false,
            "Software",
            TransparentBackgroundBlock::None,
            {.gameAudioCaptureAvailable = false}
        );
    };

    auto const blocked = readiness();
    EXPECT_FALSE(blocked.ready);
    EXPECT_STREQ(blocked.issueLangKey, "playback.refactorEditor.export.gameAudioUnavailable");
    EXPECT_TRUE(settings.audio);
    EXPECT_TRUE(exportReadiness(settings, caps, false).ready);

    settings.timelapse   = true;
    auto const timelapse = readiness();
    EXPECT_TRUE(timelapse.ready);
    EXPECT_STREQ(timelapse.issueLangKey, nullptr);
    EXPECT_TRUE(settings.audio);

    settings.timelapse = false;
    settings.audio     = false;
    auto const silent  = readiness();
    EXPECT_TRUE(silent.ready);
    EXPECT_STREQ(silent.issueLangKey, nullptr);
}

TEST(ExportPageModelTest, BlocksReadinessWhenTransparentBackgroundIsUnavailable) {
    ExportSettings settings;
    settings.resolutionX           = 1920;
    settings.resolutionY           = 1080;
    settings.endTick               = 200;
    settings.container             = ExportContainer::Mov;
    settings.videoCodec            = ExportVideoCodec::ProRes;
    settings.transparentBackground = true;
    auto const caps                = makeSoftwareOnlyCaps();

    auto const blocked = exportReadiness(settings, caps, false, "Software", TransparentBackgroundBlock::Renderer);
    EXPECT_FALSE(blocked.ready);
    EXPECT_STREQ(blocked.issueLangKey, "playback.refactorEditor.export.disabledAlphaRenderer");
    EXPECT_TRUE(settings.transparentBackground);

    auto const ready = exportReadiness(settings, caps, false, "Software", TransparentBackgroundBlock::None);
    EXPECT_TRUE(ready.ready);
    EXPECT_STREQ(ready.issueLangKey, nullptr);

    settings.transparentBackground = false;
    auto const opaque = exportReadiness(settings, caps, false, "Software", TransparentBackgroundBlock::Renderer);
    EXPECT_TRUE(opaque.ready);
}

TEST(ExportPageModelTest, TracksPresetModificationStateAcrossSettingEdits) {
    ExportPageState state;
    EXPECT_FALSE(presetModified(state));

    auto const* h264Preset = findBuiltInPreset("builtin.1080p-h264");
    ASSERT_NE(h264Preset, nullptr);
    (void)selectExportPreset(state, *h264Preset, makeSoftwareOnlyCaps());
    ASSERT_TRUE(state.preset.has_value());
    EXPECT_EQ(state.preset->id, "builtin.1080p-h264");
    EXPECT_TRUE(state.preset->notes.empty());
    EXPECT_FALSE(presetModified(state));
    EXPECT_EQ(state.fpsPreset, 1);

    state.settings.quality = ExportQuality::Low;
    EXPECT_TRUE(presetModified(state));
    state.settings.quality = ExportQuality::High;
    EXPECT_FALSE(presetModified(state));

    state.settings.resolutionX = 1280;
    state.settings.resolutionY = 720;
    EXPECT_TRUE(presetModified(state));
    rebaselinePreset(state, "user.1");
    EXPECT_FALSE(presetModified(state));
    EXPECT_EQ(state.preset->id, "user.1");
}

TEST(ExportPageModelTest, MapsBuiltInAndCustomPresetFrameRates) {
    ExportPageState state;
    auto const*     gifPreset = findBuiltInPreset("builtin.gif");
    ASSERT_NE(gifPreset, nullptr);
    (void)selectExportPreset(state, *gifPreset, makeSoftwareOnlyCaps());
    EXPECT_EQ(state.fpsPreset, 0);
    EXPECT_EQ(state.settings.container, ExportContainer::Gif);
    EXPECT_FALSE(presetModified(state));

    ExportPreset custom;
    custom.id        = "user.7";
    custom.name      = "film";
    custom.frameRate = {24, 1};
    (void)selectExportPreset(state, custom, makeSoftwareOnlyCaps());
    EXPECT_EQ(state.fpsPreset, static_cast<int>(std::size(ExportFpsChoices)));
    EXPECT_EQ(state.customFps, 24);
    EXPECT_FALSE(presetModified(state));
}

TEST(ExportPageModelTest, RecordsAdaptationNotesWhenPresetBackendOrAlphaIsUnsupported) {
    ExportPageState state;
    ExportPreset    nvenc;
    nvenc.id         = "user.2";
    nvenc.name       = "gpu";
    nvenc.videoCodec = ExportVideoCodec::H265;
    nvenc.encoder    = ExportEncoderBackend::Nvenc;
    (void)selectExportPreset(state, nvenc, makeSoftwareOnlyCaps());
    EXPECT_NE(state.settings.encoder, ExportEncoderBackend::Nvenc);
    EXPECT_TRUE(hasPresetNote(state, backendAdaptationLangKey(BackendAdaptation::SwitchedToAuto)));
    EXPECT_FALSE(presetModified(state));

    // Before detection finishes the backend is kept as the preset asked.
    (void)selectExportPreset(state, nvenc, std::nullopt);
    EXPECT_EQ(state.settings.encoder, ExportEncoderBackend::Nvenc);
    ASSERT_TRUE(state.preset.has_value());
    EXPECT_TRUE(state.preset->notes.empty());

    auto const* keyingPreset = findBuiltInPreset("builtin.keying-prores");
    ASSERT_NE(keyingPreset, nullptr);
    (void)selectExportPreset(state, *keyingPreset, makeSoftwareOnlyCaps());
    ASSERT_TRUE(state.preset.has_value());
    EXPECT_EQ(state.preset->id, "builtin.keying-prores");
    EXPECT_EQ(state.settings.videoCodec, ExportVideoCodec::ProRes);
    EXPECT_TRUE(state.settings.transparentBackground);
    EXPECT_FALSE(hasPresetNote(state, alphaDroppedLangKey()));
    EXPECT_FALSE(presetModified(state));

    // A format block is only a property of the current settings; the preset's own format decides.
    (
        void
    )selectExportPreset(state, *keyingPreset, makeSoftwareOnlyCaps(), TransparentBackgroundBlock::FormatWithoutAlpha);
    EXPECT_TRUE(state.settings.transparentBackground);
    EXPECT_TRUE(state.preset->notes.empty());

    (void)selectExportPreset(state, *keyingPreset, makeSoftwareOnlyCaps(), TransparentBackgroundBlock::Renderer);
    EXPECT_FALSE(state.settings.transparentBackground);
    EXPECT_TRUE(hasPresetNote(state, "playback.refactorEditor.export.disabledAlphaRenderer"));
    EXPECT_FALSE(hasPresetNote(state, alphaDroppedLangKey()));
    EXPECT_FALSE(presetModified(state));

    (void)selectExportPreset(state, *keyingPreset, std::nullopt, TransparentBackgroundBlock::SkyInactive);
    EXPECT_FALSE(state.settings.transparentBackground);
    EXPECT_TRUE(hasPresetNote(state, "playback.refactorEditor.export.disabledAlphaSkyInactive"));
}

TEST(ExportPageModelTest, TrimsPresetNamesAndOverwritesExistingUserPresets) {
    EXPECT_TRUE(trimmedPresetName("   ").empty());
    EXPECT_EQ(trimmedPresetName("  B站 1080p "), "B站 1080p");

    ExportPresetStore store("unused-export-presets.json");
    ExportPreset      first;
    first.name           = "mine";
    std::string const id = store.add(first).id;
    EXPECT_EQ(store.uniqueName("mine"), "mine (2)");

    ExportSettings settings;
    settings.resolutionX = 1280;
    settings.resolutionY = 720;
    EXPECT_TRUE(store.overwrite(id, capturePreset(settings, "ignored")));
    auto const* stored = store.find(id);
    ASSERT_NE(stored, nullptr);
    EXPECT_EQ(stored->name, "mine");
    EXPECT_EQ(stored->resolutionX, 1280u);
    EXPECT_FALSE(stored->builtIn);
    EXPECT_FALSE(store.overwrite("user.missing", first));
}

TEST(ExportPageModelTest, InitializesExportPageFromDefaultPresetAndValidResolution) {
    ExportPageState state;
    state.settings.resolutionX = 0;
    state.settings.resolutionY = 0;
    (void)initializeExportPage(state, makeSoftwareOnlyCaps());
    ASSERT_TRUE(state.preset.has_value());
    EXPECT_EQ(state.preset->id, DefaultExportPresetId);
    EXPECT_EQ(state.settings.resolutionX, 1920u);
    EXPECT_EQ(state.settings.resolutionY, 1080u);
    EXPECT_EQ(state.settings.videoCodec, ExportVideoCodec::H264);
    EXPECT_FALSE(presetModified(state));

    ExportSettings zero;
    zero.resolutionX = 1280;
    zero.resolutionY = 0;
    ensureExportResolution(zero);
    EXPECT_EQ(zero.resolutionX, 1920u);
    EXPECT_EQ(zero.resolutionY, 1080u);
}

TEST(ExportPageModelTest, NativeSurfaceTraitKeepsZeroResolutionAndSsaaOne) {
    ScopedNativeSurface const surface(true);

    ExportSettings saved;
    saved.resolutionX = 1920;
    saved.resolutionY = 1080;
    saved.ssaa        = 2;
    ensureExportResolution(saved);
    EXPECT_EQ(saved.resolutionX, 0u);
    EXPECT_EQ(saved.resolutionY, 0u);
    EXPECT_EQ(saved.ssaa, 1u);

    ExportSettings alreadyNative;
    ensureExportResolution(alreadyNative);
    EXPECT_EQ(alreadyNative.resolutionX, 0u);
    EXPECT_EQ(alreadyNative.resolutionY, 0u);
    EXPECT_EQ(alreadyNative.ssaa, 1u);
}

TEST(ExportPageModelTest, TraitOffKeepsExplicitResolution) {
    ScopedNativeSurface const surface(false);

    ExportSettings settings;
    settings.resolutionX = 1280;
    settings.resolutionY = 720;
    settings.ssaa        = 2;
    ensureExportResolution(settings);
    EXPECT_EQ(settings.resolutionX, 1280u);
    EXPECT_EQ(settings.resolutionY, 720u);
    EXPECT_EQ(settings.ssaa, 2u);
}

TEST(ExportPageModelTest, AndroidRootReplacesDefaultOutputDirectory) {
    ExportSettings              settings;
    std::filesystem::path const root = androidTestExportRoot();
    applyDefaultOutputDirectory(settings, root);
    EXPECT_EQ(settings.outputDirectory, root);
    EXPECT_TRUE(settings.outputDirectory.is_absolute());
}

TEST(ExportPageModelTest, EmptyRootKeepsDefaultOutputDirectory) {
    ExportSettings settings;
    auto const     original = settings.outputDirectory;
    applyDefaultOutputDirectory(settings, {});
    EXPECT_EQ(settings.outputDirectory, original);
    EXPECT_EQ(settings.outputDirectory, ExportSettings{}.outputDirectory);
}

TEST(ExportPageModelTest, UserChosenDirectoryIsPreserved) {
    ExportSettings settings;
    settings.outputDirectory = std::filesystem::path("chosen") / "exports";
    applyDefaultOutputDirectory(settings, androidTestExportRoot());
    EXPECT_EQ(settings.outputDirectory, std::filesystem::path("chosen") / "exports");
}

TEST(ExportPageModelTest, PresetChangeDoesNotAlterOutputDirectory) {
    ExportPageState             state;
    std::filesystem::path const root = androidTestExportRoot();
    applyDefaultOutputDirectory(state.settings, root);
    EXPECT_EQ(state.settings.outputDirectory, root);

    auto const* keyingPreset = findBuiltInPreset("builtin.keying-prores");
    ASSERT_NE(keyingPreset, nullptr);
    (void)selectExportPreset(state, *keyingPreset, makeSoftwareOnlyCaps());
    EXPECT_EQ(state.settings.outputDirectory, root);
    EXPECT_EQ(state.settings.videoCodec, ExportVideoCodec::ProRes);
}

TEST(ExportPageModelTest, DefaultGameStorageReportsEmptyExportRoot) {
    game::fake::ScopedFakeContext ctx;
    auto const paths = game::system::storagePaths(*ctx);
    ASSERT_TRUE(game::isOk(paths));
    EXPECT_TRUE(std::get<game::StoragePaths>(paths).exports.empty());
}

TEST(ExportPageModelTest, ComputesRowSegmentsAndFlowLinesForNarrowInspector) {
    // From the game: a 233 px card row at UI scale 1.43 with a 16 px font; the widest label is 80 px.
    auto const row = export_layout::rowLayout(233.0f, 80.0f, 56.0f, 120.0f);
    EXPECT_EQ(row.labelWidth, 88.0f);
    EXPECT_FALSE(row.stacked);
    EXPECT_LE(export_layout::rowLayout(233.0f, 200.0f, 56.0f, 120.0f).labelWidth, 233.0f * 0.38f);
    EXPECT_EQ(export_layout::rowLayout(400.0f, 20.0f, 56.0f, 120.0f).labelWidth, 56.0f);
    EXPECT_TRUE(export_layout::rowLayout(170.0f, 30.0f, 56.0f, 120.0f).stacked);

    // 30 / 60 / 120 / 自定义 need 152.6 px: not beside the label in 145 px, but in one row across the card.
    float const fps[] = {18.0f, 18.0f, 28.0f, 48.0f};
    EXPECT_TRUE(export_layout::segmentWidths(fps, 8.0f, 2.86f, 145.0f).empty());
    auto const full = export_layout::segmentWidths(fps, 8.0f, 2.86f, 233.0f);
    ASSERT_EQ(full.size(), 4u);
    EXPECT_EQ(full[0], full[3]);
    EXPECT_GE(full[3], 56.0f);

    float const quality[] = {16.0f, 16.0f, 16.0f, 32.0f};
    auto const  q         = export_layout::segmentWidths(quality, 8.0f, 2.86f, 145.0f);
    ASSERT_EQ(q.size(), 4u);
    EXPECT_GE(q[3], 40.0f);
    EXPECT_LT(q[0], q[3]);
    float sum = 2.86f * 3.0f;
    for (float const w : q) sum += w;
    EXPECT_LE(sum, 145.01f);

    // 已启用片段 / 入点区间 / 单个片段 across a 232 px card: too wide with 8 px padding, one row with 4 px.
    float const range[] = {80.0f, 64.0f, 64.0f};
    EXPECT_TRUE(export_layout::segmentWidths(range, 8.0f, 2.86f, 232.0f).empty());
    EXPECT_EQ(export_layout::segmentWidths(range, 4.0f, 2.86f, 232.0f).size(), 3u);

    // 1080p H.264 and 4K H.265 with 4 px chip padding and a 4 px gap share a line in a 232 px card.
    float const            pair[] = {127.0f, 99.0f};
    std::vector<int> const expectedPair{0, 0};
    EXPECT_EQ(export_layout::flowLines(pair, 4.0f, 232.0f), expectedPair);

    float const            chips[] = {123.0f, 102.0f, 116.0f, 98.0f};
    std::vector<int> const expectedChips{0, 0, 1, 1};
    EXPECT_EQ(export_layout::flowLines(chips, 6.0f, 233.0f), expectedChips);

    float const            wide[] = {300.0f, 50.0f, 50.0f};
    std::vector<int> const expectedWide{0, 1, 1};
    EXPECT_EQ(export_layout::flowLines(wide, 6.0f, 233.0f), expectedWide);
}

} // namespace
} // namespace playback::exporting
