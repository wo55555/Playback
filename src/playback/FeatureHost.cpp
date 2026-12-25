#include "playback/FeatureHost.h"

#include "playback/utils/Log.h"

#include <algorithm>
#include <iterator>

namespace playback {
namespace {
using Snapshot = game::CapabilitySnapshot;
struct Feature {
    char const* id;
    game::CapabilityState Snapshot::*state;
    bool required = true;
};

// Keep snapshot declaration order stable for both startup and change logs.
constexpr Feature features[]{
    {"client_tick", &Snapshot::clientTick},
    {"packet_capture", &Snapshot::packetCapture},
    {"packet_codec", &Snapshot::packetCodec},
    {"packet_inject", &Snapshot::packetReplay},
    {"world_launch", &Snapshot::worldLaunch},
    {"dimension_change", &Snapshot::dimensionChange},
    {"world_snapshot", &Snapshot::worldSnapshot},
    {"chunk_injection", &Snapshot::chunkInjection},
    {"column_state", &Snapshot::readColumnState},
    {"serialize_item_registry", &Snapshot::serializeItemRegistry},
    {"install_dimension_definition", &Snapshot::installDimensionDefinition},
    {"register_dimension", &Snapshot::registerDimension},
    {"read_dimension_definitions", &Snapshot::readDimensionDefinitions},
    {"column_retention", &Snapshot::columnRetention},
    {"inventory_and_hud", &Snapshot::inventoryAndHud},
    {"server_observer_feet", &Snapshot::serverObserverFeet},
    {"persistent_chunks", &Snapshot::persistentChunks},
    {"persistent_blocks", &Snapshot::persistentBlocks},
    {"persistent_items", &Snapshot::persistentItems},
    {"replay_camera", &Snapshot::observerPose},
    {"camera_roll", &Snapshot::cameraRoll},
    {"hide_particles", &Snapshot::hideParticles},
    {"replay_solid_sky", &Snapshot::solidSky},
    {"replay_seek_freeze", &Snapshot::seekFreeze},
    {"replay_entity_visibility", &Snapshot::subjectHidden},
    {"entity_interpolation", &Snapshot::entityInterpolation},
    {"observer_skin_hud", &Snapshot::observerSkinHud},
    {"first_person_hands", &Snapshot::firstPersonHands},
    {"resource_packs", &Snapshot::resourcePacks},
    {"pack_embedding", &Snapshot::packEmbedding},
    {"audio_capture", &Snapshot::fmodCapture},
    {"offline_render_clock", &Snapshot::exportClock},
    {"frame_capture", &Snapshot::frameCapture},
    {"offline_render", &Snapshot::offlineRender},
    {"screen_preview", &Snapshot::screenPreview},
    {"block_raycast", &Snapshot::blockRaycast},
    {"async_export", &Snapshot::asyncExport},
    {"memory_audio", &Snapshot::memoryAudio},
    // Both hosts intentionally disable native spatial audio.
    {"native_spatial_audio", &Snapshot::nativeSpatialAudio, false},
    {"particle_aging", &Snapshot::particleAging},
};

std::string sanitize(std::string_view value, char separator, char const* fallback) {
    std::string result;
    bool pending = false;
    for (char ch : value) {
        if (static_cast<unsigned char>(ch) <= ' ' || ch == '\x7f') {
            pending = !result.empty();
            continue;
        }
        if (pending) result += separator;
        pending = false;
        result += ch;
    }
    if (result.empty()) result = fallback;
    return result;
}
} // namespace

std::vector<FeatureReport> FeatureHost::evaluate(game::CapabilitySnapshot const& caps) {
    std::vector<FeatureReport> reports;
    reports.reserve(std::size(features));
    for (auto const& feature : features) {
        auto const& state = caps.*feature.state;
        auto status = feature.required ? FeatureStatus::Failed : FeatureStatus::Skipped;
        auto reason = feature.required ? "required_capability_unavailable" : "optional_capability_unavailable";
        reports.push_back({feature.id, state.available ? FeatureStatus::Enabled : status,
                           state.available ? "ok" : reason, sanitize(state.reason, ' ', state.available ? "none" : "unspecified")});
    }
    return reports;
}

std::string FeatureHost::formatLine(FeatureReport const& report) {
    bool const enabled = report.status == FeatureStatus::Enabled;
    auto status = enabled ? "enabled" : report.status == FeatureStatus::Skipped ? "skipped" : "failed";
    return "feature=" + sanitize(report.id, '_', "unknown") + " status=" + status
         + " reason=" + sanitize(report.reason, '_', "unspecified")
         + " detail=" + sanitize(report.detail, ' ', enabled ? "none" : "unspecified");
}

std::vector<FeatureReport> FeatureHost::reconcile(game::Context& ctx, game::CapabilitySnapshot const& caps) {
    auto next = evaluate(caps);
    std::vector<FeatureReport> changed;
    for (std::size_t i = 0; i < next.size(); ++i) {
        auto const& report = next[i];
        if (i < mReports.size() && mReports[i] == report) continue;
        auto line = formatLine(report);
        if (report.status == FeatureStatus::Failed) log::warn(ctx, line);
        else log::info(ctx, line);
        changed.push_back(report);
    }
    mReports = std::move(next);
    return changed;
}

std::optional<FeatureReport> FeatureHost::find(std::string_view id) const {
    auto it = std::ranges::find(mReports, id, &FeatureReport::id);
    if (it == mReports.end()) return std::nullopt;
    return *it;
}

bool FeatureHost::isEnabled(std::string_view id) const noexcept {
    auto it = std::ranges::find(mReports, id, &FeatureReport::id);
    return it != mReports.end() && it->status == FeatureStatus::Enabled;
}
} // namespace playback
