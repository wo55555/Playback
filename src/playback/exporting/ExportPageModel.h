#pragma once

#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/ExportNormalize.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/TransparentBackground.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace playback::exporting {


// The frame rate buttons; anything else is the custom field.
inline constexpr int ExportFpsChoices[] = {30, 60, 120};
inline constexpr int MaxExportFps       = 240;

// The built-in preset the page starts from.
inline constexpr std::string_view DefaultExportPresetId = "builtin.1080p-h264";

// The preset last picked on the page.
struct ExportPresetSelection {
    std::string id;
    // The settings right after the preset was applied and fitted to this machine; edits are measured against these.
    ExportPreset baseline;
    // Lang keys under playback.refactorEditor.export saying what had to change to fit this machine.
    std::vector<char const*> notes;
};

// The file name field: follows the default name until the user types their own.
struct ExportNameDraft {
    std::string name;
    std::string defaultName;
    bool        edited{false};
};

// Call when the world, scene or range changes. Keeps a user-typed name.
void applyDefaultName(ExportNameDraft& draft, std::string defaultName);
// Call after the text field changed. Clearing the field or typing the default back hands the name to the default.
void noteNameEdited(ExportNameDraft& draft);
// The text that goes into the output name: the typed name, or the default when the field is empty.
[[nodiscard]] std::string effectiveName(ExportNameDraft const& draft);

// Scene::name, or the localized fallback ("场景 2") when the name is blank.
[[nodiscard]] std::string exportSceneLabel(std::string_view sceneName, std::string_view fallback);

// The dim "what changed" note under the codec row. It has no timer: it stays until the user changes another setting,
// picks a preset or leaves the page, so the layout only moves right after the user's own action.
struct NormalizeNote {
    std::vector<NormalizeChange> changes;
    ExportPreset                 shownWith;

    void show(std::vector<NormalizeChange> next, ExportSettings const& settings) {
        changes   = std::move(next);
        shownWith = capturePreset(settings, {});
    }
    void clear() { changes.clear(); }
    // Once a frame: a setting that differs from the ones the note was shown with clears it.
    void track(ExportSettings const& settings) {
        if (!changes.empty() && !presetMatches(settings, shownWith)) changes.clear();
    }
    [[nodiscard]] bool visible() const { return !changes.empty(); }
};

// Everything the export page edits. One instance lives in the inspector and survives page switches.
struct ExportPageState {
    ExportSettings settings;
    // Index into 30 / 60 / 120 / custom; custom uses customFps.
    int fpsPreset{1};
    int customFps{60};
    // 0 = active scene, 1 = the scenes in selectedSceneIds (always EnabledClips).
    int                      sceneScope{0};
    std::vector<std::string> selectedSceneIds;
    // Separate file per clip for EnabledClips and SequenceInOut.
    bool                                 splitClips{false};
    std::string                          singleClipId;
    ExportNameDraft                      name;
    NormalizeNote                        normalizeNote;
    CodecChoice                          codecChoice;
    bool                                 advancedOpen{false};
    bool                                 audioOpen{false};
    std::optional<ExportPresetSelection> preset;
};

// Points the frame rate buttons (or the custom field) at `rate`.
void setPageFrameRate(ExportPageState& state, FrameRate rate);
// applyPreset, then adaptToMachine when detection has finished, then normalizeSettings, and remembers the result.
// Returns what normalizeSettings changed, for the page's normalize note.
// liveBlock is queryTransparentBackground() for the current view: a renderer or sky block drops the preset's
// transparent background and notes the reason; a format block is left to adaptToMachine.
std::vector<NormalizeChange> selectExportPreset(
    ExportPageState&                          state,
    ExportPreset const&                       preset,
    std::optional<EncoderCapabilities> const& caps,
    TransparentBackgroundBlock                liveBlock = TransparentBackgroundBlock::None
);
struct ExportTickRange {
    int in{};
    int out{};
};

// The range after value was typed into the in (editingIn) or out field. Every keystroke changes the value, so while
// the field is still being edited (final false) a value that would move the other end is not applied: typing 140 must
// not pass through 1 and reset the in point. Once the field is left, an in point at or past the out point moves the
// out point to the end and an out point at or before the in point moves the in point to 0.
[[nodiscard]] std::optional<ExportTickRange>
editedTickRange(ExportTickRange current, int totalTicks, bool editingIn, int value, bool final);

// First use in a session: selects the built-in 1080p H.264 preset. Returns what normalizeSettings changed.
std::vector<NormalizeChange>
initializeExportPage(ExportPageState& state, std::optional<EncoderCapabilities> const& caps);
// Puts back 1920×1080 when either side of the output resolution is 0. A host that exports at the native surface
// size keeps 0×0 and forces SSAA to 1: 0×0 already means "the surface size" to the plan compiler.
void ensureExportResolution(ExportSettings& settings);
// First use only: an empty root (PC) or a directory the user already chose is left alone. Otherwise the
// still-default output directory becomes the platform export root.
void applyDefaultOutputDirectory(ExportSettings& settings, std::filesystem::path const& root);
// Makes the current settings the selection's baseline, e.g. after saving them as preset `id`.
void rebaselinePreset(ExportPageState& state, std::string id);
// True when a preset was picked and a setting has been edited since; drives the 已修改 badge.
[[nodiscard]] bool presetModified(ExportPageState const& state);
// The name with surrounding spaces removed; empty means the save button stays grayed.
[[nodiscard]] std::string trimmedPresetName(std::string_view name);

// Lang keys under playback.refactorEditor.export for grayed choices; nullptr when the choice is usable.
// caps is nullopt while encoder detection is still running.
[[nodiscard]] char const* videoCodecDisabledReason(ExportContainer container, ExportVideoCodec codec);
[[nodiscard]] char const* backendDisabledReason(
    ExportVideoCodec                          codec,
    ExportEncoderBackend                      backend,
    std::optional<EncoderCapabilities> const& caps
);
// The whole quality row: grayed for encoders with one fixed quality (GIF, PNG).
[[nodiscard]] char const* qualityRowDisabledReason(ExportVideoCodec codec, std::string_view encoderName);
[[nodiscard]] char const*
qualityDisabledReason(ExportVideoCodec codec, std::string_view encoderName, ExportQuality quality);
[[nodiscard]] char const* audioCodecDisabledReason(ExportContainer container, AudioCodec codec);
// Why the transparent background toggle is grayed; pass queryTransparentBackground(settings).
[[nodiscard]] char const* transparentDisabledReason(TransparentBackgroundBlock block);

// The encoder the summary and estimate describe; falls back to the software encoder while detection runs.
[[nodiscard]] std::string
resolvedEncoderName(ExportSettings const& settings, std::optional<EncoderCapabilities> const& caps);

// What a status bar or the page footer shows: the summary line, and the first issue when the export can't start.
// transparentBlock is queryTransparentBackground(settings); a renderer or sky block keeps an export with a
// transparent background from starting, while the setting itself is left as the user chose it.
struct ExportReadiness {
    bool        ready{false};
    std::string summary;
    char const* issueLangKey{};
};

// Runtime capabilities are independent of encoder support and do not change the requested settings.
struct ExportAvailability {
    bool exportAvailable{true}; // Both the export clock and frame capture are ready.
    bool gameAudioCaptureAvailable{true};
};

// Pass job settings: timelapse denotes a fixed interval after applying any keyframed override.
[[nodiscard]] ExportReadiness exportReadiness(
    ExportSettings const&                     settings,
    std::optional<EncoderCapabilities> const& caps,
    bool                                      hasExternalAudioTracks,
    std::string_view                          softwareLabel    = {},
    TransparentBackgroundBlock                transparentBlock = TransparentBackgroundBlock::None,
    ExportAvailability                        availability     = {}
);

} // namespace playback::exporting
