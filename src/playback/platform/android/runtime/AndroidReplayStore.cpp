#include "playback/platform/android/runtime/AndroidReplayStore.h"

#include "nlohmann/json.hpp"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/io/ReplayLibrary.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::platform::android {

namespace {

using json = nlohmann::ordered_json;
using namespace playback::i18n::literals;

constexpr size_t kMaxMetadataBytes  = 2u * 1024u * 1024u;
constexpr size_t kMaxTrackJsonBytes = 32u * 1024u * 1024u;
constexpr size_t kMaxBlobBytes      = 128u * 1024u * 1024u;

[[nodiscard]] std::string sanitizeReplayName(std::string_view input) {
    std::string const raw(input);
    auto const        first = raw.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    auto const  last    = raw.find_last_not_of(" \t\r\n");
    std::string trimmed = raw.substr(first, last - first + 1);

    std::string result;
    result.reserve(trimmed.size());
    for (char ch : trimmed) {
        switch (ch) {
        case '/':
        case '\\':
        case ':':
        case '*':
        case '?':
        case '"':
        case '<':
        case '>':
        case '|':
            continue;
        default:
            if (static_cast<unsigned char>(ch) < 0x20u) continue;
            result.push_back(ch);
            break;
        }
    }
    while (!result.empty() && (result.back() == ' ' || result.back() == '.')) {
        result.pop_back();
    }
    return result;
}

[[nodiscard]] std::string makeTimestampName() {
    auto const now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm    tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    std::ostringstream oss;
    oss << "Recording_" << std::put_time(&tm, "%Y%m%d_%H%M%S");
    return oss.str();
}

[[nodiscard]] std::string makePseudoUuid() {
    auto const ticks = static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count()
    );
    std::ostringstream oss;
    oss << std::hex << std::setfill('0') << std::setw(8) << (ticks & 0xFFFFFFFFu) << '-'
        << std::setw(4) << ((ticks >> 32) & 0xFFFFu) << "-4"
        << std::setw(3) << ((ticks >> 48) & 0x0FFFu) << "-8000-"
        << std::setw(12) << (ticks ^ 0x5a17c0de1234ull);
    return oss.str();
}

[[nodiscard]] state::ReplayBrowserEntry toBrowserEntry(
    io::ReplaySummary summary,
    std::string_view  runtimeGameVersion,
    int               runtimeProtocolVersion
) {
    state::ReplayBrowserEntry entry;
    entry.path              = std::move(summary.path);
    entry.replayId          = std::move(summary.replayId);
    entry.replayName        = std::move(summary.replayName);
    entry.worldName         = std::move(summary.worldName);
    entry.gameVersion       = std::move(summary.gameVersion);
    entry.protocolVersion   = summary.protocolVersion;
    entry.compatibilityMode = summary.compatibilityMode;
    entry.durationTicks     = summary.durationTicks;
    entry.totalTicks        = summary.totalTicks;
    entry.fileSize          = summary.fileSize;
    entry.lastModified      = summary.lastModified;
    entry.canOpen           = summary.canOpen;
    entry.problem           = std::move(summary.problem);

    if (runtimeProtocolVersion > 0 && entry.protocolVersion > 0
        && runtimeProtocolVersion != ports::platformHost().currentProtocolVersion()) {
        entry.compatibilityMode = core::format::classifyReplayCompatibility(
            core::format::PlaybackMeta::SchemaVersion,
            core::format::PlaybackMeta::SchemaVersion,
            entry.protocolVersion,
            runtimeProtocolVersion
        );
        entry.canOpen = (entry.compatibilityMode != core::format::ReplayCompatibilityMode::Incompatible);
        if (entry.canOpen) {
            entry.problem.clear();
        } else {
            entry.problem = "playback.replayBrowser.problem.versionMismatch"_tr(
                entry.gameVersion,
                std::string(runtimeGameVersion)
            );
        }
    }

    return entry;
}

[[nodiscard]] state::ReplayBrowserEntry parseFallbackMetadataEntry(
    std::filesystem::path const& archivePath,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion
) {
    state::ReplayBrowserEntry entry;
    entry.path               = archivePath;
    entry.replayId           = core::util::pathToUtf8(archivePath.filename());
    std::string const stem   = core::util::pathToUtf8(archivePath.stem());

    std::error_code ec;
    entry.fileSize = std::filesystem::file_size(archivePath, ec);
    if (ec) {
        entry.fileSize = 0;
        ec.clear();
    }
    entry.lastModified = std::filesystem::last_write_time(archivePath, ec);
    if (ec) {
        entry.lastModified = {};
    }

    std::string metaErr;
    auto        metaText = ports::zipArchive().readEntry(archivePath, "metadata.json", kMaxMetadataBytes, &metaErr);
    if (!metaText) {
        metaText = ports::zipArchive().readEntry(archivePath, "meta.json", kMaxMetadataBytes, &metaErr);
    }
    if (!metaText) {
        entry.replayName = stem;
        entry.problem    = metaErr.empty() ? "playback.replayBrowser.problem.missingMetadata"_tr() : metaErr;
        return entry;
    }

    try {
        auto meta                 = core::format::PlaybackMeta::fromJson(*metaText);
        entry.replayName          = (meta.name.empty() || meta.name == "Unnamed") ? stem : std::move(meta.name);
        entry.worldName           = std::move(meta.worldName);
        entry.gameVersion         = std::move(meta.gameVersion);
        entry.protocolVersion     = meta.protocolVersion;
        entry.totalTicks          = meta.totalTicks;
        entry.durationTicks       = meta.totalTicks;
        int const targetProtocol  = runtimeProtocolVersion > 0 ? runtimeProtocolVersion
                                                               : core::format::PlaybackMeta::currentProtocolVersion();
        entry.compatibilityMode   = core::format::classifyReplayCompatibility(
            meta.schemaVersion,
            core::format::PlaybackMeta::SchemaVersion,
            meta.protocolVersion,
            targetProtocol
        );
        entry.canOpen = (entry.compatibilityMode != core::format::ReplayCompatibilityMode::Incompatible);
        if (!entry.canOpen) {
            std::string const targetGame = runtimeGameVersion.empty()
                                             ? core::format::PlaybackMeta::currentGameVersion()
                                             : std::string(runtimeGameVersion);
            entry.problem                = "playback.replayBrowser.problem.versionMismatch"_tr(
                entry.gameVersion,
                targetGame
            );
        }
    } catch (std::exception const& e) {
        entry.replayName = stem;
        entry.problem    = "playback.replayBrowser.problem.invalidMetadata"_tr(e.what());
    }
    return entry;
}

void synthesizeFallbackBaseline(AndroidReplayData& data) {
    int const totalTicks = std::max(200, data.entry.totalTicks > 0 ? data.entry.totalTicks : data.entry.durationTicks);
    data.entry.totalTicks    = totalTicks;
    data.entry.durationTicks = totalTicks;

    if (data.samples.empty()) {
        int const stepTicks = 20;
        for (int tick = 0; tick <= totalTicks; tick += stepTicks) {
            float const t     = static_cast<float>(tick) / static_cast<float>(std::max(1, totalTicks));
            float const angle = t * 6.2831853f * 0.25f;
            AndroidRecordedSample sample;
            sample.tick        = tick;
            sample.x           = std::cos(angle) * 8.0f;
            sample.y           = 72.0f;
            sample.z           = std::sin(angle) * 8.0f;
            sample.yaw         = angle * 57.29578f;
            sample.pitch       = 10.0f;
            sample.fov         = 70.0f;
            sample.timeOfDay   = 6000;
            sample.packetCount = 0;
            data.samples.push_back(sample);
        }
        if (data.samples.back().tick != totalTicks) {
            auto last = data.samples.back();
            last.tick = totalTicks;
            data.samples.push_back(last);
        }
    }

    if (data.entities.empty()) {
        auto const&           first = data.samples.front();
        AndroidRecordedEntity recorder;
        recorder.id         = "";
        recorder.name       = "Recorder";
        recorder.x          = first.x;
        recorder.y          = first.y - 1.62f;
        recorder.z          = first.z;
        recorder.isPlayer   = true;
        recorder.isRecorder = true;
        data.entities.push_back(std::move(recorder));
    }
}

[[nodiscard]] std::string buildMetadataJson(AndroidReplayData const& data, std::string_view replayUuid) {
    int const totalTicks =
        std::max(1, data.entry.totalTicks > 0 ? data.entry.totalTicks : data.entry.durationTicks);

    json chunks = json::object();
    chunks["0"] = json{
        {"duration",          totalTicks},
        {"forcePlaySnapshot", false     },
    };

    json meta{
        {"schemaVersion",   1                                                             },
        {"replayUuid",      std::string(replayUuid)                                       },
        {"name",            data.entry.replayName.empty() ? "Unnamed" : data.entry.replayName},
        {"worldName",       data.entry.worldName                                          },
        {"totalTicks",      totalTicks                                                    },
        {"gameVersion",     data.entry.gameVersion                                        },
        {"protocolVersion", data.entry.protocolVersion                                    },
        {"chunks",          std::move(chunks)                                             },
    };
    return meta.dump();
}

[[nodiscard]] std::string buildTrackJson(std::vector<AndroidRecordedSample> const& samples) {
    json arr = json::array();
    for (auto const& s : samples) {
        arr.push_back(json{
            {"tick",        s.tick       },
            {"x",           s.x          },
            {"y",           s.y          },
            {"z",           s.z          },
            {"yaw",         s.yaw        },
            {"pitch",       s.pitch      },
            {"fov",         s.fov        },
            {"timeOfDay",   s.timeOfDay  },
            {"packetCount", s.packetCount},
        });
    }
    return json{{"version", 1}, {"samples", std::move(arr)}}.dump();
}

[[nodiscard]] std::string buildEntitiesJson(std::vector<AndroidRecordedEntity> const& entities) {
    json arr = json::array();
    for (auto const& e : entities) {
        arr.push_back(json{
            {"id",         e.id        },
            {"name",       e.name      },
            {"x",          e.x         },
            {"y",          e.y         },
            {"z",          e.z         },
            {"isPlayer",   e.isPlayer  },
            {"isRecorder", e.isRecorder},
        });
    }
    return arr.dump();
}

} // namespace

state::ReplayBrowserSnapshot AndroidReplayStore::scanReplays(
    std::filesystem::path const& replaysDir,
    std::string_view             runtimeGameVersion,
    int                          runtimeProtocolVersion,
    std::uint64_t                revision
) {
    state::ReplayBrowserSnapshot snapshot;
    snapshot.revision = revision;

    auto summaries = io::ReplayLibrary::loadReplays(replaysDir);
    snapshot.replays.reserve(summaries.size());
    for (auto& summary : summaries) {
        snapshot.replays.push_back(toBrowserEntry(std::move(summary), runtimeGameVersion, runtimeProtocolVersion));
    }
    return snapshot;
}

bool AndroidReplayStore::loadReplay(
    std::filesystem::path const& archivePath,
    AndroidReplayData&           outData,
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

    if (auto summary = io::ReplayLibrary::findReplay(core::util::pathToUtf8(archivePath))) {
        outData.entry = toBrowserEntry(std::move(*summary), runtimeGameVersion, runtimeProtocolVersion);
    } else {
        outData.entry = parseFallbackMetadataEntry(archivePath, runtimeGameVersion, runtimeProtocolVersion);
    }
    if (!outData.entry.canOpen) {
        outError = outData.entry.problem.empty() ? "Invalid replay archive" : outData.entry.problem;
        return false;
    }

    if (auto trackText = ports::zipArchive().readEntry(archivePath, "android_track.json", kMaxTrackJsonBytes)) {
        try {
            auto const root    = json::parse(*trackText);
            auto const samples = root.is_object() && root.contains("samples") ? root["samples"] : root;
            if (samples.is_array()) {
                outData.samples.reserve(samples.size());
                for (auto const& item : samples) {
                    if (!item.is_object()) continue;
                    AndroidRecordedSample s;
                    s.tick        = item.value("tick", 0);
                    s.x           = item.value("x", 0.0f);
                    s.y           = item.value("y", 70.0f);
                    s.z           = item.value("z", 0.0f);
                    s.yaw         = item.value("yaw", 0.0f);
                    s.pitch       = item.value("pitch", 0.0f);
                    s.fov         = item.value("fov", 70.0f);
                    s.timeOfDay   = item.value("timeOfDay", 6000);
                    s.packetCount = item.value("packetCount", 0u);
                    outData.samples.push_back(s);
                }
            }
        } catch (std::exception const& e) {
            ports::logWarn("Failed parsing android_track.json in {}: {}", core::util::pathToUtf8(archivePath), e.what());
        }
    }

    if (auto entText = ports::zipArchive().readEntry(archivePath, "entities.json", kMaxTrackJsonBytes)) {
        try {
            auto const arr = json::parse(*entText);
            if (arr.is_array()) {
                outData.entities.reserve(arr.size());
                for (auto const& item : arr) {
                    if (!item.is_object()) continue;
                    AndroidRecordedEntity e;
                    e.id         = item.value("id", std::string{});
                    e.name       = item.value("name", std::string{});
                    e.x          = item.value("x", 0.0f);
                    e.y          = item.value("y", 0.0f);
                    e.z          = item.value("z", 0.0f);
                    e.isPlayer   = item.value("isPlayer", false);
                    e.isRecorder = item.value("isRecorder", false);
                    outData.entities.push_back(std::move(e));
                }
            }
        } catch (std::exception const& e) {
            ports::logWarn("Failed parsing entities.json in {}: {}", core::util::pathToUtf8(archivePath), e.what());
        }
    }

    if (auto packetBlob = ports::zipArchive().readEntry(archivePath, "packets.bin", kMaxBlobBytes)) {
        outData.rawPacketBlob.assign(packetBlob->begin(), packetBlob->end());
    }

    synthesizeFallbackBaseline(outData);
    return true;
}

bool AndroidReplayStore::saveRecordedReplay(
    std::filesystem::path const& replaysDir,
    AndroidReplayData const&     data,
    std::vector<uint8_t> const&  thumbnailPngBytes,
    std::filesystem::path&       outArchivePath,
    std::string&                 outError
) {
    outArchivePath.clear();
    outError.clear();

    std::error_code ec;
    std::filesystem::create_directories(replaysDir, ec);
    if (ec && !std::filesystem::is_directory(replaysDir)) {
        outError = ec.message();
        return false;
    }

    std::string baseName = sanitizeReplayName(data.entry.replayName);
    if (baseName.empty()) {
        baseName = makeTimestampName();
    }

    auto candidate = replaysDir / core::util::utf8ToPath(baseName + ".playback");
    int  suffix    = 1;
    while (std::filesystem::exists(candidate, ec)) {
        candidate = replaysDir / core::util::utf8ToPath(baseName + " (" + std::to_string(suffix++) + ").playback");
    }

    AndroidReplayData normalized = data;
    normalized.entry.replayName  = baseName;
    if (normalized.entry.totalTicks <= 0 && !normalized.samples.empty()) {
        normalized.entry.totalTicks = std::max(1, normalized.samples.back().tick);
    }
    if (normalized.entry.totalTicks <= 0) {
        normalized.entry.totalTicks = 1;
    }
    normalized.entry.durationTicks = normalized.entry.totalTicks;

    std::string const metaJson     = buildMetadataJson(normalized, makePseudoUuid());
    std::string const trackJson    = buildTrackJson(normalized.samples);
    std::string const entitiesJson = buildEntitiesJson(normalized.entities);

    std::vector<ports::ZipWriteEntry> entries;
    entries.push_back({"metadata.json", std::vector<uint8_t>(metaJson.begin(), metaJson.end())});
    entries.push_back({"android_track.json", std::vector<uint8_t>(trackJson.begin(), trackJson.end())});
    entries.push_back({"entities.json", std::vector<uint8_t>(entitiesJson.begin(), entitiesJson.end())});
    if (!thumbnailPngBytes.empty()) {
        entries.push_back({"icon.png", thumbnailPngBytes});
    }
    if (!normalized.rawPacketBlob.empty()) {
        entries.push_back({"packets.bin", normalized.rawPacketBlob});
    }

    if (!ports::zipArchive().writeArchive(candidate, entries, outError)) {
        return false;
    }

    outArchivePath = std::move(candidate);
    return true;
}

bool AndroidReplayStore::renameReplay(
    std::filesystem::path const& archivePath,
    std::string const&           newName,
    std::string&                 outError
) {
    io::ReplaySummary summary;
    summary.path = archivePath;
    return io::ReplayLibrary::renameReplay(summary, newName, outError);
}

bool AndroidReplayStore::deleteReplays(std::vector<std::filesystem::path> const& paths, std::string& outError) {
    outError.clear();
    bool allRemoved = true;
    for (auto const& path : paths) {
        io::ReplaySummary summary;
        summary.path = path;
        std::string singleError;
        if (!io::ReplayLibrary::deleteReplay(summary, singleError)) {
            allRemoved = false;
            if (outError.empty()) {
                outError = std::move(singleError);
            }
        }
    }
    return allRemoved;
}

std::string AndroidReplayStore::readThumbnailPng(std::filesystem::path const& archivePath) {
    return io::ReplayLibrary::readThumbnailPng(archivePath);
}

} // namespace playback::platform::android
