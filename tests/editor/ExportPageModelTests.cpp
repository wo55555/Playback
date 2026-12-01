#include "playback/exporting/ExportPageModel.h"

#include <cstdlib>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>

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
    NormalizeNote note;
    CHECK(!note.visible(0.0));
    note.changes = {NormalizeChange::VideoCodec};
    note.shownAt = 10.0;
    CHECK(note.visible(10.0));
    CHECK(note.visible(10.0 + NormalizeNoteSeconds - 0.01));
    CHECK(!note.visible(10.0 + NormalizeNoteSeconds));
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

} // namespace

void runExportPageModelTests() {
    gFailureCount = 0;
    testDefaultNameFollowsUntilEdited();
    testSceneLabelFallback();
    testNormalizeNoteTimeout();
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
    if (gFailureCount != 0) {
        std::cerr << gFailureCount << " ExportPageModel test(s) failed\n";
        std::exit(EXIT_FAILURE);
    }
}
