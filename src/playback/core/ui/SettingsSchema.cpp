#include "playback/core/ui/SettingsSchema.h"

namespace playback::core::ui {

std::vector<SettingDescriptor> const& playbackSettingsSchema() {
    static std::vector<SettingDescriptor> const schema = {
        SettingDescriptor{
                          .id             = "ui.scaleTier",
                          .group          = SettingGroup::Interface,
                          .kind           = SettingControlKind::Choice,
                          .labelKey       = "playback.refactorEditor.inspector.uiScale",
                          .descriptionKey = "playback.settings.ui.scaleTier.description",
                          .choices =
                {
                    SettingChoice{"auto", "playback.refactorEditor.inspector.uiScaleAuto"},
                    SettingChoice{"small", "playback.refactorEditor.inspector.uiScaleSmall"},
                    SettingChoice{"medium", "playback.refactorEditor.inspector.uiScaleMedium"},
                    SettingChoice{"large", "playback.refactorEditor.inspector.uiScaleLarge"},
                    SettingChoice{"huge", "playback.refactorEditor.inspector.uiScaleHuge"},
                }, },
        SettingDescriptor{
                          .id             = "ui.layoutPreference",
                          .group          = SettingGroup::Interface,
                          .kind           = SettingControlKind::Choice,
                          .labelKey       = "playback.settings.ui.layoutPreference",
                          .descriptionKey = "playback.settings.ui.layoutPreference.description",
                          .choices =
                {
                    SettingChoice{"auto", "playback.settings.ui.layoutPreference.auto"},
                    SettingChoice{"desktop", "playback.settings.ui.layoutPreference.desktop"},
                    SettingChoice{"compact_touch", "playback.settings.ui.layoutPreference.compactTouch"},
                }, },
        SettingDescriptor{
                          .id             = "ui.simulatedInputMode",
                          .group          = SettingGroup::Interface,
                          .kind           = SettingControlKind::Choice,
                          .labelKey       = "playback.settings.ui.simulatedInputMode",
                          .descriptionKey = "playback.settings.ui.simulatedInputMode.description",
                          .choices =
                {
                    SettingChoice{"auto", "playback.settings.ui.simulatedInputMode.auto"},
                    SettingChoice{"mouse_keyboard", "playback.settings.ui.simulatedInputMode.mouseKeyboard"},
                    SettingChoice{"touch", "playback.settings.ui.simulatedInputMode.touch"},
                    SettingChoice{"gamepad", "playback.settings.ui.simulatedInputMode.gamepad"},
                }, },
        SettingDescriptor{
                          .id             = "viewport.infoOverlay",
                          .group          = SettingGroup::Viewport,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.refactorEditor.viewport.infoOverlay",
                          .descriptionKey = "playback.settings.viewport.infoOverlay.description",
                          },
        SettingDescriptor{
                          .id             = "viewport.autoPreview",
                          .group          = SettingGroup::Viewport,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.refactorEditor.viewport.autoPreview",
                          .descriptionKey = "playback.refactorEditor.viewport.autoPreviewTooltip",
                          },
        SettingDescriptor{
                          .id             = "timeline.snapEnabled",
                          .group          = SettingGroup::Interface,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.refactorEditor.timeline.snap",
                          .descriptionKey = "playback.refactorEditor.timeline.snapTooltip",
                          },
        SettingDescriptor{
                          .id             = "record.embedServerPacks",
                          .group          = SettingGroup::Recording,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.settings.record.embedServerPacks",
                          .descriptionKey = "playback.settings.record.embedServerPacks.description",
                          },
        SettingDescriptor{
                          .id             = "record.localPlayerUpdatesPerSecond",
                          .group          = SettingGroup::Recording,
                          .kind           = SettingControlKind::IntSlider,
                          .labelKey       = "playback.settings.record.localPlayerUpdatesPerSecond",
                          .descriptionKey = "playback.settings.record.localPlayerUpdatesPerSecond.description",
                          .minValue       = 20.0f,
                          .maxValue       = 120.0f,
                          .step           = 20.0f,
                          },
        SettingDescriptor{
                          .id             = "replay.disableServerResourcePacks",
                          .group          = SettingGroup::Replay,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.refactorEditor.inspector.disableServerResourcePacks",
                          .descriptionKey = "playback.refactorEditor.inspector.disableServerResourcePacksHint",
                          },
        SettingDescriptor{
                          .id             = "audio.previewMuted",
                          .group          = SettingGroup::Audio,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.refactorEditor.inspector.previewMute",
                          .descriptionKey = "playback.settings.audio.previewMuted.description",
                          },
        SettingDescriptor{
                          .id             = "audio.previewVolume",
                          .group          = SettingGroup::Audio,
                          .kind           = SettingControlKind::FloatSlider,
                          .labelKey       = "playback.refactorEditor.inspector.previewVolume",
                          .descriptionKey = "playback.settings.audio.previewVolume.description",
                          .minValue       = 0.0f,
                          .maxValue       = 1.0f,
                          .step           = 0.01f,
                          },
        SettingDescriptor{
                          .id             = "audio.silentWhilePaused",
                          .group          = SettingGroup::Audio,
                          .kind           = SettingControlKind::Toggle,
                          .labelKey       = "playback.refactorEditor.inspector.previewSilentPaused",
                          .descriptionKey = "playback.refactorEditor.inspector.previewSilentPausedHint",
                          },
    };
    return schema;
}

} // namespace playback::core::ui
