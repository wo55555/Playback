#include "playback/platform/android/mc/WorldConfiguration.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace playback::platform::android::mc {
namespace {

constexpr size_t kMaxPacketBytes = 32u * 1024u * 1024u;

bool fail(std::string* error, char const* message) {
    if (error) *error = message;
    return false;
}

bool validRange(int32_t low, int32_t high) noexcept { return low >= -2048 && low < high && high <= 2048; }

struct Reader {
    std::string_view bytes;

    bool skip(size_t n) {
        if (n > bytes.size()) return false;
        bytes.remove_prefix(n);
        return true;
    }

    bool byte(uint8_t& value) {
        if (bytes.empty()) return false;
        value = static_cast<uint8_t>(bytes.front());
        return skip(1);
    }

    template <typename UInt>
    bool varUint(UInt& value) {
        value = 0;
        for (unsigned shift = 0; shift < sizeof(UInt) * 8; shift += 7) {
            uint8_t b;
            if (!byte(b) || (b & 127u) > (~UInt{0} >> shift)) return false;
            value |= static_cast<UInt>(b & 127u) << shift;
            if (!(b & 128u)) return shift == 0 || b != 0;
        }
        return false;
    }

    bool varInt(int32_t& value) {
        uint32_t raw;
        if (!varUint(raw)) return false;
        value = static_cast<int32_t>(raw >> 1) ^ -static_cast<int32_t>(raw & 1u);
        return true;
    }

    bool identifier(std::string_view& name) {
        uint32_t n;
        if (!varUint(n) || !n || n > 32767 || n > bytes.size()) return false;
        name = bytes.substr(0, n);
        return skip(n)
            && name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:_.-/")
                   == std::string_view::npos;
    }

    bool skipString() {
        uint32_t n;
        return varUint(n) && skip(n);
    }

    // Network little-endian NBT uses ZigZag lengths for lists/arrays and unsigned lengths for strings.
    bool skipTag(uint8_t type, unsigned depth) {
        if (depth > 64) return false;
        int32_t  n;
        uint32_t word;
        uint64_t wide;
        uint8_t  child;
        switch (type) {
        case 1:
            return skip(1);
        case 2:
            return skip(2);
        case 3:
            return varUint(word);
        case 4:
            return varUint(wide);
        case 5:
            return skip(4);
        case 6:
            return skip(8);
        case 7:
            return varInt(n) && n >= 0 && skip(static_cast<size_t>(n));
        case 8:
            return skipString();
        case 9:
        case 11:
        case 12:
            child = type == 11 ? 3 : 4;
            if (type == 9 && (!byte(child) || child > 12)) return false;
            if (!varInt(n) || n < 0 || static_cast<size_t>(n) > bytes.size()) return false;
            for (int32_t i = 0; i < n; ++i) {
                if (!skipTag(child, depth + 1)) return false;
            }
            return true;
        case 10:
            while (byte(child)) {
                if (!child) return true;
                if (!skipString() || !skipTag(child, depth + 1)) return false;
            }
            return false;
        default:
            return false;
        }
    }
};

} // namespace

bool validateStartGamePacket(std::string_view payload, std::string* outError) {
    if (outError) outError->clear();
    if (payload.empty()) return fail(outError, "StartGame: empty payload");
    if (payload.size() > kMaxPacketBytes) return fail(outError, "StartGame: exceeds 32 MiB");
    Reader   in{payload};
    uint64_t unique, runtime;
    int32_t  mode;
    if (!in.varUint(unique) || !in.varUint(runtime) || !in.varInt(mode) || mode < -1 || mode > 6)
        return fail(outError, "StartGame: invalid actor IDs or game mode");
    for (int i = 0; i < 5; ++i) {
        float value;
        if (in.bytes.size() < sizeof(value)) return fail(outError, "StartGame: truncated position or rotation");
        std::memcpy(&value, in.bytes.data(), sizeof(value));
        if (!std::isfinite(value)) return fail(outError, "StartGame: non-finite position or rotation");
        in.skip(sizeof(value));
    }
    return true;
}

bool validateItemRegistryPacket(std::string_view payload, std::string* outError) {
    if (outError) outError->clear();
    if (payload.empty()) return fail(outError, "ItemRegistry: empty payload");
    if (payload.size() > kMaxPacketBytes) return fail(outError, "ItemRegistry: exceeds 32 MiB");
    Reader   in{payload};
    uint32_t count;
    if (!in.varUint(count)) return fail(outError, "ItemRegistry: invalid or truncated item count");
    if (!count || count > 262144) return fail(outError, "ItemRegistry: item count outside 1..262144");
    for (uint32_t i = 0; i < count; ++i) {
        std::string_view name;
        uint8_t          componentBased, root;
        int32_t          version;
        if (!in.identifier(name)) return fail(outError, "ItemRegistry: invalid or truncated item name");
        if (!in.skip(2) || !in.byte(componentBased) || componentBased > 1 || !in.varInt(version))
            return fail(outError, "ItemRegistry: invalid or truncated ID, component flag or version");
        if (!in.byte(root) || root != 10 || !in.skipString() || !in.skipTag(root, 0))
            return fail(outError, "ItemRegistry: malformed or truncated component NBT");
    }
    return in.bytes.empty() || fail(outError, "ItemRegistry: trailing bytes");
}

bool parseDimensionDataPacket(
    std::string_view               payload,
    std::vector<DimensionProfile>& outProfiles,
    std::string*                   outError
) {
    if (outError) outError->clear();
    Reader   in{payload};
    uint32_t count;
    if (payload.size() > kMaxPacketBytes || !in.varUint(count) || count > 4096)
        return fail(outError, "DimensionData: invalid packet size or dimension count");
    std::vector<DimensionProfile>      profiles;
    std::map<std::string_view, size_t> names;
    for (uint32_t i = 0; i < count; ++i) {
        std::string_view name;
        if (!in.identifier(name) || !names.emplace(name, i).second)
            return fail(outError, "DimensionData: invalid or duplicate name");
        auto& profile = profiles.emplace_back();
        profile.name  = name;
        auto& bounds  = profile.bounds;
        if (!in.varInt(bounds.maxY) || !in.varInt(bounds.minY) || !in.varInt(profile.generatorType))
            return fail(outError, "DimensionData: invalid or truncated height or generator");
        if (!validRange(bounds.minY, bounds.maxY) || bounds.minY % 16 || bounds.maxY % 16)
            return fail(outError, "DimensionData: invalid or unaligned height range");
    }
    if (!in.bytes.empty()) return fail(outError, "DimensionData: trailing bytes");
    // The wire has names only. Assign custom IDs in lexical order, independent of packet order.
    int32_t nextId = 3;
    for (auto const& [name, index] : names) {
        auto& p = profiles[index];
        if (name == "minecraft:overworld") p.dimensionId = 0;
        else if (name == "minecraft:nether") p.dimensionId = 1;
        else if (name == "minecraft:the_end") p.dimensionId = 2;
        else {
            p.dimensionId   = nextId++;
            p.bounds.custom = true;
        }
    }
    outProfiles = std::move(profiles);
    return true;
}

bool WorldConfigurationStore::setStartGamePacket(std::string_view payload, std::string* outError) {
    if (!validateStartGamePacket(payload, outError)) return false;
    mStartGame.assign(payload);
    return true;
}

bool WorldConfigurationStore::setItemRegistryPacket(std::string_view payload, std::string* outError) {
    if (!validateItemRegistryPacket(payload, outError)) return false;
    mItemRegistry.assign(payload);
    return true;
}

bool WorldConfigurationStore::setDimensionDataPacket(std::string_view payload, std::string* outError) {
    if (!parseDimensionDataPacket(payload, mProfiles, outError)) return false;
    mDimensionData.assign(payload);
    return true;
}

DimensionHeightBounds WorldConfigurationStore::resolveHeightBounds(
    int32_t                                    id,
    std::optional<std::pair<int32_t, int32_t>> live
) const noexcept {
    if (live && validRange(live->first, live->second)) return {live->first, live->second, id >= 3, false};
    for (auto const& p : mProfiles) {
        if (p.dimensionId == id) return p.bounds;
    }
    if (id == 0) return {};
    if (id == 1) return {0, 128};
    if (id == 2) return {0, 256};
    return {-64, 320, id >= 3, true};
}

std::optional<core::replay::ReplayWorldSpec>
WorldConfigurationStore::buildReplayWorldSpec(game::LaunchWorldRequest const& request, std::string* outError) const {
    if (outError) outError->clear();
    auto const& name = request.worldName;
    if (name.size() > 256 || name.find_first_not_of(' ') == std::string::npos || name == "." || name == ".."
        || std::any_of(name.begin(), name.end(), [](unsigned char c) {
               return c < 32 || c == 127 || c == '/' || c == '\\';
           })) {
        fail(outError, "Invalid replay world name");
        return std::nullopt;
    }
    auto const bounds = resolveHeightBounds(request.initialDimensionId);
    if (bounds.degraded) {
        fail(outError, "Invalid or unregistered initial dimension");
        return std::nullopt;
    }
    if (request.networkVersion < 0) {
        fail(outError, "Invalid network version");
        return std::nullopt;
    }
    core::replay::ReplayWorldSpec spec;
    // Older shared specs leave dimension changes to the post-join transition.
    [&]<typename Spec>(Spec& target) {
        if constexpr (requires { target.initialDimensionId; }) target.initialDimensionId = request.initialDimensionId;
    }(spec);
    spec.levelName = name;
    // LaunchWorldRequest already uses integer block positions. The upper height is exclusive.
    spec.spawnX           = std::clamp(request.spawnX, -30000000, 30000000);
    spec.spawnY           = std::clamp(request.spawnY, bounds.minY, bounds.maxY - 1);
    spec.spawnZ           = std::clamp(request.spawnZ, -30000000, 30000000);
    spec.timeOfDay        = request.worldTime;
    spec.randomSeed       = request.seed;
    spec.useVoidGenerator = request.voidGenerator;
    spec.networkVersion   = request.networkVersion;
    if (request.enableServerResourcePacks) spec.replayFile = request.replayFilePath;
    return spec;
}

} // namespace playback::platform::android::mc
