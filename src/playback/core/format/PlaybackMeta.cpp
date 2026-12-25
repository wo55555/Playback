#include "playback/core/format/PlaybackMeta.h"

#include "playback/core/format/PlaybackArchiveLimits.h"
#include "playback/utils/Log.h"

#include "nlohmann/json.hpp"

#include <cstdint>
#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

namespace playback::core::format {

namespace {

nlohmann::ordered_json chunkMetaToJson(PlaybackChunkMeta const& meta) {
    return {
        {"duration",          meta.duration         },
        {"forcePlaySnapshot", meta.forcePlaySnapshot}
    };
}

nlohmann::ordered_json metaToJson(PlaybackMeta const& meta) {
    auto chunks = nlohmann::ordered_json::object();
    for (auto const& [chunkName, chunkMeta] : meta.chunks) {
        chunks[chunkName] = chunkMetaToJson(chunkMeta);
    }

    nlohmann::ordered_json json{
        {"schemaVersion",   meta.schemaVersion  },
        {"replayUuid",      meta.replayUuid     },
        {"name",            meta.name           },
        {"worldName",       meta.worldName      },
        {"totalTicks",      meta.totalTicks     },
        {"gameVersion",     meta.gameVersion    },
        {"protocolVersion", meta.protocolVersion},
    };
    if (meta.storageVersion > 0) {
        json["storageVersion"] = meta.storageVersion;
    }
    json["chunks"] = std::move(chunks);

    return json;
}

int readNonnegativeInt(nlohmann::ordered_json const& value, char const* field) {
    if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<std::int64_t>() < 0)
        || value.get<std::uint64_t>() > (std::numeric_limits<int>::max)()) {
        throw std::invalid_argument(std::format("Playback metadata {} must be an integer in [0, INT_MAX]", field));
    }
    return value.get<int>();
}

PlaybackChunkMeta chunkMetaFromJson(nlohmann::ordered_json const& json) {
    return PlaybackChunkMeta{
        readNonnegativeInt(json.at("duration"), "duration"),
        json.at("forcePlaySnapshot").get<bool>()
    };
}

PlaybackMeta metaFromJson(nlohmann::ordered_json const& json) {
    PlaybackMeta meta;
    auto const   schemaIt = json.find("schemaVersion");
    if (schemaIt == json.end() || !schemaIt->is_number_integer()) {
        throw std::invalid_argument("Playback metadata schemaVersion must be an integer");
    }
    int const schemaVersion = readNonnegativeInt(*schemaIt, "schemaVersion");
    if (schemaVersion != PlaybackMeta::SchemaVersion) {
        throw std::invalid_argument(std::format("Unsupported playback metadata schemaVersion: {}", schemaVersion));
    }
    meta.schemaVersion = schemaVersion;
    if (auto const it = json.find("replayUuid"); it != json.end() && it->is_string()) {
        meta.replayUuid = it->get<std::string>();
    }
    meta.name       = json.at("name").get<std::string>();
    meta.worldName  = json.at("worldName").get<std::string>();
    meta.totalTicks = readNonnegativeInt(json.at("totalTicks"), "totalTicks");
    if (auto const it = json.find("gameVersion"); it != json.end() && it->is_string()) {
        meta.gameVersion = it->get<std::string>();
    }
    if (auto const it = json.find("protocolVersion"); it != json.end() && it->is_number_integer()) {
        meta.protocolVersion = it->get<int>();
    }
    if (auto const it = json.find("storageVersion"); it != json.end() && it->is_number_integer()) {
        meta.storageVersion = it->get<int>();
    }

    auto const& chunks = json.at("chunks");
    if (!chunks.is_object()) {
        throw std::invalid_argument("Playback metadata chunks must be an object");
    }

    std::int64_t runningTick = 0;
    for (auto it = chunks.begin(); it != chunks.end(); ++it) {
        auto const chunk = chunkMetaFromJson(it.value());
        if (!tryAddCheckedDurationMs(runningTick, chunk.duration)) {
            throw std::invalid_argument("Playback metadata chunk durations exceed INT_MAX");
        }
        meta.chunks.insert_or_assign(it.key(), chunk);
    }
    return meta;
}

} // namespace

PlaybackMeta PlaybackMeta::fromJson(std::string_view json) {
    auto j = nlohmann::ordered_json::parse(json);
    return metaFromJson(j);
}

std::string PlaybackMeta::currentGameVersion() { return game::system::gameVersion(game::activeContext()); }

int PlaybackMeta::currentProtocolVersion() { return game::system::protocolVersion(game::activeContext()); }

ReplayVersionInfo PlaybackMeta::versionInfo() const {
    return ReplayVersionInfo{
        .schemaVersion   = schemaVersion,
        .protocolVersion = protocolVersion,
        .storageVersion  = storageVersion,
        .gameVersion     = gameVersion,
    };
}

ReplayCompatibilityMode PlaybackMeta::compatibilityWithRuntime() const {
    return classifyReplayCompatibility(schemaVersion, SchemaVersion, protocolVersion, currentProtocolVersion());
}

bool PlaybackMeta::isCompatibleWithRuntime() const {
    return compatibilityWithRuntime() != ReplayCompatibilityMode::Incompatible;
}

std::string PlaybackMeta::toJson() const { return metaToJson(*this).dump(); }

} // namespace playback::core::format
