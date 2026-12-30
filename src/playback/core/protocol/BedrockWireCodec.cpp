#include "playback/core/protocol/BedrockWireCodec.h"

#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include <bit>
#include <cmath>
#include <cstring>
#include <map>

namespace playback::core::protocol {

namespace {

constexpr size_t kMaxPacketBytes = 32u * 1024u * 1024u;

bool fail(std::string* error, char const* message) {
    if (error) *error = message;
    return false;
}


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

    bool flag(bool& value) {
        uint8_t b{};
        if (!byte(b) || b > 1) return false;
        value = b != 0;
        return true;
    }

    template <class T>
    bool fixed(T& out) {
        if (bytes.size() < sizeof(T)) return false;
        uint64_t v{};
        for (size_t i = 0; i < sizeof(T); ++i) v |= uint64_t(static_cast<uint8_t>(bytes[i])) << (i * 8);
        out = static_cast<T>(v);
        return skip(sizeof(T));
    }
    bool data(std::string_view& out) {
        uint32_t n;
        if (!varUint(n) || n > bytes.size()) return false;
        out = bytes.substr(0, n);
        return skip(n);
    }
    bool heightMap(SubChunkHeightMap& map, bool legacy, bool observed) {
        if (!byte(map.type) || map.type > 4) return false;
        if (legacy) {
            if (map.type != 1) return true;
            if (bytes.size() < 256) return false;
            map.bytes.assign(bytes.substr(0, 256));
            return skip(256);
        }
        bool present;
        if (!flag(present)) return false;
        if (!present) return true;
        map.bytes.reserve(256);
        for (int i = 0; i < 16; ++i) {
            std::string_view row;
            if (!data(row) || row.size() > 16 || (!observed && row.size() != 16)) return false;
            map.bytes.append(row);
            map.bytes.append(16 - row.size(), '\0');
        }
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
        auto value = readFloat(in.bytes);
        if (!value) return fail(outError, "StartGame: truncated position or rotation");
        if (!std::isfinite(*value)) return fail(outError, "StartGame: non-finite position or rotation");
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
        if (!DimensionHeightBounds::validRange(bounds.minY, bounds.maxY) || bounds.minY % 16 || bounds.maxY % 16)
            return fail(outError, "DimensionData: invalid or unaligned height range");
    }
    if (!in.bytes.empty()) return fail(outError, "DimensionData: trailing bytes");
    // The wire has names only. Assign custom IDs in lexical order, independent of packet order.
    int32_t nextId = kFirstCustomDimensionId;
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

namespace {
namespace ids = PacketIds;
bool validUnique(int64_t id) { return id != 0 && id != -1; }
bool validRuntime(uint64_t id) { return id != 0 && id != UINT64_MAX; }

void appendVarUInt(std::string& bytes, uint64_t value) {
    while (value >= 128) {
        bytes.push_back(static_cast<char>((value & 127) | 128));
        value >>= 7;
    }
    bytes.push_back(static_cast<char>(value));
}

template <class T>
void appendFixed(std::string& b, T v) {
    for (size_t i = 0; i < sizeof(T); ++i) b.push_back(static_cast<char>(uint64_t(v) >> (i * 8)));
}
void appendInt(std::string& b, int32_t v) { appendVarUInt(b, (uint32_t(v) << 1) ^ (v < 0 ? UINT32_MAX : 0u)); }
bool validEntry(SubChunkPacket const& p, SubChunkEntry const& e) {
    return e.result <= 6 && (!e.blobId || p.cacheEnabled)
        && (e.result != 1 || (p.cacheEnabled ? e.blobId.has_value() : e.payload && !e.payload->empty()))
        && std::in_range<int32_t>(int64_t(p.originX) + e.dx) && std::in_range<int32_t>(int64_t(p.originY) + e.dy)
        && std::in_range<int32_t>(int64_t(p.originZ) + e.dz);
}
bool readLevel(Reader r, LevelChunkPacket& s) {

    if (!r.varInt(s.chunkX) || !r.varInt(s.chunkZ) || !r.varInt(s.dimensionId) || !r.varUint(s.subChunkCount))
        return false;
    auto body = [&](Reader in, bool cereal) {
        s.limit.reset();
        s.blobHashes.clear();
        if (cereal) {
            bool    hasLimit{};
            int32_t limit{};
            if (!in.flag(hasLimit) || (hasLimit && !in.varInt(limit))) return false;
            if (hasLimit && limit != -1) {
                if (!std::in_range<uint16_t>(limit)) return false;
                s.limit = static_cast<uint16_t>(limit);
            }
        } else if (s.subChunkCount == UINT32_MAX - 1u && !in.fixed(s.limit.emplace())) return false; // LE uint16 limit
        if (!in.flag(s.cacheEnabled)) return false;
        if (cereal || s.cacheEnabled) {
            uint32_t hashes{};
            if (!in.varUint(hashes) || s.cacheEnabled != (hashes != 0) || hashes > in.bytes.size() / 8) return false;
            s.blobHashes.resize(hashes);
            for (auto& hash : s.blobHashes)
                if (!in.fixed(hash)) return false;
        }
        if (!in.data(s.payload) || (!s.cacheEnabled && s.payload.empty())) return false;
        return in.bytes.empty() || (cereal && in.flag(s.clientBiomeUpdate.emplace()) && in.bytes.empty());
    };
    // Native cereal versions encode a separate optional limit and an unconditional hash vector.
    return body(r, false) || (s.subChunkCount < UINT32_MAX - 1u && body(r, true));
}

// Capture needs to see cache-dependent and incomplete entries to classify them.
// Strict decoding for injection still requires complete rows and consistent cache metadata.
bool readSub(Reader r, SubChunkPacket& s, bool legacy, bool observed = false) {
    s.legacy = legacy;
    uint32_t n{};
    if (!r.flag(s.cacheEnabled) || !r.varInt(s.dimensionId)) return false;
    if (legacy) {
        int32_t count{};
        if (!r.varInt(s.originX) || !r.varInt(s.originY) || !r.varInt(s.originZ) || !r.fixed(count) || count < 0)
            return false;
        n = static_cast<uint32_t>(count);
    } else if (!r.fixed(s.originX) || !r.fixed(s.originY) || !r.fixed(s.originZ) || !r.varUint(n)) {
        return false;
    }
    if (!n || n > 8192 || n > r.bytes.size() / (legacy ? 6 : 10)) return false;
    s.entries.reserve(n);
    bool anyBlob{};
    for (uint32_t i = 0; i < n; ++i) {
        auto& e      = s.entries.emplace_back();
        auto& result = e.result;
        if (!r.fixed(e.dx) || !r.fixed(e.dy) || !r.fixed(e.dz) || !r.byte(result) || result > 6) return false;
        bool hasData = !s.cacheEnabled || result != 6; // Legacy cached SuccessAllAir omits the string.
        bool hasBlob = s.cacheEnabled;
        if ((!legacy && !r.flag(hasData)) || (hasData && !r.data(e.payload.emplace()))
            || !r.heightMap(e.heightMap, legacy, observed) || !r.heightMap(e.renderHeightMap, legacy, observed)
            || (!legacy && !r.flag(hasBlob))
            || (hasBlob && ((!observed && !s.cacheEnabled) || !r.fixed(e.blobId.emplace()))))
            return false;
        if (observed) {
            if (!std::in_range<int32_t>(int64_t(s.originX) + e.dx) || !std::in_range<int32_t>(int64_t(s.originY) + e.dy)
                || !std::in_range<int32_t>(int64_t(s.originZ) + e.dz))
                return false;
        } else if (!validEntry(s, e)) return false;
        anyBlob |= hasBlob;
    }
    return r.bytes.empty() && (observed || anyBlob == s.cacheEnabled);
}


void copyHeightMap(SubChunkHeightMap const& source, uint8_t& type, std::optional<std::array<int8_t, 256>>& data) {
    type = source.type;
    if (!source.bytes.empty()) std::memcpy(data.emplace().data(), source.bytes.data(), 256);
}
void appendFloat(std::string& bytes, float value) { appendFixed(bytes, std::bit_cast<uint32_t>(value)); }

} // namespace
std::optional<uint64_t> readVarUInt(std::string_view& bytes) {
    Reader   in{bytes};
    uint64_t value;
    if (!in.varUint(value)) return {};
    bytes = in.bytes;
    return value;
}
std::optional<float> readFloat(std::string_view& bytes) {
    Reader   in{bytes};
    uint32_t bits;
    if (!in.fixed(bits)) return {};
    bytes = in.bytes;
    return std::bit_cast<float>(bits);
}

std::optional<std::pair<int32_t, int32_t>> parseBlockUpdateColumn(uint16_t id, std::string_view bytes) {
    Reader   in{bytes};
    int32_t  x, z;
    uint32_t y;
    if (!in.varInt(x) || !in.varUint(y) || !in.varInt(z)) return {};
    if (id != ids::UpdateBlock && id != ids::UpdateBlockSynced && id != ids::BlockActorData
        && id != ids::UpdateSubChunkBlocks)
        return {};
    return std::pair{x >> 4, z >> 4};
}

std::optional<LevelChunkPacket> parseLevelChunkPacket(std::string_view bytes) {
    LevelChunkPacket p;
    if (bytes.size() > kMaxPacketBytes || !readLevel({bytes}, p)) return {};
    return p;
}

std::optional<SubChunkPacket> parseSubChunkPacket(std::string_view bytes) {
    if (bytes.size() > kMaxPacketBytes) return {};
    SubChunkPacket p;
    if (!readSub({bytes}, p, false)) {
        p = {};
        if (!readSub({bytes}, p, true)) return {};
    }
    return p;
}

bool parseSubChunkPacket(std::string_view payload, DecodedSubChunkPacket& out) {
    if (payload.size() > kMaxPacketBytes) return false;
    SubChunkPacket packet;
    if (!readSub({payload}, packet, false, true)) {
        packet = {};
        if (!readSub({payload}, packet, true)) return false;
    }
    DecodedSubChunkPacket
        decoded{packet.dimensionId, packet.originX, packet.originY, packet.originZ, packet.cacheEnabled, {}};
    decoded.entries.reserve(packet.entries.size());
    for (auto const& entry : packet.entries) {
        auto& data = decoded.entries.emplace_back();
        data.coord =
            {decoded.dimension, decoded.centerX + entry.dx, decoded.centerY + entry.dy, decoded.centerZ + entry.dz};
        data.result = entry.result;
        if (entry.payload) data.serializedSubChunk.emplace(*entry.payload);
        data.blobId = entry.blobId;
        copyHeightMap(entry.heightMap, data.heightMapType, data.heightMapData);
        copyHeightMap(entry.renderHeightMap, data.renderHeightMapType, data.renderHeightMapData);
    }
    out = std::move(decoded);
    return true;
}

format::SerializedPacket
encodeLevelChunkPacket(int32_t x, int32_t z, int32_t dim, std::string_view payload, std::optional<uint16_t> limit) {
    if (payload.empty() || payload.size() > kMaxPacketBytes) return {};
    format::SerializedPacket packet{ids::FullChunkData, {}};
    auto&                    b = packet.payload;
    for (auto v : {x, z, dim}) appendInt(b, v);
    appendVarUInt(b, limit ? UINT32_MAX - 1 : UINT32_MAX);
    if (limit) appendFixed(b, *limit);
    b.push_back(0);
    appendVarUInt(b, payload.size());
    if (payload.size() > kMaxPacketBytes - b.size()) return {};
    b.append(payload);
    return packet;
}

format::SerializedPacket encodeSubChunkPacket(SubChunkPacket const& p) {
    if (p.entries.empty() || p.entries.size() > 8192) return {};
    format::SerializedPacket packet{ids::SubChunkPacket, {}};
    auto&                    b = packet.payload;
    b.push_back(p.cacheEnabled);
    appendInt(b, p.dimensionId);
    for (auto v : {p.originX, p.originY, p.originZ}) {
        if (p.legacy) appendInt(b, v);
        else appendFixed(b, v);
    }
    if (p.legacy) appendFixed(b, uint32_t(p.entries.size()));
    else appendVarUInt(b, p.entries.size());
    bool anyBlob{};
    for (auto const& e : p.entries) {
        if (!validEntry(p, e)) return {};
        appendFixed(b, e.dx);
        appendFixed(b, e.dy);
        appendFixed(b, e.dz);
        appendFixed(b, e.result);
        bool const data = p.legacy ? !p.cacheEnabled || e.result != 6 : e.payload.has_value();
        if (!p.legacy) b.push_back(data);
        if (data) {
            auto value = e.payload.value_or(std::string_view{});
            if (b.size() > kMaxPacketBytes || value.size() > kMaxPacketBytes - b.size()) return {};
            appendVarUInt(b, value.size());
            b.append(value);
        } else if (e.payload && !e.payload->empty()) return {};
        for (auto map : {&e.heightMap, &e.renderHeightMap}) {
            bool const present = !map->bytes.empty();
            if (map->type > 4 || (present && map->bytes.size() != 256) || (p.legacy && present != (map->type == 1)))
                return {};
            b.push_back(static_cast<char>(map->type));
            if (p.legacy) b.append(map->bytes);
            else {
                b.push_back(present);
                if (present)
                    for (size_t i = 0; i < 256; i += 16) {
                        b.push_back(16);
                        b.append(map->bytes, i, 16);
                    }
            }
        }
        if (!p.legacy) b.push_back(e.blobId.has_value());
        else if (p.cacheEnabled != e.blobId.has_value()) return {};
        if (e.blobId) {
            anyBlob = true;
            appendFixed(b, *e.blobId);
        }
        if (b.size() > kMaxPacketBytes) return {};
    }
    if (anyBlob != p.cacheEnabled) return {};
    return packet;
}

uint8_t quantizeAngleByte(float degrees) noexcept {
    if (!std::isfinite(degrees)) return 0;
    float const steps = std::floor(std::fmod(degrees, 360.0f) * 256.0f / 360.0f);
    return static_cast<uint8_t>(static_cast<int>(steps));
}

bool isValidMoveSample(format::EntityMoveSample const& s) noexcept {
    return validUnique(s.actorUniqueId) && std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.z)
        && std::isfinite(s.pitch) && std::isfinite(s.yaw) && std::isfinite(s.headYaw) && std::isfinite(s.bodyYaw);
}

format::SerializedPacket encodeRemoveActorPacket(int64_t id) {
    if (!validUnique(id)) return {};
    format::SerializedPacket packet{ids::RemoveActor, {}};
    appendVarUInt(packet.payload, (static_cast<uint64_t>(id) << 1) ^ (id < 0 ? UINT64_MAX : 0));
    return packet;
}

format::SerializedPacket encodeMoveActorAbsolutePacket(format::EntityMoveSample const& s, uint64_t runtimeId) {
    if (!isValidMoveSample(s) || !validRuntime(runtimeId)) return {};
    format::SerializedPacket packet{ids::MoveAbsoluteActor, {}};
    auto&                    bytes = packet.payload;
    appendVarUInt(bytes, runtimeId);
    bytes.push_back(s.onGround ? 1 : 0);
    appendFloat(bytes, s.x);
    appendFloat(bytes, s.y);
    appendFloat(bytes, s.z);
    for (float angle : {s.pitch, s.yaw, s.headYaw}) bytes.push_back(static_cast<char>(quantizeAngleByte(angle)));
    return packet;
}

std::optional<std::string>
adaptLevelChunkClientBiomeUpdate(std::string_view payload, bool targetIncludesClientBiomeUpdate) {
    // The adapter only changes the trailing field of the native cereal layout.
    Reader   in{payload};
    int32_t  value;
    uint32_t count;
    uint8_t  flag;
    if (!in.varInt(value) || !in.varInt(value) || !in.varInt(value) || !in.varUint(count) || !in.byte(flag)
        || (flag && !in.varInt(value)) || !in.byte(flag) || !in.varUint(count) || count > in.bytes.size() / 8
        || !in.skip(size_t(count) * 8) || !in.skipString())
        return std::nullopt;
    auto const remaining = in.bytes.size();
    if (remaining == 1u && !targetIncludesClientBiomeUpdate) {
        return std::string(payload.substr(0, payload.size() - 1u));
    }
    if (remaining == 0u && targetIncludesClientBiomeUpdate) return std::string(payload) + '\0';
    return std::nullopt;
}

std::vector<uint8_t> parseItemStackResponseClears(std::string_view payload, int protocolVersion) {
    constexpr uint32_t kMaxResponseCount  = 4096u;
    constexpr uint32_t kMaxContainerCount = 4096u;
    constexpr uint32_t kMaxSlotCount      = 4096u;
    constexpr int      kProtocolManualMin = 766;
    constexpr int      kProtocolCerealMin = 2168;
    constexpr int      kProtocolOptDynMin = 2225;

    if (payload.empty() || payload.size() > kMaxPacketBytes || protocolVersion < kProtocolManualMin) {
        return {};
    }
    bool const cereal      = protocolVersion >= kProtocolCerealMin;
    bool const optDynamic  = protocolVersion >= kProtocolOptDynMin || !cereal;
    auto const hotbarEnum  = static_cast<uint8_t>(protocolVersion >= kProtocolOptDynMin ? 28u : 31u);
    auto const invEnum     = static_cast<uint8_t>(protocolVersion >= kProtocolOptDynMin ? 29u : 32u);
    constexpr uint8_t kCombinedEnum = 12u;

    Reader   in{payload};
    uint32_t responseCount = 0;
    if (!in.varUint(responseCount) || responseCount > kMaxResponseCount) {
        return {};
    }

    std::vector<uint8_t> clears;
    uint64_t             seenMask = 0;

    for (uint32_t r = 0; r < responseCount; ++r) {
        uint8_t result = 0;
        int32_t requestId = 0;
        if (!in.byte(result) || !in.varInt(requestId)) {
            return {};
        }

        bool hasContainers = false;
        if (cereal) {
            if (!in.flag(hasContainers)) return {};
            if (result != 0 && hasContainers) return {};
        } else {
            hasContainers = (result == 0);
        }
        if (!hasContainers) continue;

        uint32_t containerCount = 0;
        if (!in.varUint(containerCount) || containerCount > kMaxContainerCount) {
            return {};
        }

        for (uint32_t c = 0; c < containerCount; ++c) {
            uint8_t containerEnum = 0;
            if (!in.byte(containerEnum)) return {};

            bool isDynamic = false;
            if (optDynamic) {
                bool hasDynamic = false;
                if (!in.flag(hasDynamic)) return {};
                if (hasDynamic) {
                    uint32_t dynamicId = 0;
                    if (!in.fixed(dynamicId)) return {};
                    isDynamic = true;
                }
            } else {
                uint32_t dynamicId = 0;
                if (!in.fixed(dynamicId)) return {};
                isDynamic = (dynamicId != 0);
            }

            uint32_t slotCount = 0;
            if (!in.varUint(slotCount) || slotCount > kMaxSlotCount) {
                return {};
            }

            bool const isHotbar    = !isDynamic && containerEnum == hotbarEnum;
            bool const isInventory = !isDynamic && containerEnum == invEnum;
            bool const isCombined  = !isDynamic && containerEnum == kCombinedEnum;

            for (uint32_t s = 0; s < slotCount; ++s) {
                uint8_t requestedSlot = 0;
                uint8_t slot          = 0;
                uint8_t amount        = 0;
                if (!in.byte(requestedSlot) || !in.byte(slot) || !in.byte(amount)) {
                    return {};
                }

                if (cereal) {
                    bool hasNetId = false;
                    if (!in.flag(hasNetId)) return {};
                    if (amount == 0 && hasNetId) return {};
                    if (hasNetId) {
                        int32_t netId = 0;
                        if (!in.varInt(netId)) return {};
                    }
                    // RedactableString: raw string + optional filtered string.
                    if (!in.skipString()) return {};
                    bool hasFiltered = false;
                    if (!in.flag(hasFiltered)) return {};
                    if (hasFiltered && !in.skipString()) return {};
                } else {
                    int32_t netId = 0;
                    if (!in.varInt(netId)) return {};
                    if (!in.skipString() || !in.skipString()) return {};
                }

                int32_t durabilityCorrection = 0;
                if (!in.varInt(durabilityCorrection)) return {};

                if (result == 0 && amount == 0) {
                    bool const validPlayerSlot =
                        (isHotbar && slot < 9u) || (isInventory && slot >= 9u && slot < 36u)
                        || (isCombined && slot < 36u);
                    if (validPlayerSlot) {
                        uint64_t const bit = uint64_t{1} << slot;
                        if ((seenMask & bit) == 0) {
                            seenMask |= bit;
                            clears.push_back(slot);
                        }
                    }
                }
            }
        }
    }

    if (!in.bytes.empty()) return {};
    return clears;
}

format::SerializedPacket encodeEmptyInventorySlotPacket(uint32_t containerId, uint32_t slot, int protocolVersion) {
    constexpr uint16_t kInventorySlotId   = 50;
    constexpr int      kProtocolCerealMin = 2168;
    if (protocolVersion <= 0 || containerId > 0xFFu) return {};

    format::SerializedPacket packet{kInventorySlotId, {}};
    auto&                    b = packet.payload;
    appendVarUInt(b, containerId);
    appendVarUInt(b, slot);
    b.push_back(0); // hasFullContainerName = false
    b.push_back(0); // hasStorageItem = false
    if (protocolVersion >= kProtocolCerealMin) {
        b.append(8, '\0'); // CerealOnly empty NetworkItemStackDescriptor
    } else {
        b.push_back('\0'); // ManualOnly empty NetworkItemStackDescriptor (itemId = 0)
    }
    return packet;
}

} // namespace playback::core::protocol
