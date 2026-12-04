#include "playback/editor/ui/panels/ExportPageLayout.h"
#include "playback/exporting/ExportPageModel.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <optional>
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

bool sameKey(char const* actual, char const* expected) { return actual != nullptr && std::string(actual) == expected; }

EncoderCapabilities softwareOnly() {
    EncoderCapabilities caps;
    for (char const* name : {"libx264", "libx265", "libsvtav1", "libvpx-vp9", "prores_ks", "gif", "png"}) {
        caps.encoders.insert(name);
    }
    return caps;
}

void testDefaultNameFollowsUntilEdited() {
    ExportNameDraft draft;
    applyDefaultName(draft, "World 2026-12-01 Scene 1");
    CHECK(draft.name == "World 2026-12-01 Scene 1");
    CHECK(!draft.edited);

    applyDefaultName(draft, "World 2026-12-01 Scene 2");
    CHECK(draft.name == "World 2026-12-01 Scene 2");

    draft.name = "my clip";
    noteNameEdited(draft);
    CHECK(draft.edited);
    applyDefaultName(draft, "World 2026-12-01 Scene 3");
    CHECK(draft.name == "my clip");
    CHECK(effectiveName(draft) == "my clip");

    // Typing the default back, or clearing the field, hands the name back to the default.
    draft.name = draft.defaultName;
    noteNameEdited(draft);
    CHECK(!draft.edited);
    draft.name = "  ";
    noteNameEdited(draft);
    CHECK(!draft.edited);
    CHECK(effectiveName(draft) == "World 2026-12-01 Scene 3");
    applyDefaultName(draft, "World 2026-12-01 Scene 4");
    CHECK(draft.name == "World 2026-12-01 Scene 4");
}

void testSceneLabelFallback() {
    CHECK(exportSceneLabel("Intro", "Scene 1") == "Intro");
    CHECK(exportSceneLabel("", "Scene 1") == "Scene 1");
    CHECK(exportSceneLabel("   ", "Scene 2") == "Scene 2");
}

void testNormalizeNoteTimeout() {
    // No timer: the note stays however long the settings stay as they were when it was shown.
    ExportSettings settings;
    NormalizeNote  note;
    CHECK(!note.visible());
    note.show({NormalizeChange::VideoCodec}, settings);
    note.track(settings);
    CHECK(note.visible());
    note.track(settings);
    CHECK(note.visible());
    note.clear();
    CHECK(!note.visible());
}

void testNormalizeNoteHeldUnderClick() {
    // Only another change by the user takes it away.
    ExportSettings settings;
    NormalizeNote  note;
    note.show({NormalizeChange::VideoCodec, NormalizeChange::AudioCodec}, settings);
    settings.outputName = "renamed";
    note.track(settings);
    CHECK(note.visible());
    settings.resolutionX = settings.resolutionX == 1280 ? 1920 : 1280;
    note.track(settings);
    CHECK(!note.visible());
}

void testCardsScrollKeeper() {
    using playback::editor::ui::export_layout::ScrollKeeper;
    ScrollKeeper keeper;
    CHECK(!keeper.frame(400.0f, 900.0f) && keeper.saved == 400.0f);

    // Three exports in a row, each started at 400px. A frame drawn on the way out with the content short must not
    // replace the position, and on the way back the scroll range cannot hold 400 for a few frames.
    for (int cycle = 0; cycle < 3; ++cycle) {
        CHECK(!keeper.frame(400.0f, 900.0f));
        keeper.hold();
        CHECK(!keeper.frame(0.0f, 0.0f) && keeper.saved == 400.0f);
        CHECK(keeper.arm());
        CHECK(!keeper.frame(0.0f, 0.0f));
        CHECK(!keeper.frame(0.0f, 120.0f));
        auto const target = keeper.frame(0.0f, 900.0f);
        CHECK(target && *target == 400.0f);
        CHECK(!keeper.frame(400.0f, 900.0f) && !keeper.restoring());
        CHECK(keeper.outcome && keeper.outcome->restored && keeper.outcome->attempts == 1);
        CHECK(keeper.outcome && keeper.outcome->waited == 2);
        keeper.outcome.reset();
        CHECK(!keeper.frame(380.0f, 900.0f) && keeper.saved == 380.0f);
        CHECK(!keeper.frame(400.0f, 900.0f) && keeper.saved == 400.0f);
    }

    // A hold nothing arms runs out and saving resumes.
    keeper.hold();
    for (int i = 0; i < ScrollKeeper::HoldFrames; ++i) (void)keeper.frame(10.0f, 900.0f);
    CHECK(keeper.saved == 400.0f);
    (void)keeper.frame(10.0f, 900.0f);
    CHECK(keeper.saved == 10.0f);

    // A range that never grows back gives up and keeps what is there.
    keeper.saved = 400.0f;
    CHECK(keeper.arm());
    for (int i = 0; i < ScrollKeeper::MaxWaitFrames; ++i) CHECK(!keeper.frame(0.0f, 50.0f));
    CHECK(!keeper.frame(50.0f, 50.0f) && !keeper.restoring() && keeper.saved == 50.0f);
    CHECK(keeper.outcome && !keeper.outcome->restored);

    // A scroll that never reads the position back stops after the last attempt.
    keeper.saved = 400.0f;
    CHECK(keeper.arm());
    for (int i = 0; i < ScrollKeeper::Attempts; ++i) CHECK(keeper.frame(0.0f, 900.0f).has_value());
    CHECK(!keeper.frame(0.0f, 900.0f) && !keeper.restoring());

    // Nothing to restore at the top, and the wheel stops a restore.
    ScrollKeeper top;
    CHECK(!top.arm() && !top.restoring());
    keeper.saved = 300.0f;
    CHECK(keeper.arm());
    keeper.cancel();
    CHECK(!keeper.frame(10.0f, 900.0f) && keeper.saved == 10.0f);
}

void testResumeWatch() {
    using playback::editor::ui::export_layout::ResumeWatch;
    ResumeWatch watch;
    double      now   = 0.0;
    int         frame = 1;
    auto        draw  = [&](int state, std::size_t output, double seconds = 0.016) {
        now += seconds;
        return watch.update(frame++, now, state, output);
    };
    CHECK(!draw(5, 1));
    CHECK(!draw(5, 1));

    // Three exports in a row that each end Completed, like the one before, on the next frame number.
    for (std::size_t output = 2; output < 5; ++output) {
        watch.startExport(5, output - 1);
        CHECK(!draw(5, output - 1));
        CHECK(draw(5, output, 0.016) && watch.afterExport);
        CHECK(!draw(5, output));
    }
    // One that keeps the output path still took time.
    watch.startExport(5, 4);
    CHECK(draw(5, 4, 3.0) && watch.afterExport);
    // One the page saw start, then end.
    watch.startExport(5, 4);
    CHECK(draw(2, 4) && watch.afterExport);
    CHECK(draw(5, 6, 4.0) && watch.afterExport);

    // Another page in between is a resume, but not after an export.
    ++frame;
    CHECK(draw(5, 6) && !watch.afterExport);
    // A start that never happens stops waiting.
    watch.startExport(5, 6);
    for (int i = 0; i <= ResumeWatch::StartFrames; ++i) CHECK(!draw(5, 6));
    CHECK(!watch.pending);
}

void testTickRangeEdits() {
    ExportTickRange const range{100, 200};
    // Typing 140 into the out field passes through 1 and 14, which must not move the in point.
    CHECK(!editedTickRange(range, 1000, false, 1, false));
    CHECK(!editedTickRange(range, 1000, false, 14, false));
    auto edited = editedTickRange(range, 1000, false, 140, false);
    CHECK(edited && edited->in == 100 && edited->out == 140);
    edited = editedTickRange(range, 1000, false, 140, true);
    CHECK(edited && edited->in == 100 && edited->out == 140);
    edited = editedTickRange(range, 1000, true, 150, true);
    CHECK(edited && edited->in == 150 && edited->out == 200);
    CHECK(!editedTickRange(range, 1000, true, 250, false));
    edited = editedTickRange(range, 1000, true, 250, true);
    CHECK(edited && edited->in == 250 && edited->out == 1000);
    edited = editedTickRange(range, 1000, false, 50, true);
    CHECK(edited && edited->in == 0 && edited->out == 50);
    edited = editedTickRange(range, 1000, false, 5000, true);
    CHECK(edited && edited->in == 100 && edited->out == 1000);
    CHECK(!editedTickRange(range, 0, true, 5, true));
}

void testCodecChoiceComesBack() {
    ExportSettings settings;
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H265;
    settings.audioCodec = AudioCodec::Aac;
    CodecChoice choice{ExportVideoCodec::H265, std::nullopt};
    settings.container = ExportContainer::WebM;
    (void)normalizeSettings(settings, nullptr, &choice);
    CHECK(settings.videoCodec != ExportVideoCodec::H265 && settings.audioCodec == AudioCodec::Opus);
    settings.container = ExportContainer::Mp4;
    auto changes       = normalizeSettings(settings, nullptr, &choice);
    CHECK(settings.videoCodec == ExportVideoCodec::H265 && settings.audioCodec == AudioCodec::Aac);
    CHECK(changes.size() == 2);
    CHECK(normalizeSettings(settings, nullptr, &choice).empty());

    if (supportsAudio(ExportContainer::Mkv, AudioCodec::Flac)) {
        choice.audio       = AudioCodec::Flac;
        settings.container = ExportContainer::Mkv;
        (void)normalizeSettings(settings, nullptr, &choice);
        CHECK(settings.audioCodec == AudioCodec::Flac);
        settings.container = ExportContainer::WebM;
        (void)normalizeSettings(settings, nullptr, &choice);
        CHECK(settings.audioCodec == AudioCodec::Opus);
        settings.container = ExportContainer::Mkv;
        (void)normalizeSettings(settings, nullptr, &choice);
        CHECK(settings.audioCodec == AudioCodec::Flac);
    }
}

void testEncoderChoiceComesBack() {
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
    CHECK(settings.encoder == ExportEncoderBackend::Auto);
    CHECK(std::find(changes.begin(), changes.end(), NormalizeChange::Backend) != changes.end());
    settings.container  = ExportContainer::Mp4;
    choice.video        = ExportVideoCodec::H264;
    settings.videoCodec = ExportVideoCodec::H264;
    changes             = normalizeSettings(settings, nullptr, &choice);
    CHECK(settings.encoder == ExportEncoderBackend::Nvenc);
    CHECK(std::find(changes.begin(), changes.end(), NormalizeChange::Backend) != changes.end());
    CHECK(normalizeSettings(settings, nullptr, &choice).empty());

    // A machine with NVENC detected gets it back too; one without it stays on Auto.
    EncoderCapabilities withNvenc;
    withNvenc.encoders = {"libx264", "h264_nvenc", "prores_ks"};
    EncoderCapabilities softwareOnly;
    softwareOnly.encoders = {"libx264", "prores_ks"};
    for (bool const hasNvenc : {true, false}) {
        auto const* caps    = hasNvenc ? &withNvenc : &softwareOnly;
        settings.container  = ExportContainer::Mov;
        choice.video        = ExportVideoCodec::ProRes;
        settings.videoCodec = ExportVideoCodec::ProRes;
        (void)normalizeSettings(settings, caps, &choice);
        CHECK(settings.encoder == ExportEncoderBackend::Auto);
        settings.container  = ExportContainer::Mp4;
        choice.video        = ExportVideoCodec::H264;
        settings.videoCodec = ExportVideoCodec::H264;
        (void)normalizeSettings(settings, caps, &choice);
        CHECK(settings.encoder == (hasNvenc ? ExportEncoderBackend::Nvenc : ExportEncoderBackend::Auto));
    }
}

void testCodecAndAudioReasons() {
    CHECK(videoCodecDisabledReason(ExportContainer::Mp4, ExportVideoCodec::H264) == nullptr);
    CHECK(sameKey(
        videoCodecDisabledReason(ExportContainer::Gif, ExportVideoCodec::H264),
        "playback.refactorEditor.export.disabledCodecContainer"
    ));
    CHECK(audioCodecDisabledReason(ExportContainer::Mp4, AudioCodec::Aac) == nullptr);
    CHECK(sameKey(
        audioCodecDisabledReason(ExportContainer::Gif, AudioCodec::Aac),
        "playback.refactorEditor.export.disabledAudioSidecar"
    ));
    CHECK(sameKey(
        audioCodecDisabledReason(ExportContainer::PngSequence, AudioCodec::Flac),
        "playback.refactorEditor.export.disabledAudioSidecar"
    ));
}

void testBackendReasons() {
    std::optional<EncoderCapabilities> const pending;
    std::optional<EncoderCapabilities> const software = softwareOnly();
    CHECK(backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Auto, pending) == nullptr);
    CHECK(backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Software, pending) == nullptr);
    CHECK(sameKey(
        backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc, pending),
        "playback.refactorEditor.export.disabledBackendDetecting"
    ));
    CHECK(sameKey(
        backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc, software),
        "playback.refactorEditor.export.disabledBackendMissing"
    ));
    auto withNvenc = softwareOnly();
    withNvenc.encoders.insert(encoderNameFor(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc));
    CHECK(backendDisabledReason(ExportVideoCodec::H265, ExportEncoderBackend::Nvenc, withNvenc) == nullptr);
    CHECK(sameKey(
        backendDisabledReason(ExportVideoCodec::Gif, ExportEncoderBackend::Nvenc, withNvenc),
        "playback.refactorEditor.export.disabledBackendNoCodec"
    ));
}

void testQualityReasons() {
    CHECK(qualityRowDisabledReason(ExportVideoCodec::H264, "libx264") == nullptr);
    CHECK(sameKey(
        qualityRowDisabledReason(ExportVideoCodec::Gif, "gif"),
        "playback.refactorEditor.export.disabledQualityFixed"
    ));
    CHECK(sameKey(
        qualityDisabledReason(ExportVideoCodec::Png, "png", ExportQuality::High),
        "playback.refactorEditor.export.disabledQualityFixed"
    ));
    for (auto quality : supportedQualities(ExportVideoCodec::H264, "libx264")) {
        CHECK(qualityDisabledReason(ExportVideoCodec::H264, "libx264", quality) == nullptr);
    }
}

void testTransparentReasons() {
    CHECK(transparentDisabledReason(TransparentBackgroundBlock::None) == nullptr);
    CHECK(sameKey(
        transparentDisabledReason(TransparentBackgroundBlock::Renderer),
        "playback.refactorEditor.export.disabledAlphaRenderer"
    ));
    CHECK(sameKey(
        transparentDisabledReason(TransparentBackgroundBlock::SkyInactive),
        "playback.refactorEditor.export.disabledAlphaSkyInactive"
    ));
    CHECK(sameKey(
        transparentDisabledReason(TransparentBackgroundBlock::FormatWithoutAlpha),
        "playback.refactorEditor.export.disabledAlphaFormat"
    ));

    // The renderer wins over the format, so the page names the thing the user has to change first.
    CHECK(sameKey(
        transparentDisabledReason(transparentBackgroundBlock({.vanillaRenderer = false, .formatSupportsAlpha = false})),
        "playback.refactorEditor.export.disabledAlphaRenderer"
    ));
    CHECK(sameKey(
        transparentDisabledReason(transparentBackgroundBlock({.formatSupportsAlpha = false})),
        "playback.refactorEditor.export.disabledAlphaFormat"
    ));
    CHECK(transparentDisabledReason(transparentBackgroundBlock({})) == nullptr);
}

void testTransparentFormatChangeTurnsOff() {
    ExportSettings settings;
    settings.container             = ExportContainer::Mov;
    settings.videoCodec            = ExportVideoCodec::ProRes;
    settings.transparentBackground = true;
    auto const caps                = softwareOnly();
    (void)normalizeSettings(settings, &caps);
    CHECK(settings.transparentBackground);

    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    auto const changes  = normalizeSettings(settings, &caps);
    CHECK(!settings.transparentBackground);
    CHECK(!changes.empty());
}

void testReadiness() {
    ExportSettings settings;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
    settings.endTick     = 200;
    auto const ready     = exportReadiness(settings, softwareOnly(), false, "Software");
    CHECK(ready.ready);
    CHECK(ready.issueLangKey == nullptr);
    CHECK(!ready.summary.empty());

    settings.container  = ExportContainer::Gif;
    settings.videoCodec = ExportVideoCodec::H264;
    auto const broken   = exportReadiness(settings, softwareOnly(), false, "Software");
    CHECK(!broken.ready);
    CHECK(broken.issueLangKey != nullptr);
}

void testReadinessTransparentBlocked() {
    ExportSettings settings;
    settings.resolutionX           = 1920;
    settings.resolutionY           = 1080;
    settings.endTick               = 200;
    settings.container             = ExportContainer::Mov;
    settings.videoCodec            = ExportVideoCodec::ProRes;
    settings.transparentBackground = true;
    auto const caps                = softwareOnly();

    auto const blocked = exportReadiness(settings, caps, false, "Software", TransparentBackgroundBlock::Renderer);
    CHECK(!blocked.ready);
    CHECK(sameKey(blocked.issueLangKey, "playback.refactorEditor.export.disabledAlphaRenderer"));
    CHECK(settings.transparentBackground);

    auto const ready = exportReadiness(settings, caps, false, "Software", TransparentBackgroundBlock::None);
    CHECK(ready.ready);
    CHECK(ready.issueLangKey == nullptr);

    settings.transparentBackground = false;
    auto const opaque = exportReadiness(settings, caps, false, "Software", TransparentBackgroundBlock::Renderer);
    CHECK(opaque.ready);
}

ExportPreset const& builtIn(std::string const& id) {
    for (auto const& preset : builtInExportPresets()) {
        if (preset.id == id) return preset;
    }
    std::cerr << "missing built-in preset " << id << '\n';
    std::exit(EXIT_FAILURE);
}

bool hasNote(ExportPageState const& state, char const* key) {
    if (!state.preset) return false;
    for (char const* note : state.preset->notes) {
        if (sameKey(note, key)) return true;
    }
    return false;
}

void testPresetModifiedBadge() {
    ExportPageState state;
    CHECK(!presetModified(state));

    (void)selectExportPreset(state, builtIn("builtin.1080p-h264"), softwareOnly());
    CHECK(state.preset && state.preset->id == "builtin.1080p-h264");
    CHECK(state.preset->notes.empty());
    CHECK(!presetModified(state));
    CHECK(state.fpsPreset == 1);

    state.settings.quality = ExportQuality::Low;
    CHECK(presetModified(state));
    state.settings.quality = ExportQuality::High;
    CHECK(!presetModified(state));

    state.settings.resolutionX = 1280;
    state.settings.resolutionY = 720;
    CHECK(presetModified(state));
    rebaselinePreset(state, "user.1");
    CHECK(!presetModified(state));
    CHECK(state.preset->id == "user.1");
}

void testPresetFrameRates() {
    ExportPageState state;
    (void)selectExportPreset(state, builtIn("builtin.gif"), softwareOnly());
    CHECK(state.fpsPreset == 0);
    CHECK(state.settings.container == ExportContainer::Gif);
    CHECK(!presetModified(state));

    ExportPreset custom;
    custom.id        = "user.7";
    custom.name      = "film";
    custom.frameRate = {24, 1};
    (void)selectExportPreset(state, custom, softwareOnly());
    CHECK(state.fpsPreset == static_cast<int>(std::size(ExportFpsChoices)));
    CHECK(state.customFps == 24);
    CHECK(!presetModified(state));
}

void testPresetAdaptationNotes() {
    ExportPageState state;
    ExportPreset    nvenc;
    nvenc.id         = "user.2";
    nvenc.name       = "gpu";
    nvenc.videoCodec = ExportVideoCodec::H265;
    nvenc.encoder    = ExportEncoderBackend::Nvenc;
    (void)selectExportPreset(state, nvenc, softwareOnly());
    CHECK(state.settings.encoder != ExportEncoderBackend::Nvenc);
    CHECK(hasNote(state, backendAdaptationLangKey(BackendAdaptation::SwitchedToAuto)));
    CHECK(!presetModified(state));

    // Before detection finishes the backend is kept as the preset asked.
    (void)selectExportPreset(state, nvenc, std::nullopt);
    CHECK(state.settings.encoder == ExportEncoderBackend::Nvenc);
    CHECK(state.preset->notes.empty());

    (void)selectExportPreset(state, builtIn("builtin.keying-prores"), softwareOnly());
    CHECK(state.preset && state.preset->id == "builtin.keying-prores");
    CHECK(state.settings.videoCodec == ExportVideoCodec::ProRes);
    CHECK(state.settings.transparentBackground);
    CHECK(!hasNote(state, alphaDroppedLangKey()));
    CHECK(!presetModified(state));

    // A format block is only a property of the current settings; the preset's own format decides.
    (void)selectExportPreset(
        state,
        builtIn("builtin.keying-prores"),
        softwareOnly(),
        TransparentBackgroundBlock::FormatWithoutAlpha
    );
    CHECK(state.settings.transparentBackground);
    CHECK(state.preset->notes.empty());

    (
        void
    )selectExportPreset(state, builtIn("builtin.keying-prores"), softwareOnly(), TransparentBackgroundBlock::Renderer);
    CHECK(!state.settings.transparentBackground);
    CHECK(hasNote(state, "playback.refactorEditor.export.disabledAlphaRenderer"));
    CHECK(!hasNote(state, alphaDroppedLangKey()));
    CHECK(!presetModified(state));

    (
        void
    )selectExportPreset(state, builtIn("builtin.keying-prores"), std::nullopt, TransparentBackgroundBlock::SkyInactive);
    CHECK(!state.settings.transparentBackground);
    CHECK(hasNote(state, "playback.refactorEditor.export.disabledAlphaSkyInactive"));
}

void testPresetNamesAndOverwrite() {
    CHECK(trimmedPresetName("   ").empty());
    CHECK(trimmedPresetName("  B站 1080p ") == "B站 1080p");

    ExportPresetStore store("unused-export-presets.json");
    ExportPreset      first;
    first.name           = "mine";
    std::string const id = store.add(first).id;
    CHECK(store.uniqueName("mine") == "mine (2)");

    ExportSettings settings;
    settings.resolutionX = 1280;
    settings.resolutionY = 720;
    CHECK(store.overwrite(id, capturePreset(settings, "ignored")));
    auto const* stored = store.find(id);
    CHECK(stored && stored->name == "mine" && stored->resolutionX == 1280 && !stored->builtIn);
    CHECK(!store.overwrite("user.missing", first));
}

void testInitializeFromDefaultPreset() {
    ExportPageState state;
    state.settings.resolutionX = 0;
    state.settings.resolutionY = 0;
    (void)initializeExportPage(state, softwareOnly());
    CHECK(state.preset && state.preset->id == DefaultExportPresetId);
    CHECK(state.settings.resolutionX == 1920 && state.settings.resolutionY == 1080);
    CHECK(state.settings.videoCodec == ExportVideoCodec::H264);
    CHECK(!presetModified(state));

    ExportSettings zero;
    zero.resolutionX = 1280;
    zero.resolutionY = 0;
    ensureExportResolution(zero);
    CHECK(zero.resolutionX == 1920 && zero.resolutionY == 1080);
}

void testNarrowInspectorLayout() {
    namespace layout = playback::editor::ui::export_layout;
    // From the game: a 233 px card row at UI scale 1.43 with a 16 px font; the widest label is 80 px.
    auto const row = layout::rowLayout(233.0f, 80.0f, 56.0f, 120.0f);
    CHECK(row.labelWidth == 88.0f && !row.stacked);
    CHECK(layout::rowLayout(233.0f, 200.0f, 56.0f, 120.0f).labelWidth <= 233.0f * 0.38f);
    CHECK(layout::rowLayout(400.0f, 20.0f, 56.0f, 120.0f).labelWidth == 56.0f);
    CHECK(layout::rowLayout(170.0f, 30.0f, 56.0f, 120.0f).stacked);

    // 30 / 60 / 120 / 自定义 need 152.6 px: not beside the label in 145 px, but in one row across the card.
    float const fps[] = {18.0f, 18.0f, 28.0f, 48.0f};
    CHECK(layout::segmentWidths(fps, 8.0f, 2.86f, 145.0f).empty());
    auto const full = layout::segmentWidths(fps, 8.0f, 2.86f, 233.0f);
    CHECK(full.size() == 4 && full[0] == full[3] && full[3] >= 56.0f);
    float const quality[] = {16.0f, 16.0f, 16.0f, 32.0f};
    auto const  q         = layout::segmentWidths(quality, 8.0f, 2.86f, 145.0f);
    CHECK(q.size() == 4 && q[3] >= 40.0f && q[0] < q[3]);
    float sum = 2.86f * 3.0f;
    for (float const w : q) sum += w;
    CHECK(sum <= 145.01f);

    // 已启用片段 / 入点区间 / 单个片段 across a 232 px card: too wide with 8 px padding, one row with 4 px.
    float const range[] = {80.0f, 64.0f, 64.0f};
    CHECK(layout::segmentWidths(range, 8.0f, 2.86f, 232.0f).empty());
    CHECK(layout::segmentWidths(range, 4.0f, 2.86f, 232.0f).size() == 3);

    // 1080p H.264 and 4K H.265 with 4 px chip padding and a 4 px gap share a line in a 232 px card.
    float const pair[] = {127.0f, 99.0f};
    CHECK((layout::flowLines(pair, 4.0f, 232.0f) == std::vector<int>{0, 0}));

    float const chips[] = {123.0f, 102.0f, 116.0f, 98.0f};
    CHECK((layout::flowLines(chips, 6.0f, 233.0f) == std::vector<int>{0, 0, 1, 1}));
    float const wide[] = {300.0f, 50.0f, 50.0f};
    CHECK((layout::flowLines(wide, 6.0f, 233.0f) == std::vector<int>{0, 1, 1}));
}

} // namespace

void runExportPageModelTests() {
    gFailureCount = 0;
    testDefaultNameFollowsUntilEdited();
    testSceneLabelFallback();
    testNormalizeNoteTimeout();
    testNormalizeNoteHeldUnderClick();
    testCardsScrollKeeper();
    testResumeWatch();
    testTickRangeEdits();
    testCodecChoiceComesBack();
    testEncoderChoiceComesBack();
    testCodecAndAudioReasons();
    testBackendReasons();
    testQualityReasons();
    testTransparentReasons();
    testTransparentFormatChangeTurnsOff();
    testReadiness();
    testReadinessTransparentBlocked();
    testPresetModifiedBadge();
    testPresetFrameRates();
    testPresetAdaptationNotes();
    testPresetNamesAndOverwrite();
    testInitializeFromDefaultPreset();
    testNarrowInspectorLayout();
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " ExportPageModel test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
