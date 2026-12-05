#include "playback/platform/android/runtime/AndroidReplayWorld.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace playback::platform::android {

namespace {

constexpr std::string_view kReplayWorldIdPrefix = "__playback_replay_world__";
constexpr std::string_view kDefaultLevelName    = "Playback Replay";

constexpr int32_t kStorageVersion      = 10;
constexpr int32_t kGeneratorFlat       = 2;
constexpr int32_t kGeneratorVoid       = 5;
constexpr int32_t kGameTypeSpectator   = 6;
constexpr int32_t kDifficultyPeaceful  = 0;
constexpr int32_t kPlatformAndroid     = 2;
constexpr int32_t kDaylightCycleLock   = 2;

constexpr std::string_view kFlatWorldLayersVoid =
    R"({"biome_id":1,"block_layers":[{"block_name":"minecraft:air","count":1}],"encoding_version":6,"world_version":"version.post_1_18"})";

constexpr std::string_view kFlatWorldLayersClassic =
    R"({"biome_id":1,"block_layers":[{"block_name":"minecraft:bedrock","count":1},{"block_name":"minecraft:dirt","count":2},{"block_name":"minecraft:grass_block","count":1}],"encoding_version":6,"preset_id":"ClassicFlat","world_version":"version.post_1_18"})";

enum class NbtTag : uint8_t {
    End      = 0,
    Byte     = 1,
    Short    = 2,
    Int      = 3,
    Long     = 4,
    Float    = 5,
    Double   = 6,
    String   = 8,
    List     = 9,
    Compound = 10,
};

class LeNbtWriter {
public:
    void beginCompound(std::string_view name) {
        writeTagHeader(NbtTag::Compound, name);
    }

    void endCompound() {
        mBuffer.push_back(static_cast<uint8_t>(NbtTag::End));
    }

    void writeByte(std::string_view name, uint8_t value) {
        writeTagHeader(NbtTag::Byte, name);
        mBuffer.push_back(value);
    }

    void writeInt(std::string_view name, int32_t value) {
        writeTagHeader(NbtTag::Int, name);
        writeU32(static_cast<uint32_t>(value));
    }

    void writeLong(std::string_view name, int64_t value) {
        writeTagHeader(NbtTag::Long, name);
        writeU64(static_cast<uint64_t>(value));
    }

    void writeFloat(std::string_view name, float value) {
        writeTagHeader(NbtTag::Float, name);
        writeU32(std::bit_cast<uint32_t>(value));
    }

    void writeString(std::string_view name, std::string_view value) {
        writeTagHeader(NbtTag::String, name);
        writeNbtStringPayload(value);
    }

    void writeIntList(std::string_view name, std::initializer_list<int32_t> values) {
        writeTagHeader(NbtTag::List, name);
        mBuffer.push_back(static_cast<uint8_t>(NbtTag::Int));
        writeU32(static_cast<uint32_t>(static_cast<int32_t>(values.size())));
        for (int32_t const v : values) {
            writeU32(static_cast<uint32_t>(v));
        }
    }

    [[nodiscard]] std::vector<uint8_t> takeBytes() {
        return std::move(mBuffer);
    }

private:
    void writeTagHeader(NbtTag tag, std::string_view name) {
        mBuffer.push_back(static_cast<uint8_t>(tag));
        writeNbtStringPayload(name);
    }

    void writeNbtStringPayload(std::string_view text) {
        auto const clampedLen = static_cast<uint16_t>(
            std::min<std::size_t>(text.size(), std::numeric_limits<uint16_t>::max())
        );
        writeU16(clampedLen);
        mBuffer.insert(mBuffer.end(), text.data(), text.data() + clampedLen);
    }

    void writeU16(uint16_t value) {
        mBuffer.push_back(static_cast<uint8_t>(value & 0xFFu));
        mBuffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    }

    void writeU32(uint32_t value) {
        mBuffer.push_back(static_cast<uint8_t>(value & 0xFFu));
        mBuffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
        mBuffer.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
        mBuffer.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
    }

    void writeU64(uint64_t value) {
        for (int shift = 0; shift < 64; shift += 8) {
            mBuffer.push_back(static_cast<uint8_t>((value >> shift) & 0xFFu));
        }
    }

    std::vector<uint8_t> mBuffer;
};

void appendLe32(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

[[nodiscard]] std::filesystem::path utf8ToPath(std::string_view utf8) {
    std::u8string u8(utf8.size(), u8'\0');
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        u8[i] = static_cast<char8_t>(static_cast<unsigned char>(utf8[i]));
    }
    return std::filesystem::path(u8);
}

[[nodiscard]] std::string pathFilenameUtf8(std::filesystem::path const& path) {
    auto const u8 = path.filename().u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

[[nodiscard]] bool isSafeIdChar(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_';
}

[[nodiscard]] bool isSafeWorldFolderName(std::string_view name) noexcept {
    if (name.empty() || name == "." || name == "..") return false;
    return name.find('/') == std::string_view::npos && name.find('\\') == std::string_view::npos;
}

[[nodiscard]] bool writeBytesAtomically(
    std::filesystem::path const& targetPath,
    void const*                  data,
    std::size_t                  size,
    std::string&                 outError
) {
    std::filesystem::path tempPath = targetPath;
    tempPath += ".tmp";

    {
        std::ofstream stream(tempPath, std::ios::binary | std::ios::trunc);
        if (!stream) {
            outError = "Failed to open temporary file for writing";
            return false;
        }
        if (size > 0) {
            stream.write(static_cast<char const*>(data), static_cast<std::streamsize>(size));
        }
        stream.flush();
        if (!stream) {
            std::error_code removeEc;
            std::filesystem::remove(tempPath, removeEc);
            outError = "Failed to write file contents";
            return false;
        }
    }

    std::error_code ec;
    std::filesystem::rename(tempPath, targetPath, ec);
    if (ec) {
        std::error_code removeEc;
        std::filesystem::remove(tempPath, removeEc);
        outError = "Failed to finalize file: " + ec.message();
        return false;
    }
    return true;
}

} // namespace

std::string_view replayWorldIdPrefix() noexcept {
    return kReplayWorldIdPrefix;
}

bool isReplayWorldId(std::string_view levelId) noexcept {
    if (!levelId.starts_with(kReplayWorldIdPrefix)) return false;
    auto const suffix = levelId.substr(kReplayWorldIdPrefix.size());
    if (suffix.empty()) return false;
    return std::all_of(suffix.begin(), suffix.end(), isSafeIdChar);
}

std::string createReplayWorldId() {
    static constexpr char kHexDigits[] = "0123456789abcdef";

    std::random_device device;
    std::mt19937_64    rng(
        (static_cast<uint64_t>(device()) << 32) | static_cast<uint64_t>(device())
    );

    std::array<uint8_t, 16> bytes{};
    uint64_t const          hi = rng();
    uint64_t const          lo = rng();
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[i]     = static_cast<uint8_t>((hi >> (56 - i * 8)) & 0xFFu);
        bytes[8 + i] = static_cast<uint8_t>((lo >> (56 - i * 8)) & 0xFFu);
    }

    // RFC 4122 version 4 UUID bits.
    bytes[6] = static_cast<uint8_t>((bytes[6] & 0x0Fu) | 0x40u);
    bytes[8] = static_cast<uint8_t>((bytes[8] & 0x3Fu) | 0x80u);

    std::string id;
    id.reserve(kReplayWorldIdPrefix.size() + 36);
    id.append(kReplayWorldIdPrefix);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) id.push_back('-');
        id.push_back(kHexDigits[(bytes[i] >> 4) & 0x0Fu]);
        id.push_back(kHexDigits[bytes[i] & 0x0Fu]);
    }
    return id;
}

std::vector<uint8_t> buildReplayLevelDatBytes(AndroidReplayWorldSpec const& spec) {
    std::string_view const levelName = spec.levelName.empty() ? kDefaultLevelName : std::string_view(spec.levelName);
    auto const             nowSecs = std::chrono::duration_cast<std::chrono::seconds>(
                                         std::chrono::system_clock::now().time_since_epoch()
    )
                                         .count();

    LeNbtWriter nbt;
    nbt.beginCompound("");

    // World identity & compatibility metadata (cross-version safe across 1.26.10 - 1.26.66+).
    nbt.writeString("LevelName", levelName);
    nbt.writeInt("StorageVersion", kStorageVersion);
    nbt.writeInt("WorldVersion", 1);
    nbt.writeString("BaseGameVersion", "*");
    nbt.writeString("InventoryVersion", "1.20.0");
    nbt.writeIntList("MinimumCompatibleClientVersion", {1, 20, 0, 0, 0});
    nbt.writeIntList("lastOpenedWithVersion", {1, 20, 0, 0, 0});
    if (spec.networkVersion > 0) {
        nbt.writeInt("NetworkVersion", spec.networkVersion);
    }
    nbt.writeInt("Platform", kPlatformAndroid);
    nbt.writeLong("LastPlayed", static_cast<int64_t>(nowSecs));
    nbt.writeByte("HasUncompleteWorldFileOnDisk", 0);

    // Generator & spawn settings.
    nbt.writeInt("Generator", spec.useVoidGenerator ? kGeneratorVoid : kGeneratorFlat);
    nbt.writeString("FlatWorldLayers", spec.useVoidGenerator ? kFlatWorldLayersVoid : kFlatWorldLayersClassic);
    nbt.writeString("BiomeOverride", "");
    nbt.writeLong("RandomSeed", spec.randomSeed);
    nbt.writeInt("SpawnX", spec.spawnX);
    nbt.writeInt("SpawnY", spec.spawnY);
    nbt.writeInt("SpawnZ", spec.spawnZ);
    nbt.writeInt("NetherScale", 8);
    nbt.writeInt("LimitedWorldOriginX", 0);
    nbt.writeInt("LimitedWorldOriginY", 32767);
    nbt.writeInt("LimitedWorldOriginZ", 0);
    nbt.writeInt("limitedWorldDepth", 16);
    nbt.writeInt("limitedWorldWidth", 16);

    // Spectator / locked replay state.
    nbt.writeInt("GameType", kGameTypeSpectator);
    nbt.writeByte("ForceGameType", 1);
    nbt.writeInt("Difficulty", kDifficultyPeaceful);
    nbt.writeByte("IsHardcore", 0);
    nbt.writeByte("PlayerHasDied", 0);
    nbt.writeLong("Time", spec.timeOfDay);
    nbt.writeLong("currentTick", 0);
    nbt.writeInt("daylightCycle", kDaylightCycleLock);
    nbt.writeFloat("rainLevel", 0.0f);
    nbt.writeFloat("lightningLevel", 0.0f);
    nbt.writeInt("rainTime", 0);
    nbt.writeInt("lightningTime", 0);
    nbt.writeByte("immutableWorld", 1);
    nbt.writeByte("hasBeenLoadedInCreative", 1);
    nbt.writeByte("commandsEnabled", 1);
    nbt.writeByte("cheatsEnabled", 1);
    nbt.writeInt("permissionsLevel", 0);
    nbt.writeInt("playerPermissionsLevel", 1);
    nbt.writeInt("serverChunkTickRange", 4);
    nbt.writeLong("worldStartCount", 0);
    nbt.writeString("prid", "");

    // Single-player offline isolation flags.
    nbt.writeByte("MultiplayerGame", 0);
    nbt.writeByte("MultiplayerGameIntent", 0);
    nbt.writeByte("LANBroadcast", 0);
    nbt.writeByte("LANBroadcastIntent", 0);
    nbt.writeInt("PlatformBroadcastIntent", 0);
    nbt.writeInt("XBLBroadcastIntent", 0);
    nbt.writeByte("useMsaGamertagsOnly", 0);

    // Misc template/editor flags matching Bedrock level.dat schema.
    nbt.writeByte("CenterMapsToOrigin", 0);
    nbt.writeByte("ConfirmedPlatformLockedContent", 0);
    nbt.writeByte("SpawnV1Villagers", 0);
    nbt.writeByte("bonusChestEnabled", 0);
    nbt.writeByte("bonusChestSpawned", 0);
    nbt.writeByte("startWithMapEnabled", 0);
    nbt.writeByte("texturePacksRequired", 0);
    nbt.writeByte("hasLockedBehaviorPack", 0);
    nbt.writeByte("hasLockedResourcePack", 0);
    nbt.writeByte("isFromLockedTemplate", 0);
    nbt.writeByte("isFromWorldTemplate", 0);
    nbt.writeByte("isWorldTemplateOptionLocked", 0);
    nbt.writeByte("isSingleUseWorld", 0);
    nbt.writeByte("isRandomSeedAllowed", 0);
    nbt.writeByte("isCreatedInEditor", 0);
    nbt.writeByte("isExportedFromEditor", 0);
    nbt.writeInt("editorWorldType", 0);
    nbt.writeInt("editorLevelMigrationVersion", 0);
    nbt.writeInt("eduOffer", 0);
    nbt.writeByte("educationFeaturesEnabled", 0);

    // Game rules (exact lowercase Bedrock level.dat names & types).
    nbt.writeByte("dodaylightcycle", 0);
    nbt.writeByte("doweathercycle", 0);
    nbt.writeByte("domobspawning", 0);
    nbt.writeByte("dofiretick", 0);
    nbt.writeByte("tntexplodes", 0);
    nbt.writeByte("doentitydrops", 0);
    nbt.writeByte("dotiledrops", 0);
    nbt.writeInt("randomtickspeed", 0);
    nbt.writeByte("showcoordinates", 0);
    nbt.writeByte("commandblockoutput", 0);
    nbt.writeByte("commandblocksenabled", 0);
    nbt.writeByte("sendcommandfeedback", 0);
    nbt.writeByte("doinsomnia", 0);
    nbt.writeByte("mobgriefing", 0);
    nbt.writeByte("falldamage", 0);
    nbt.writeByte("firedamage", 0);
    nbt.writeByte("drowningdamage", 0);
    nbt.writeByte("freezedamage", 0);
    nbt.writeByte("pvp", 0);
    nbt.writeByte("spawnMobs", 0);
    nbt.writeByte("showdeathmessages", 0);

    // Spectator flight & invulnerability abilities.
    nbt.beginCompound("abilities");
    nbt.writeByte("attackmobs", 0);
    nbt.writeByte("attackplayers", 0);
    nbt.writeByte("build", 0);
    nbt.writeByte("doorsandswitches", 0);
    nbt.writeFloat("flySpeed", 0.05f);
    nbt.writeByte("flying", 1);
    nbt.writeByte("instabuild", 0);
    nbt.writeByte("invulnerable", 1);
    nbt.writeByte("lightning", 0);
    nbt.writeByte("mayfly", 1);
    nbt.writeByte("mine", 0);
    nbt.writeByte("op", 0);
    nbt.writeByte("opencontainers", 0);
    nbt.writeByte("teleport", 0);
    nbt.writeFloat("verticalFlySpeed", 1.0f);
    nbt.writeFloat("walkSpeed", 0.1f);
    nbt.endCompound();

    // Experiments & world policies compounds.
    nbt.beginCompound("experiments");
    nbt.writeByte("experiments_ever_used", 0);
    nbt.writeByte("saved_with_toggled_experiments", 0);
    nbt.endCompound();

    nbt.beginCompound("world_policies");
    nbt.endCompound();

    nbt.endCompound(); // root compound

    std::vector<uint8_t> const payload = nbt.takeBytes();
    std::vector<uint8_t>       result;
    result.reserve(8 + payload.size());
    appendLe32(result, static_cast<uint32_t>(kStorageVersion));
    appendLe32(result, static_cast<uint32_t>(payload.size()));
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}

bool createReplayWorldDirectory(
    std::filesystem::path const&  worldsRoot,
    std::string const&            levelId,
    AndroidReplayWorldSpec const& spec,
    std::string&                  outError
) {
    outError.clear();
    if (worldsRoot.empty()) {
        outError = "Worlds root path is empty";
        return false;
    }
    if (!isSafeWorldFolderName(levelId)) {
        outError = "Invalid replay world folder name";
        return false;
    }

    std::filesystem::path const worldDir = worldsRoot / utf8ToPath(levelId);
    std::filesystem::path const dbDir    = worldDir / "db";

    std::error_code ec;
    std::filesystem::create_directories(dbDir, ec);
    if (ec) {
        outError = "Failed to create replay world directory: " + ec.message();
        return false;
    }

    std::string_view const levelName = spec.levelName.empty() ? kDefaultLevelName : std::string_view(spec.levelName);
    if (!writeBytesAtomically(worldDir / "levelname.txt", levelName.data(), levelName.size(), outError)) {
        return false;
    }

    std::vector<uint8_t> const levelDat = buildReplayLevelDatBytes(spec);
    if (!writeBytesAtomically(worldDir / "level.dat", levelDat.data(), levelDat.size(), outError)) {
        return false;
    }
    if (!writeBytesAtomically(worldDir / "level.dat_old", levelDat.data(), levelDat.size(), outError)) {
        return false;
    }

    return true;
}

std::vector<std::string> findStaleReplayWorldIds(std::filesystem::path const& worldsRoot) {
    std::vector<std::string> staleIds;
    if (worldsRoot.empty()) return staleIds;

    std::error_code ec;
    if (!std::filesystem::exists(worldsRoot, ec) || ec || !std::filesystem::is_directory(worldsRoot, ec) || ec) {
        return staleIds;
    }

    std::filesystem::directory_iterator it(
        worldsRoot,
        std::filesystem::directory_options::skip_permission_denied,
        ec
    );
    if (ec) return staleIds;

    for (auto const& entry : it) {
        std::error_code entryEc;
        if (!entry.is_directory(entryEc) || entryEc) continue;

        std::string name = pathFilenameUtf8(entry.path());
        if (isReplayWorldId(name)) {
            staleIds.push_back(std::move(name));
        }
    }

    std::sort(staleIds.begin(), staleIds.end());
    return staleIds;
}

} // namespace playback::platform::android
