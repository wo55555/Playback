#include "playback/core/replay/LegacyReplayLoader.h"

#include "nlohmann/json.hpp"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

using json = nlohmann::ordered_json;
using namespace playback::i18n::literals;

constexpr size_t kMaxMetadataBytes  = 2u * 1024u * 1024u;
constexpr size_t kMaxTrackJsonBytes = 32u * 1024u * 1024u;

constexpr std::int64_t kSampleStepTicks       = 20;
constexpr std::int64_t kMaxSynthesizedSamples = 100'000;
constexpr std::int64_t kMaxLegacyTicks        = (kMaxSynthesizedSamples - 1) * kSampleStepTicks;

[[nodiscard]] std::optional<format::PlaybackMeta>
readLegacyMetadata(std::filesystem::path const& archivePath, bool requireMarker, std::string& error) {
    auto const& zip     = ports::zipArchive();
    auto        entry   = zip.readEntryDetailed(archivePath, "metadata.json", kMaxMetadataBytes);
    bool const  oldName = entry.status == ports::ZipEntryReadStatus::NotFound;
    if (oldName) {
        entry = zip.readEntryDetailed(archivePath, "meta.json", kMaxMetadataBytes);
    }
    if (entry.status != ports::ZipEntryReadStatus::Ok) {
        error = entry.error.empty() ? "playback.replayBrowser.problem.missingMetadata"_tr() : entry.error;
        return std::nullopt;
    }
    // Explicit imports historically support a metadata-only baseline. Automatic
    // fallback must also have a positive discriminator for the camera format.
    if (requireMarker && !oldName && !zip.hasEntry(archivePath, "android_track.json")) return std::nullopt;
    try {
        auto meta = format::PlaybackMeta::fromJson(entry.data);
        // The packet reader also discovers unindexed chunks starting at chunk_0.bin.
        if (!meta.chunks.empty() || zip.hasEntry(archivePath, "chunk_0.bin")) {
            error = "Packet replay cannot be loaded as a legacy camera track";
            return std::nullopt;
        }
        if (meta.totalTicks < 0 || meta.totalTicks > kMaxLegacyTicks) {
            error = "Legacy replay totalTicks exceeds the supported range";
            return std::nullopt;
        }
        return meta;
    } catch (std::exception const& e) {
        error = "playback.replayBrowser.problem.invalidMetadata"_tr(e.what());
        return std::nullopt;
    }
}

void synthesizeFallbackBaseline(LegacyReplayData& data) {
    std::int64_t const totalTicks = std::max<std::int64_t>(200, data.totalTicks);
    data.totalTicks               = static_cast<int>(totalTicks);

    if (data.samples.empty()) {
        // kMaxLegacyTicks bounds this count including both endpoints before allocation.
        auto const count = 1 + (totalTicks + kSampleStepTicks - 1) / kSampleStepTicks;
        data.samples.reserve(static_cast<size_t>(count));
        for (std::int64_t tick = 0; tick <= totalTicks; tick += kSampleStepTicks) {
            float const        t     = static_cast<float>(tick) / static_cast<float>(totalTicks);
            float const        angle = t * 6.2831853f * 0.25f;
            LegacyReplaySample sample;
            sample.tick  = static_cast<float>(tick);
            sample.x     = std::cos(angle) * 8.0f;
            sample.y     = 72.0f;
            sample.z     = std::sin(angle) * 8.0f;
            sample.yaw   = angle * 57.29578f;
            sample.pitch = 10.0f;
            sample.fov   = core::camera::kDefaultCameraFov;
            data.samples.push_back(sample);
        }
        if (totalTicks % kSampleStepTicks != 0) {
            auto last = data.samples.back();
            last.tick = static_cast<float>(totalTicks);
            data.samples.push_back(last);
        }
    }

    if (data.entities.empty()) {
        auto const&             first = data.samples.front();
        ports::ReplayEntityInfo recorder;
        recorder.choice   = "";
        recorder.label    = "Recorder";
        recorder.x        = first.x;
        recorder.y        = first.y - core::camera::kPlayerEyeHeight;
        recorder.z        = first.z;
        recorder.height   = 1.8f;
        recorder.player   = true;
        recorder.recorder = true;
        data.entities.push_back(std::move(recorder));
    }

    if (data.players.empty()) {
        for (auto const& ent : data.entities) {
            if (!ent.player) continue;
            data.players.push_back(
                ports::ReplayPlayerInfo{
                    .uuid     = ent.choice,
                    .name     = ent.label,
                    .recorder = ent.recorder,
                    .present  = true,
                }
            );
        }
    }
}

} // namespace

bool isLegacyReplayArchive(std::filesystem::path const& archivePath) {
    std::string error;
    return readLegacyMetadata(archivePath, true, error).has_value();
}

bool loadLegacyReplay(
    std::filesystem::path const& archivePath,
    LegacyReplayData&            outData,
    std::string&                 outError,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion
) {
    outData = {};
    outError.clear();

    std::error_code ec;
    if (!std::filesystem::is_regular_file(archivePath, ec)) {
        outError = ec ? ec.message() : "Replay archive not found";
        return false;
    }

    auto const metadata = readLegacyMetadata(archivePath, false, outError);
    if (!metadata) return false;

    std::string const stem = core::util::pathToUtf8(archivePath.stem());
    try {
        auto const&       meta  = *metadata;
        std::string const name  = (meta.name.empty() || meta.name == "Unnamed") ? stem : meta.name;
        outData.displayName     = meta.worldName.empty() ? name : meta.worldName;
        outData.gameVersion     = meta.gameVersion;
        outData.protocolVersion = meta.protocolVersion;
        outData.totalTicks      = meta.totalTicks;

        int const targetProtocol =
            runtimeProtocolVersion > 0 ? runtimeProtocolVersion : core::format::PlaybackMeta::currentProtocolVersion();
        outData.compatibility      = {};
        outData.compatibility.mode = core::format::classifyReplayCompatibility(
            meta.schemaVersion,
            core::format::PlaybackMeta::SchemaVersion,
            meta.protocolVersion,
            targetProtocol
        );
        if (outData.compatibility.mode == core::format::ReplayCompatibilityMode::Incompatible) {
            std::string const targetGame = runtimeGameVersion.empty() ? core::format::PlaybackMeta::currentGameVersion()
                                                                      : std::string(runtimeGameVersion);
            outError = "playback.replayBrowser.problem.versionMismatch"_tr(meta.gameVersion, targetGame);
            return false;
        }
    } catch (std::exception const& e) {
        outError = "playback.replayBrowser.problem.invalidMetadata"_tr(e.what());
        return false;
    }

    if (auto trackText = ports::zipArchive().readEntry(archivePath, "android_track.json", kMaxTrackJsonBytes)) {
        try {
            auto const  root    = json::parse(*trackText);
            auto const& samples = root.is_object() && root.contains("samples") ? root["samples"] : root;
            if (samples.is_array()) {
                if (samples.size() > 1'000'000) {
                    outError = "Legacy replay contains too many camera samples";
                    return false;
                }
                outData.samples.reserve(samples.size());
                for (auto const& item : samples) {
                    if (!item.is_object()) continue;
                    LegacyReplaySample s;
                    s.tick  = item.value("tick", 0.0f);
                    s.x     = item.value("x", 0.0f);
                    s.y     = item.value("y", 70.0f);
                    s.z     = item.value("z", 0.0f);
                    s.yaw   = item.value("yaw", 0.0f);
                    s.pitch = item.value("pitch", 0.0f);
                    s.fov   = item.value("fov", core::camera::kDefaultCameraFov);
                    outData.samples.push_back(s);
                }
            }
        } catch (std::exception const& e) {
            ports::logWarn(
                "Failed parsing android_track.json in {}: {}",
                core::util::pathToUtf8(archivePath),
                e.what()
            );
        }
    }

    if (auto entText = ports::zipArchive().readEntry(archivePath, "entities.json", kMaxTrackJsonBytes)) {
        try {
            auto const arr = json::parse(*entText);
            if (arr.is_array()) {
                if (arr.size() > 100'000) {
                    outError = "Legacy replay contains too many entities";
                    return false;
                }
                outData.entities.reserve(arr.size());
                for (auto const& item : arr) {
                    if (!item.is_object()) continue;
                    ports::ReplayEntityInfo e;
                    e.choice   = item.value("id", std::string{});
                    e.label    = item.value("name", std::string{});
                    e.x        = item.value("x", 0.0f);
                    e.y        = item.value("y", 0.0f);
                    e.z        = item.value("z", 0.0f);
                    e.player   = item.value("isPlayer", false);
                    e.recorder = item.value("isRecorder", false);
                    e.height   = e.player ? 1.8f : core::camera::kDefaultMobEyeHeight;
                    e.mob      = !e.player;
                    outData.entities.push_back(std::move(e));
                }
            }
        } catch (std::exception const& e) {
            ports::logWarn("Failed parsing entities.json in {}: {}", core::util::pathToUtf8(archivePath), e.what());
        }
    }

    synthesizeFallbackBaseline(outData);
    return true;
}

} // namespace playback::core::replay
