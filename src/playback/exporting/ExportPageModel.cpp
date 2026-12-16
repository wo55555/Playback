#include "playback/exporting/ExportPageModel.h"

#include "playback/exporting/ExportSummary.h"
#include "playback/ports/PlatformHost.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>

namespace playback::exporting {

namespace {

bool isBlank(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return c == ' ' || c == '\t'; });
}

bool hasEncoder(char const* name) { return name != nullptr && *name != '\0'; }

} // namespace

void applyDefaultName(ExportNameDraft& draft, std::string defaultName) {
    draft.defaultName = std::move(defaultName);
    if (!draft.edited) draft.name = draft.defaultName;
}

void noteNameEdited(ExportNameDraft& draft) { draft.edited = !isBlank(draft.name) && draft.name != draft.defaultName; }

std::string effectiveName(ExportNameDraft const& draft) { return isBlank(draft.name) ? draft.defaultName : draft.name; }

std::string exportSceneLabel(std::string_view sceneName, std::string_view fallback) {
    return std::string(isBlank(sceneName) ? fallback : sceneName);
}

void setPageFrameRate(ExportPageState& state, FrameRate rate) {
    int const count = static_cast<int>(std::size(ExportFpsChoices));
    if (rate.denominator == 1) {
        for (int i = 0; i < count; ++i) {
            if (rate.numerator == ExportFpsChoices[i]) {
                state.fpsPreset = i;
                return;
            }
        }
    }
    double const fps =
        rate.denominator > 0 ? static_cast<double>(rate.numerator) / static_cast<double>(rate.denominator) : 60.0;
    state.fpsPreset = count;
    state.customFps = std::clamp(static_cast<int>(std::lround(fps)), 1, MaxExportFps);
}

std::vector<NormalizeChange> selectExportPreset(
    ExportPageState&                          state,
    ExportPreset const&                       preset,
    std::optional<EncoderCapabilities> const& caps,
    TransparentBackgroundBlock                liveBlock
) {
    auto& settings = state.settings;
    applyPreset(settings, preset);
    std::vector<char const*> notes;
    char const*              alphaDroppedNote = nullptr;
    if (settings.transparentBackground && liveBlock != TransparentBackgroundBlock::None
        && liveBlock != TransparentBackgroundBlock::FormatWithoutAlpha) {
        settings.transparentBackground = false;
        alphaDroppedNote               = transparentDisabledReason(liveBlock);
    }
    if (caps) {
        auto const adaptation = adaptToMachine(settings, *caps);
        if (adaptation.alphaDropped && !alphaDroppedNote) alphaDroppedNote = alphaDroppedLangKey();
        if (adaptation.backend != BackendAdaptation::None) {
            notes.push_back(backendAdaptationLangKey(adaptation.backend));
        }
    }
    if (alphaDroppedNote) notes.push_back(alphaDroppedNote);
    state.codecChoice = {settings.videoCodec, settings.audioCodec, settings.encoder};
    auto changes      = normalizeSettings(settings, caps ? &*caps : nullptr, &state.codecChoice);
    setPageFrameRate(state, settings.frameRate);
    settings.frameRate = {
        state.fpsPreset < static_cast<int>(std::size(ExportFpsChoices)) ? ExportFpsChoices[state.fpsPreset]
                                                                        : state.customFps,
        1
    };
    state.preset = ExportPresetSelection{preset.id, capturePreset(settings, preset.name), std::move(notes)};
    return changes;
}

std::vector<NormalizeChange>
initializeExportPage(ExportPageState& state, std::optional<EncoderCapabilities> const& caps) {
    auto const&                  builtIns = builtInExportPresets();
    auto const                   it       = std::find_if(builtIns.begin(), builtIns.end(), [](ExportPreset const& p) {
        return p.id == DefaultExportPresetId;
    });
    std::vector<NormalizeChange> changes;
    if (it != builtIns.end()) changes = selectExportPreset(state, *it, caps);
    ensureExportResolution(state.settings);
    return changes;
}

void ensureExportResolution(ExportSettings& settings) {
    if (ports::platformHost().traits().exportsAtNativeSurfaceSize) {
        settings.resolutionX = 0;
        settings.resolutionY = 0;
        settings.ssaa        = 1;
        return;
    }
    if (settings.resolutionX != 0 && settings.resolutionY != 0) return;
    settings.resolutionX = 1920;
    settings.resolutionY = 1080;
}

void applyDefaultOutputDirectory(ExportSettings& settings, std::filesystem::path const& root) {
    if (root.empty() || settings.outputDirectory != ExportSettings{}.outputDirectory) return;
    settings.outputDirectory = root;
}

void rebaselinePreset(ExportPageState& state, std::string id) {
    state.preset = ExportPresetSelection{std::move(id), capturePreset(state.settings, {}), {}};
}

bool presetModified(ExportPageState const& state) {
    return state.preset && !presetMatches(state.settings, state.preset->baseline);
}

std::string trimmedPresetName(std::string_view name) {
    auto const first = name.find_first_not_of(" \t");
    if (first == std::string_view::npos) return {};
    auto const last = name.find_last_not_of(" \t");
    return std::string(name.substr(first, last - first + 1));
}

char const* videoCodecDisabledReason(ExportContainer container, ExportVideoCodec codec) {
    return containerSupportsCodec(container, codec) ? nullptr : "playback.refactorEditor.export.disabledCodecContainer";
}

char const* backendDisabledReason(
    ExportVideoCodec                          codec,
    ExportEncoderBackend                      backend,
    std::optional<EncoderCapabilities> const& caps
) {
    if (backend == ExportEncoderBackend::Auto) return nullptr;
    char const* const encoder = encoderNameFor(codec, backend);
    if (!hasEncoder(encoder)) return "playback.refactorEditor.export.disabledBackendNoCodec";
    if (!caps) {
        return backend == ExportEncoderBackend::Software ? nullptr
                                                         : "playback.refactorEditor.export.disabledBackendDetecting";
    }
    return caps->has(encoder) ? nullptr : "playback.refactorEditor.export.disabledBackendMissing";
}

char const* qualityRowDisabledReason(ExportVideoCodec codec, std::string_view encoderName) {
    return supportedQualities(codec, encoderName).empty() ? "playback.refactorEditor.export.disabledQualityFixed"
                                                          : nullptr;
}

char const* qualityDisabledReason(ExportVideoCodec codec, std::string_view encoderName, ExportQuality quality) {
    auto const qualities = supportedQualities(codec, encoderName);
    if (qualities.empty()) return "playback.refactorEditor.export.disabledQualityFixed";
    return std::find(qualities.begin(), qualities.end(), quality) != qualities.end()
             ? nullptr
             : "playback.refactorEditor.export.disabledQualityLevel";
}

char const* audioCodecDisabledReason(ExportContainer container, AudioCodec codec) {
    if (!containerMuxesAudio(container)) return "playback.refactorEditor.export.disabledAudioSidecar";
    return supportsAudio(container, codec) ? nullptr : "playback.refactorEditor.export.disabledAudioCodecContainer";
}

char const* transparentDisabledReason(TransparentBackgroundBlock block) {
    switch (block) {
    case TransparentBackgroundBlock::Renderer:
        return "playback.refactorEditor.export.disabledAlphaRenderer";
    case TransparentBackgroundBlock::SkyInactive:
        return "playback.refactorEditor.export.disabledAlphaSkyInactive";
    case TransparentBackgroundBlock::FormatWithoutAlpha:
        return "playback.refactorEditor.export.disabledAlphaFormat";
    case TransparentBackgroundBlock::None:
        break;
    }
    return nullptr;
}

std::string resolvedEncoderName(ExportSettings const& settings, std::optional<EncoderCapabilities> const& caps) {
    if (!caps) {
        char const* const software = encoderNameFor(settings.videoCodec, ExportEncoderBackend::Software);
        return hasEncoder(software) ? std::string(software) : std::string{};
    }
    return resolveEncoder(settings.videoCodec, settings.encoder, *caps, settings.transparentBackground);
}

ExportReadiness exportReadiness(
    ExportSettings const&                     settings,
    std::optional<EncoderCapabilities> const& caps,
    bool                                      hasExternalAudioTracks,
    std::string_view                          softwareLabel,
    TransparentBackgroundBlock                transparentBlock,
    ExportAvailability                        availability
) {
    auto const issues =
        caps ? validate(settings, *caps, hasExternalAudioTracks) : validate(settings, hasExternalAudioTracks);
    ExportReadiness readiness;
    readiness.summary = exportSummary(settings, resolvedEncoderName(settings, caps), softwareLabel);
    if (!availability.exportAvailable) {
        readiness.issueLangKey = "playback.refactorEditor.export.captureUnavailable";
    } else if (settings.audio && !settings.timelapse && !availability.gameAudioCaptureAvailable) {
        readiness.issueLangKey = "playback.refactorEditor.export.gameAudioUnavailable";
    } else if (!issues.empty()) {
        readiness.issueLangKey = encoderIssueLangKey(issues.front());
    } else if (settings.transparentBackground
               && (transparentBlock == TransparentBackgroundBlock::Renderer
                   || transparentBlock == TransparentBackgroundBlock::SkyInactive)) {
        readiness.issueLangKey = transparentDisabledReason(transparentBlock);
    } else {
        readiness.ready = true;
    }
    return readiness;
}

std::optional<ExportTickRange>
editedTickRange(ExportTickRange current, int totalTicks, bool editingIn, int value, bool final) {
    if (totalTicks <= 0) return std::nullopt;
    value                 = std::clamp(value, 0, totalTicks);
    ExportTickRange range = current;
    if (editingIn) range.in = std::min(value, totalTicks - 1);
    else range.out = std::max(value, 1);
    if (range.in < range.out) return range;
    if (!final) return std::nullopt;
    if (editingIn) range.out = totalTicks;
    else range.in = 0;
    return range;
}

} // namespace playback::exporting
