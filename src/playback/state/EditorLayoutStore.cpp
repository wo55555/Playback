#include "playback/state/EditorLayoutStore.h"

#include "playback/ports/PlatformHost.h"

#include "nlohmann/json.hpp"

#include <algorithm>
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

nlohmann::ordered_json readExistingJsonObject() {
    if (std::ifstream input = openLayoutPreferencesInput(); input) {
        auto parsed = nlohmann::ordered_json::parse(input, nullptr, false);
        if (parsed.is_object()) return parsed;
    }
    return nlohmann::ordered_json::object();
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

} // namespace

ports::EditorLayoutPreferences FilePreferencesStore::loadEditorLayout() {
    std::scoped_lock               lock(mMutex);
    ports::EditorLayoutPreferences prefs;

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

    auto const hud = config.find("hud");
    if (hud != config.end() && hud->is_object()) {
        for (auto const& [key, val] : hud->items()) {
            if (!key.empty() && val.is_boolean()) {
                prefs.hudVisibility.insert_or_assign(key, val.get<bool>());
            }
        }
    }

    auto const previewAudio = config.find("previewAudio");
    if (previewAudio != config.end() && previewAudio->is_object()) {
        ports::PreviewAudioPreferences audioPrefs;
        audioPrefs.muted             = readBool(*previewAudio, "muted", audioPrefs.muted);
        audioPrefs.volume            = readFiniteFloat(*previewAudio, "volume", audioPrefs.volume);
        audioPrefs.silentWhilePaused = readBool(*previewAudio, "silentWhilePaused", audioPrefs.silentWhilePaused);
        prefs.previewAudio           = audioPrefs;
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

void FilePreferencesStore::saveEditorLayout(ports::EditorLayoutPreferences const& prefs) {
    std::scoped_lock lock(mMutex);
    auto             config = readExistingJsonObject();

    nlohmann::ordered_json timelineViews = nlohmann::ordered_json::object();
    for (auto const& [replayPath, view] : prefs.timelineViews) {
        timelineViews[replayPath] = {
            {"zoomScale",        view.zoomScale       },
            {"horizontalScroll", view.horizontalScroll}
        };
    }

    nlohmann::ordered_json compositionGuides{
        {"thirds", prefs.compositionGuidesThirds},
        {"centre", prefs.compositionGuidesCentre},
        {"safe",   prefs.compositionGuidesSafe  }
    };

    config["detailsWidthRatio"]   = prefs.detailsWidthRatio;
    config["timelineHeightRatio"] = prefs.timelineHeightRatio;
    config["videoAspectRatio"]    = prefs.videoAspectRatio;
    config["showCameraPath"]      = prefs.cameraPathVisible;
    config["infoOverlay"]         = prefs.infoOverlayVisible;
    config["autoPreview"]         = prefs.autoPreviewEnabled;
    config["compositionGuides"]   = std::move(compositionGuides);
    config["snap"]                = prefs.snapEnabled;
    config["uiScale"]             = prefs.uiScaleTierName;
    config["layoutPreference"]    = std::string(core::ui::layoutPreferenceName(prefs.layoutPreference));
    config["simulatedInputMode"]  = prefs.simulatedInputMode
                                      ? std::string(core::ui::inputModeName(*prefs.simulatedInputMode))
                                      : std::string("auto");
    config["compactTouch"]        = nlohmann::ordered_json{
               {"timelineExpanded", prefs.compactTimelineExpanded}
    };
    config["shortcutKeyframeLens"]        = prefs.shortcutKeyframeLensFreeCamera ? "free" : "matchPreview";
    config["shortcutKeyframeLensVersion"] = 2;
    config["trackListWidthRatio"]         = prefs.trackListWidthRatio;

    if (!prefs.hudVisibility.empty()) {
        nlohmann::ordered_json hud = nlohmann::ordered_json::object();
        for (auto const& [key, shown] : prefs.hudVisibility) {
            hud[key] = shown;
        }
        config["hud"] = std::move(hud);
    }

    if (prefs.previewAudio) {
        config["previewAudio"] = nlohmann::ordered_json{
            {"muted",             prefs.previewAudio->muted            },
            {"volume",            prefs.previewAudio->volume           },
            {"silentWhilePaused", prefs.previewAudio->silentWhilePaused}
        };
    }

    config["timelineViews"] = std::move(timelineViews);

    writeLayoutPreferencesJson(config);
}

configuration::RecordingIndicatorPosition FilePreferencesStore::loadRecordingIndicator() {
    std::scoped_lock lock(mMutex);
    auto const       config = readExistingJsonObject();
    auto const       pos    = config.find("recordingIndicatorPosition");
    if (pos != config.end() && pos->is_string()) {
        return configuration::recordingIndicatorPositionFromName(pos->get<std::string>());
    }
    return configuration::RecordingIndicatorPosition::TopRight;
}

void FilePreferencesStore::saveRecordingIndicator(configuration::RecordingIndicatorPosition position) {
    std::scoped_lock lock(mMutex);
    auto             config              = readExistingJsonObject();
    config["recordingIndicatorPosition"] = std::string(configuration::recordingIndicatorPositionName(position));
    writeLayoutPreferencesJson(config);
}

ports::ReplayPreferences FilePreferencesStore::loadReplayPreferences() {
    std::scoped_lock         lock(mMutex);
    ports::ReplayPreferences prefs;
    auto const               config  = readExistingJsonObject();
    prefs.disableServerResourcePacks = readBool(config, "disableServerResourcePacks", prefs.disableServerResourcePacks);
    auto const ignored               = config.find("ignoredCustomPackets");
    if (ignored != config.end() && ignored->is_array()) {
        for (auto const& item : *ignored) {
            if (item.is_string()) prefs.ignoredCustomPackets.push_back(item.get<std::string>());
        }
    }
    return prefs;
}

void FilePreferencesStore::saveReplayPreferences(ports::ReplayPreferences const& prefs) {
    std::scoped_lock lock(mMutex);
    auto             config              = readExistingJsonObject();
    config["disableServerResourcePacks"] = prefs.disableServerResourcePacks;
    config["ignoredCustomPackets"]       = prefs.ignoredCustomPackets;
    writeLayoutPreferencesJson(config);
}

} // namespace playback::state
