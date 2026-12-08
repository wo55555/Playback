#include "playback/state/EditorLayoutStore.h"

#include "playback/audio/PreviewAudio.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>

namespace playback::state {

namespace {

std::filesystem::path layoutPreferencesPath() { return ports::platformHost().configDir() / "editor-layout.json"; }

std::filesystem::path legacyLayoutPreferencesPath() { return ports::platformHost().modDir() / "editor-layout.json"; }

std::ifstream openLayoutPreferencesInput() {
    auto const    primaryPath = layoutPreferencesPath();
    std::ifstream input(primaryPath);
    if (!input) {
        auto const legacyPath = legacyLayoutPreferencesPath();
        if (legacyPath != primaryPath) input.open(legacyPath);
    }
    return input;
}

float readFiniteFloat(nlohmann::ordered_json const& object, char const* key, float fallback) {
    auto const value = object.find(key);
    if (value == object.end() || !value->is_number()) return fallback;
    float const result = value->get<float>();
    return std::isfinite(result) ? result : fallback;
}

bool readBool(nlohmann::ordered_json const& object, char const* key, bool fallback) {
    auto const value = object.find(key);
    return value != object.end() && value->is_boolean() ? value->get<bool>() : fallback;
}

void applyIgnoredCustomPacketsPreference(nlohmann::ordered_json const& config) {
    auto& packets = ports::platformHost().config().replay.ignoredCustomPackets;
    packets.clear();
    auto const ignored = config.find("ignoredCustomPackets");
    if (ignored != config.end() && ignored->is_array()) {
        for (auto const& item : *ignored) {
            if (item.is_string()) packets.push_back(item.get<std::string>());
        }
    }
    packet::setIgnoredCustomPackets(packets);
}

void applyRecordingIndicatorPreference(nlohmann::ordered_json const& config) {
    auto const position = config.find("recordingIndicatorPosition");
    if (position != config.end() && position->is_string()) {
        screen::setRecordingIndicatorPosition(
            configuration::recordingIndicatorPositionFromName(position->get<std::string>())
        );
    }
}

struct HudPreferenceKey {
    visuals::HudElement element;
    char const*         key;
};

constexpr std::array<HudPreferenceKey, visuals::HudElementCount> kHudPreferenceKeys{
    {
     {visuals::HudElement::Chat, "chat"},
     {visuals::HudElement::BossBar, "bossBar"},
     {visuals::HudElement::Title, "title"},
     {visuals::HudElement::Scoreboard, "scoreboard"},
     {visuals::HudElement::ActionBar, "actionBar"},
     {visuals::HudElement::Hotbar, "hotbar"},
     {visuals::HudElement::PlayerNameTags, "playerNameTags"},
     {visuals::HudElement::MobNameTags, "mobNameTags"},
     }
};

void writeLayoutPreferencesJson(nlohmann::ordered_json const& config) {
    auto const      path = layoutPreferencesPath();
    std::error_code ec;
    if (auto const parent = path.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream output(path, std::ios::trunc);
    if (output) {
        output << config.dump(2);
    }
}

nlohmann::ordered_json buildLayoutPreferencesJson(ports::EditorLayoutPreferences const& prefs) {
    nlohmann::ordered_json timelineViews = nlohmann::ordered_json::object();
    for (auto const& [replayPath, view] : prefs.timelineViews) {
        timelineViews[replayPath] = {
            {"zoomScale",        view.zoomScale       },
            {"horizontalScroll", view.horizontalScroll}
        };
    }

    nlohmann::ordered_json hud = nlohmann::ordered_json::object();
    for (auto const& entry : kHudPreferenceKeys) hud[entry.key] = visuals::isHudElementShown(entry.element);
    nlohmann::ordered_json previewAudio{
        {"muted",             audio::preview::isMuted()            },
        {"volume",            audio::preview::volume()             },
        {"silentWhilePaused", audio::preview::isSilentWhilePaused()}
    };
    nlohmann::ordered_json compositionGuides{
        {"thirds", prefs.compositionGuidesThirds},
        {"centre", prefs.compositionGuidesCentre},
        {"safe",   prefs.compositionGuidesSafe  }
    };

    return nlohmann::ordered_json{
        {"detailsWidthRatio",           prefs.detailsWidthRatio                                                    },
        {"timelineHeightRatio",         prefs.timelineHeightRatio                                                  },
        {"videoAspectRatio",            prefs.videoAspectRatio                                                     },
        {"showCameraPath",              prefs.cameraPathVisible                                                    },
        {"infoOverlay",                 prefs.infoOverlayVisible                                                   },
        {"autoPreview",                 prefs.autoPreviewEnabled                                                   },
        {"compositionGuides",           std::move(compositionGuides)                                               },
        {"snap",                        prefs.snapEnabled                                                          },
        {"uiScale",                     prefs.uiScaleTierName                                                      },
        {"layoutPreference",            std::string(core::ui::layoutPreferenceName(prefs.layoutPreference))        },
        {"simulatedInputMode",
         prefs.simulatedInputMode ? std::string(core::ui::inputModeName(*prefs.simulatedInputMode))
                                  : std::string("auto")                                                            },
        {"compactTouch",                nlohmann::ordered_json{{"timelineExpanded", prefs.compactTimelineExpanded}}},
        {"shortcutKeyframeLens",        prefs.shortcutKeyframeLensFreeCamera ? "free" : "matchPreview"             },
        {"shortcutKeyframeLensVersion", 2                                                                          },
        {"trackListWidthRatio",         prefs.trackListWidthRatio                                                  },
        {"disableServerResourcePacks",  ports::platformHost().config().replay.disableServerResourcePacks           },
        {"ignoredCustomPackets",        ports::platformHost().config().replay.ignoredCustomPackets                 },
        {"recordingIndicatorPosition",
         std::string(configuration::recordingIndicatorPositionName(screen::recordingIndicatorPosition()))          },
        {"hud",                         std::move(hud)                                                             },
        {"previewAudio",                std::move(previewAudio)                                                    },
        {"timelineViews",               std::move(timelineViews)                                                   }
    };
}

} // namespace

void loadIgnoredCustomPacketsPreference() {
    auto&         packets = ports::platformHost().config().replay.ignoredCustomPackets;
    std::ifstream input   = openLayoutPreferencesInput();
    if (!input) {
        packets.clear();
        packet::setIgnoredCustomPackets({});
        return;
    }
    auto const config = nlohmann::ordered_json::parse(input, nullptr, false);
    if (!config.is_object()) {
        packets.clear();
        packet::setIgnoredCustomPackets({});
        return;
    }
    applyIgnoredCustomPacketsPreference(config);
}

void loadRecordingIndicatorPreference() {
    std::ifstream input = openLayoutPreferencesInput();
    if (!input) return;
    auto const config = nlohmann::ordered_json::parse(input, nullptr, false);
    if (!config.is_object()) return;
    applyRecordingIndicatorPreference(config);
}

void saveRecordingIndicatorPreference(configuration::RecordingIndicatorPosition position) {
    nlohmann::ordered_json config = nlohmann::ordered_json::object();
    if (std::ifstream input = openLayoutPreferencesInput(); input) {
        auto parsed = nlohmann::ordered_json::parse(input, nullptr, false);
        if (parsed.is_object()) config = std::move(parsed);
    }
    config["recordingIndicatorPosition"] = configuration::recordingIndicatorPositionName(position);
    writeLayoutPreferencesJson(config);
}

ports::EditorLayoutPreferences loadEditorLayoutPreferences() {
    ports::EditorLayoutPreferences prefs;
    ports::platformHost().config().replay.ignoredCustomPackets.clear();
    packet::setIgnoredCustomPackets({});

    std::ifstream input = openLayoutPreferencesInput();
    if (!input) return prefs;

    auto const config = nlohmann::ordered_json::parse(input, nullptr, false);
    if (!config.is_object()) return prefs;

    auto const cameraPath = config.find("showCameraPath");
    if (cameraPath != config.end() && cameraPath->is_boolean()) prefs.cameraPathVisible = cameraPath->get<bool>();
    prefs.infoOverlayVisible = readBool(config, "infoOverlay", prefs.infoOverlayVisible);
    prefs.autoPreviewEnabled = readBool(config, "autoPreview", prefs.autoPreviewEnabled);
    prefs.snapEnabled        = readBool(config, "snap", prefs.snapEnabled);
    auto const guides        = config.find("compositionGuides");
    if (guides != config.end() && guides->is_object()) {
        prefs.compositionGuidesThirds = readBool(*guides, "thirds", false);
        prefs.compositionGuidesCentre = readBool(*guides, "centre", false);
        prefs.compositionGuidesSafe   = readBool(*guides, "safe", false);
    }

    auto const uiScale = config.find("uiScale");
    if (uiScale != config.end() && uiScale->is_string()) {
        prefs.uiScaleTierName = uiScale->get<std::string>();
    }
    auto const layoutPref = config.find("layoutPreference");
    if (layoutPref != config.end() && layoutPref->is_string()) {
        prefs.layoutPreference = core::ui::layoutPreferenceFromName(layoutPref->get<std::string>());
    }
    auto const simInput = config.find("simulatedInputMode");
    if (simInput != config.end() && simInput->is_string()) {
        prefs.simulatedInputMode = core::ui::inputModeFromName(simInput->get<std::string>());
    }
    auto const compactTouch = config.find("compactTouch");
    if (compactTouch != config.end() && compactTouch->is_object()) {
        prefs.compactTimelineExpanded = readBool(*compactTouch, "timelineExpanded", prefs.compactTimelineExpanded);
    }

    auto const shortcutKeyframeLens        = config.find("shortcutKeyframeLens");
    auto const shortcutKeyframeLensVersion = config.find("shortcutKeyframeLensVersion");
    int const  lensVersion =
        shortcutKeyframeLensVersion != config.end() && shortcutKeyframeLensVersion->is_number_integer()
             ? shortcutKeyframeLensVersion->get<int>()
             : 1;
    if (shortcutKeyframeLens != config.end() && shortcutKeyframeLens->is_string()) {
        if (shortcutKeyframeLens->get<std::string>() == "free" && lensVersion >= 2) {
            prefs.shortcutKeyframeLensFreeCamera = true;
        } else if (shortcutKeyframeLens->get<std::string>() == "matchPreview") {
            prefs.shortcutKeyframeLensFreeCamera = false;
        }
    }

    prefs.detailsWidthRatio =
        std::clamp(readFiniteFloat(config, "detailsWidthRatio", prefs.detailsWidthRatio), 0.15f, 0.50f);
    prefs.timelineHeightRatio =
        std::clamp(readFiniteFloat(config, "timelineHeightRatio", prefs.timelineHeightRatio), 0.15f, 0.65f);
    prefs.videoAspectRatio =
        std::clamp(readFiniteFloat(config, "videoAspectRatio", prefs.videoAspectRatio), 0.25f, 4.0f);
    prefs.trackListWidthRatio = readFiniteFloat(config, "trackListWidthRatio", prefs.trackListWidthRatio);

    auto& replayConfig = ports::platformHost().config().replay;
    replayConfig.disableServerResourcePacks =
        readBool(config, "disableServerResourcePacks", replayConfig.disableServerResourcePacks);
    applyIgnoredCustomPacketsPreference(config);
    applyRecordingIndicatorPreference(config);

    auto const hud = config.find("hud");
    if (hud != config.end() && hud->is_object()) {
        for (auto const& entry : kHudPreferenceKeys) {
            visuals::setHudElementShown(
                entry.element,
                readBool(*hud, entry.key, visuals::isHudElementShown(entry.element))
            );
        }
    }
    auto const previewAudio = config.find("previewAudio");
    if (previewAudio != config.end() && previewAudio->is_object()) {
        audio::preview::setMuted(readBool(*previewAudio, "muted", audio::preview::isMuted()));
        audio::preview::setVolume(readFiniteFloat(*previewAudio, "volume", audio::preview::volume()));
        audio::preview::setSilentWhilePaused(
            readBool(*previewAudio, "silentWhilePaused", audio::preview::isSilentWhilePaused())
        );
    }

    auto const views = config.find("timelineViews");
    if (views != config.end() && views->is_object()) {
        for (auto const& [replayPath, view] : views->items()) {
            if (replayPath.empty() || !view.is_object()) continue;
            auto const zoomScale = view.find("zoomScale");
            prefs.timelineViews.insert_or_assign(
                replayPath,
                ports::TimelineViewPreferences{
                    zoomScale == view.end() ? 1.0f : std::clamp(readFiniteFloat(view, "zoomScale", 1.0f), 1.0f, 20.0f),
                    zoomScale == view.end() ? 0.0f : std::max(0.0f, readFiniteFloat(view, "horizontalScroll", 0.0f))
                }
            );
        }
    }

    return prefs;
}

void saveEditorLayoutPreferences(ports::EditorLayoutPreferences const& prefs) {
    writeLayoutPreferencesJson(buildLayoutPreferencesJson(prefs));
}

void saveEditorLayoutPreferences() {
    std::ifstream input = openLayoutPreferencesInput();
    if (input) {
        auto config = nlohmann::ordered_json::parse(input, nullptr, false);
        if (config.is_object()) {
            config["disableServerResourcePacks"] = ports::platformHost().config().replay.disableServerResourcePacks;
            config["ignoredCustomPackets"]       = ports::platformHost().config().replay.ignoredCustomPackets;
            config["recordingIndicatorPosition"] =
                std::string(configuration::recordingIndicatorPositionName(screen::recordingIndicatorPosition()));
            writeLayoutPreferencesJson(config);
            return;
        }
    }
    saveEditorLayoutPreferences(ports::EditorLayoutPreferences{});
}

ports::EditorLayoutPreferences FilePreferencesStore::loadEditorLayout() { return loadEditorLayoutPreferences(); }

void FilePreferencesStore::saveEditorLayout(ports::EditorLayoutPreferences const& prefs) {
    saveEditorLayoutPreferences(prefs);
}

configuration::RecordingIndicatorPosition FilePreferencesStore::loadRecordingIndicator() {
    loadRecordingIndicatorPreference();
    return screen::recordingIndicatorPosition();
}

void FilePreferencesStore::saveRecordingIndicator(configuration::RecordingIndicatorPosition position) {
    saveRecordingIndicatorPreference(position);
}

void FilePreferencesStore::loadIgnoredCustomPackets() { loadIgnoredCustomPacketsPreference(); }

} // namespace playback::state
