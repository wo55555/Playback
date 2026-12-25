#include "playback/configuration/PreferencesStore.h"

#include "playback/utils/Log.h"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace playback::configuration {

namespace {

using game::PreferenceFile;
using Json = nlohmann::ordered_json;

// A read error must never turn a read-modify-write into an overwrite with defaults.
std::optional<Json> readExistingJsonObject(game::IPlatformHost& host, PreferenceFile file) {
    auto result = host.system().readPreference(file);
    if (auto error = game::errorOf(result)) {
        log::warn(host.context(), "Unable to read preferences: {}", error->reason);
        return std::nullopt;
    }
    auto const& text = std::get<0>(result);
    if (text) {
        auto parsed = Json::parse(*text, nullptr, false);
        if (parsed.is_object()) return parsed;
    }
    return Json::object();
}

void writePreferences(game::IPlatformHost& host, PreferenceFile file, Json const& config) {
    auto result = host.system().writePreference(file, config.dump(2));
    if (auto error = game::errorOf(result)) log::warn(host.context(), "Unable to write preferences: {}", error->reason);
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

} // namespace

EditorLayoutPreferences PreferencesStore::loadEditorLayout() {
    std::scoped_lock        lock(mMutex);
    EditorLayoutPreferences prefs;

    auto const config     = readExistingJsonObject(mHost, PreferenceFile::EditorLayout).value_or(Json::object());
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
    prefs.uiScaleFactor = core::ui::normalizeCustomUiScaleFactor(readFiniteFloat(config, "uiScaleFactor", 0.0f));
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
        PreviewAudioPreferences audioPrefs;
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
                TimelineViewPreferences{
                    zoomScale == view.end() ? 1.0f : std::clamp(readFiniteFloat(view, "zoomScale", 1.0f), 1.0f, 20.0f),
                    zoomScale == view.end() ? 0.0f : std::max(0.0f, readFiniteFloat(view, "horizontalScroll", 0.0f))
                }
            );
        }
    }

    return prefs;
}

void PreferencesStore::saveEditorLayout(EditorLayoutPreferences const& prefs) {
    std::scoped_lock lock(mMutex);
    auto             document = readExistingJsonObject(mHost, PreferenceFile::EditorLayout);
    if (!document) return;
    auto& config = *document;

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
    if (float const customScale = core::ui::normalizeCustomUiScaleFactor(prefs.uiScaleFactor); customScale > 0.0f) {
        config["uiScaleFactor"] = std::round(static_cast<double>(customScale) * 100.0) / 100.0;
    } else {
        config.erase("uiScaleFactor");
    }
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

    writePreferences(mHost, PreferenceFile::EditorLayout, config);
}

configuration::RecordingIndicatorPosition PreferencesStore::loadRecordingIndicator() {
    std::scoped_lock lock(mMutex);
    auto const config = readExistingJsonObject(mHost, PreferenceFile::RecordingIndicator).value_or(Json::object());
    auto const pos    = config.find("recordingIndicatorPosition");
    if (pos != config.end() && pos->is_string()) {
        return configuration::recordingIndicatorPositionFromName(pos->get<std::string>());
    }
    return configuration::RecordingIndicatorPosition::TopRight;
}

void PreferencesStore::saveRecordingIndicator(configuration::RecordingIndicatorPosition position) {
    std::scoped_lock lock(mMutex);
    auto             document = readExistingJsonObject(mHost, PreferenceFile::RecordingIndicator);
    if (!document) return;
    auto& config                         = *document;
    config["recordingIndicatorPosition"] = std::string(configuration::recordingIndicatorPositionName(position));
    writePreferences(mHost, PreferenceFile::RecordingIndicator, config);
}

ReplayPreferences PreferencesStore::loadReplayPreferences() {
    std::scoped_lock  lock(mMutex);
    ReplayPreferences prefs;
    auto const        config = readExistingJsonObject(mHost, PreferenceFile::Replay).value_or(Json::object());
    prefs.disableServerResourcePacks = readBool(config, "disableServerResourcePacks", prefs.disableServerResourcePacks);
    auto const ignored               = config.find("ignoredCustomPackets");
    if (ignored != config.end() && ignored->is_array()) {
        for (auto const& item : *ignored) {
            if (item.is_string()) prefs.ignoredCustomPackets.push_back(item.get<std::string>());
        }
    }
    return prefs;
}

void PreferencesStore::saveReplayPreferences(ReplayPreferences const& prefs) {
    std::scoped_lock lock(mMutex);
    auto             document = readExistingJsonObject(mHost, PreferenceFile::Replay);
    if (!document) return;
    auto& config                         = *document;
    config["disableServerResourcePacks"] = prefs.disableServerResourcePacks;
    config["ignoredCustomPackets"]       = prefs.ignoredCustomPackets;
    writePreferences(mHost, PreferenceFile::Replay, config);
}

} // namespace playback::configuration
