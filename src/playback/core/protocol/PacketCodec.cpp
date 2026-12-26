#include "playback/core/protocol/PacketCodec.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <utility>

namespace playback::core::protocol {
std::optional<ActorSpawnIds> parseActorSpawnIds(std::string_view payload) noexcept {
    auto const readVarUInt64 = [&payload]() noexcept -> std::optional<uint64_t> {
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64 && !payload.empty(); shift += 7) {
            auto const byte = static_cast<uint8_t>(payload.front());
            payload.remove_prefix(1);
            if (shift == 63 && byte > 1) return std::nullopt;
            value |= static_cast<uint64_t>(byte & 0x7f) << shift;
            if ((byte & 0x80) == 0) return value;
        }
        return std::nullopt;
    };
    auto const encoded = readVarUInt64();
    if (!encoded) return std::nullopt;
    auto const runtimeId = readVarUInt64();
    if (!runtimeId) return std::nullopt;
    auto const magnitude = static_cast<int64_t>(*encoded >> 1);
    return ActorSpawnIds{(*encoded & 1) ? ~magnitude : magnitude, *runtimeId};
}


namespace {

using core::format::ByteBuffer;
using Uuid      = std::array<uint8_t, 16>;
using HeightMap = std::array<int8_t, 256>;

bool readBytes(ByteBuffer& buf, void* dest, std::size_t size) {
    auto const bytes = buf.view();
    if (buf.mReadPointer > bytes.size() || size > bytes.size() - buf.mReadPointer) return false;
    std::memcpy(dest, bytes.data() + buf.mReadPointer, size);
    buf.mReadPointer += size;
    return true;
}

bool readFlag(ByteBuffer& buf, bool& flag) {
    auto const byte = buf.getByte();
    if (!byte || byte.value() > 1) return false;
    flag = byte.value() != 0;
    return true;
}

bool readFloat(ByteBuffer& buf, float& value) {
    auto const field = buf.getFloat();
    if (!field || !std::isfinite(field.value())) return false;
    value = field.value();
    return true;
}

bool readIdentity(ByteBuffer& buf, StartGameIdentity& id) {
    auto const unique   = buf.getVarInt64();
    auto const runtime  = buf.getUnsignedVarInt64();
    auto const gameType = buf.getVarInt();
    if (!unique || !runtime || !gameType) return false;
    id.entityUniqueId = unique.value();
    id.runtimeId      = runtime.value();
    id.gameType       = gameType.value();
    return readFloat(buf, id.x) && readFloat(buf, id.y) && readFloat(buf, id.z) && readFloat(buf, id.pitch)
        && readFloat(buf, id.yaw);
}

bool readRules(ByteBuffer& buf, StartGameEnvironmentValues& values) {
    auto const count = buf.getUnsignedVarInt();
    if (!count || count.value() > (buf.view().size() - buf.mReadPointer) / 3) return false;
    for (uint32_t i = 0; i < count.value(); ++i) {
        auto name = buf.getString(32768);
        bool flag{};
        if (!name || !readFlag(buf, flag)) return false;
        auto const type = buf.getUnsignedVarInt();
        if (!type) return false;
        switch (type.value()) {
        case 0:
            break;
        case 1:
            if (!readFlag(buf, flag)) return false;
            for (char& ch : name.value()) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + ('a' - 'A'));
            }
            if (name.value() == "dodaylightcycle") values.gameRuleDoDaylightCycle = flag;
            if (name.value() == "doweathercycle") values.gameRuleDoWeatherCycle = flag;
            break;
        case 2:
            if (!buf.getVarInt()) return false;
            break;
        case 3: {
            float ignored{};
            if (!readFloat(buf, ignored)) return false;
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

struct FirstAdd {
    uint32_t               count{};
    PlayerListEntrySummary entry;
};

// Only the first Add header is accessible without decoding the opaque skin payload.
std::optional<FirstAdd> firstAdd(std::string_view payload) {
    ByteBuffer buf(payload);
    if (payload.empty()) return std::nullopt;
    bool const cereal = payload.front() != 0;
    if (!cereal) ++buf.mReadPointer;
    auto const count = buf.getUnsignedVarInt();
    if (!count || !count.value()) return std::nullopt;
    if (cereal) {
        auto const variant = buf.getByte();
        auto const action  = buf.getByte();
        if (!variant || !action || variant.value() != 1 || action.value() != 0) return std::nullopt;
    }
    FirstAdd add;
    add.count = count.value();
    if (!readBytes(buf, add.entry.uuid.data(), add.entry.uuid.size())) return std::nullopt;
    auto const id = buf.getVarInt64();
    auto name = buf.getString(256);
    if (!id || !name) return std::nullopt;
    add.entry.uniqueId = id.value();
    add.entry.name     = std::move(name.value());
    return add;
}

bool validPose(auto const& s) {
    return std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.z) && std::isfinite(s.pitch)
        && std::isfinite(s.yaw) && std::isfinite(s.headYaw);
}

void writePosition(ByteBuffer& buf, auto const& s) {
    buf.writeFloat(s.x);
    buf.writeFloat(s.y);
    buf.writeFloat(s.z);
}

void writeRotation(ByteBuffer& buf, auto const& s) {
    buf.writeFloat(s.pitch);
    buf.writeFloat(s.yaw);
    buf.writeFloat(s.headYaw);
}

} // namespace

std::optional<StartGameIdentity> parseStartGameIdentity(std::string_view payload) noexcept try {
    ByteBuffer        buf(payload);
    StartGameIdentity id;
    if (!readIdentity(buf, id)) return std::nullopt;
    return id;
} catch (...) {
    return {};
}

bool parseStartGameEnvironment(std::string_view payload, StartGameEnvironmentValues& out) noexcept try {
    ByteBuffer                 buf(payload);
    StartGameIdentity          id;
    StartGameEnvironmentValues values;
    bool                       ignored{};
    if (!readIdentity(buf, id)) return false;
    auto const seed = buf.getUnsignedInt64();
    if (!seed || !buf.getByte() || !buf.getByte() || !buf.getString(32768)) return false;
    values.randomSeed = static_cast<int64_t>(seed.value());
    // Dimension, generator, game mode, hardcore, difficulty and spawn position.
    if (!buf.getVarInt() || !buf.getVarInt()) return false;
    auto const levelGameType = buf.getVarInt();
    if (!levelGameType || !readFlag(buf, ignored) || !buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt()
        || !buf.getVarInt())
        return false;
    values.worldDefaultGameType = levelGameType.value();
    if (!readFlag(buf, ignored) || !buf.getVarInt() || !readFlag(buf, ignored) || !readFlag(buf, ignored)
        || !readFlag(buf, ignored))
        return false;
    auto const stop = buf.getVarInt();
    if (!stop || !buf.getUnsignedVarInt() || !readFlag(buf, ignored) || !buf.getString(32768)) return false;
    values.daylightLocked = stop.value() != -1;
    if (!readFloat(buf, values.rainLevel) || !readFloat(buf, values.lightningLevel) || !readRules(buf, values)) {
        return false;
    }
    out = values;
    return true;
} catch (...) {
    return {};
}

std::optional<AddPlayerHeader> parseAddPlayerHeader(std::string_view payload) noexcept try {
    ByteBuffer      buf(payload);
    AddPlayerHeader player;
    if (!readBytes(buf, player.uuid.data(), player.uuid.size())) return std::nullopt;
    auto       name    = buf.getString(256);
    auto const runtime = buf.getUnsignedVarInt64();
    if (!name || !runtime || !buf.getString(256)) return std::nullopt;
    player.name      = std::move(name.value());
    player.runtimeId = runtime.value();
    float velocity{};
    if (!readFloat(buf, player.x) || !readFloat(buf, player.y) || !readFloat(buf, player.z) || !readFloat(buf, velocity)
        || !readFloat(buf, velocity) || !readFloat(buf, velocity) || !readFloat(buf, player.pitch)
        || !readFloat(buf, player.yaw) || !readFloat(buf, player.headYaw)) {
        return std::nullopt;
    }
    return player;
} catch (...) {
    return {};
}

bool isExplicitPlayerGameType(int32_t gameType) noexcept {
    return gameType == 0 || gameType == 1 || gameType == 2 || gameType == 6;
}

int32_t resolvePlayerGameType(int32_t rawGameType, int32_t worldDefaultGameType) noexcept {
    if (isExplicitPlayerGameType(rawGameType)) return rawGameType;
    return isExplicitPlayerGameType(worldDefaultGameType) ? worldDefaultGameType : 0;
}

int32_t inferGameTypeFromAbilityFlags(uint32_t abilitiesSet, uint32_t abilityValues) noexcept {
    constexpr uint32_t build = 1u << 0, mine = 1u << 1, instabuild = 1u << 11, noClip = 1u << 17;
    auto const active = abilitiesSet & abilityValues;
    if (active & noClip) return 6;
    if (active & instabuild) return 1;
    return (active & (build | mine)) ? 0 : 2;
}

std::string encodeUpdatePlayerGameType(int32_t gameType, int64_t targetPlayerUniqueId, uint64_t tick) {
    ByteBuffer buf;
    buf.writeVarInt(gameType);
    buf.writeVarInt64(targetPlayerUniqueId);
    buf.writeUnsignedVarInt64(tick);
    return std::move(buf.mBuffer);
}

std::optional<int32_t> extractUpdatePlayerGameType(
    std::string_view payload, int64_t* targetUniqueIdOut, uint64_t* tickOut
) noexcept {
    auto const size = payload.size();
    auto const mode = readVarUInt(payload);
    if (!mode || *mode > UINT32_MAX || size - payload.size() > 5) return {};
    auto const target = readVarUInt(payload);
    auto const tick   = readVarUInt(payload);
    if (!target || !tick || !payload.empty()) return {};
    if (targetUniqueIdOut) *targetUniqueIdOut = static_cast<int64_t>(*target >> 1) ^ -static_cast<int64_t>(*target & 1);
    if (tickOut) *tickOut = *tick;
    return static_cast<int32_t>(*mode >> 1) ^ -static_cast<int32_t>(*mode & 1);
}

namespace {
std::optional<uint32_t> readEquipmentVarUInt32(std::string_view& bytes) noexcept {
    auto const raw = readVarUInt(bytes);
    if (!raw || *raw > UINT32_MAX) return {};
    return static_cast<uint32_t>(*raw);
}

std::optional<int32_t> readZigZagVarInt32(std::string_view& bytes) noexcept {
    auto const v = readEquipmentVarUInt32(bytes);
    if (!v) return {};
    return static_cast<int32_t>(*v >> 1) ^ -static_cast<int32_t>(*v & 1u);
}

struct EquipmentNbtReader {
    std::string_view bytes;

    template <typename T>
    bool fixed(T& value) noexcept {
        static_assert(std::endian::native == std::endian::little);
        if (bytes.size() < sizeof(T)) return false;
        std::memcpy(&value, bytes.data(), sizeof(T));
        bytes.remove_prefix(sizeof(T));
        return true;
    }

    bool skip(size_t length) noexcept {
        if (length > bytes.size()) return false;
        bytes.remove_prefix(length);
        return true;
    }

    bool string(std::string_view& text) noexcept {
        uint16_t length;
        if (!fixed(length) || length > bytes.size()) return false;
        text = bytes.substr(0, length);
        return skip(length);
    }

    bool skipTag(uint8_t type, unsigned depth) noexcept {
        if (depth > 16) return false;
        std::string_view name;
        switch (type) {
        case 1: return skip(1);
        case 2: return skip(2);
        case 3:
        case 5: return skip(4);
        case 4:
        case 6: return skip(8);
        case 7:
        case 11:
        case 12: {
            size_t const width = type == 7 ? 1 : type == 11 ? 4 : 8;
            int32_t      count;
            if (!fixed(count) || count < 0 || static_cast<size_t>(count) > bytes.size() / width) return false;
            return skip(static_cast<size_t>(count) * width);
        }
        case 8: return string(name);
        case 9: {
            uint8_t element;
            int32_t count;
            if (!fixed(element) || element > 12 || !fixed(count) || count < 0 || (!element && count)) return false;
            if (static_cast<size_t>(count) > bytes.size()) return false;
            for (int32_t i = 0; i < count; ++i) {
                if (!skipTag(element, depth + 1)) return false;
            }
            return true;
        }
        case 10: {
            uint8_t child;
            while (fixed(child)) {
                if (!child) return true;
                if (!string(name) || !skipTag(child, depth + 1)) return false;
            }
            return false;
        }
        default: return false;
        }
    }
};
} // namespace

std::optional<std::int64_t> readEquipmentMapId(std::string_view payload) noexcept {
    if (!readVarUInt(payload)) return {};
    auto const itemId = readZigZagVarInt32(payload);
    if (!itemId || !*itemId || payload.size() < 2) return {};
    payload.remove_prefix(2); // Stack size.
    if (!readEquipmentVarUInt32(payload) || payload.empty()) return {};
    bool const includeNetId = payload.front() != 0;
    payload.remove_prefix(1);
    if (includeNetId && !readEquipmentVarUInt32(payload)) return {};
    if (!readEquipmentVarUInt32(payload)) return {}; // Block runtime ID.
    auto const length = readEquipmentVarUInt32(payload);
    if (!length || *length > payload.size()) return {};

    EquipmentNbtReader reader{payload.substr(0, *length)};
    int16_t            marker;
    uint8_t            version, type;
    std::string_view   name;
    if (!reader.fixed(marker) || marker != -1 || !reader.fixed(version) || version != 1) return {};
    if (!reader.fixed(type) || type != 10 || !reader.string(name)) return {};
    while (reader.fixed(type) && type != 0) {
        if (!reader.string(name)) return {};
        if (type == 4 && name == "map_uuid") {
            int64_t id;
            if (!reader.fixed(id)) return {};
            return id;
        }
        if (!reader.skipTag(type, 1)) return {};
    }
    return {};
}

namespace {
struct HudAttribute {
    std::string_view     name;
    std::array<float, 6> values; // min, max, current, default min, default max, default value
    std::string_view     wire{}; // Original record including modifiers; borrowed only during parsing/merge.
};

constexpr size_t kMaxEquipmentBytes = 256 * 1024;
constexpr size_t kMaxAttributes     = 1024;
constexpr size_t kMinAttributeBytes = 6 * sizeof(float) + 3; // Name length, one name byte, modifier count.

bool validRuntimeId(uint64_t id) { return id && id != UINT64_MAX; }

constexpr HudAttribute kHudDefaults[] = {
    {"minecraft:health",            {0, 20, 20, 0, 20, 20}    },
    {"minecraft:absorption",        {0, 16, 0, 0, 16, 0}      },
    {"minecraft:player.hunger",     {0, 20, 20, 0, 20, 20}    },
    {"minecraft:player.saturation", {0, 20, 5, 0, 20, 5}      },
    {"minecraft:player.level",      {0, 24791, 0, 0, 24791, 0}},
    {"minecraft:player.experience", {0, 1, 0, 0, 1, 0}        },
};

std::string encodeHudAttributes(uint64_t runtimeId, std::span<HudAttribute const> attributes, uint64_t tick) {
    ByteBuffer out;
    out.writeUnsignedVarInt64(runtimeId);
    out.writeUnsignedVarInt(static_cast<uint32_t>(attributes.size()));
    for (auto const& attribute : attributes) {
        for (float value : attribute.values) out.writeFloat(value);
        out.writeString(attribute.name);
        out.writeUnsignedVarInt(0); // Keep the observer's own modifiers.
    }
    out.writeUnsignedVarInt64(tick);
    return std::move(out.mBuffer);
}

std::optional<std::string_view> readAttributeString(std::string_view& payload) {
    auto const length = readVarUInt(payload);
    if (!length || *length > 1024 || *length > payload.size()) return {};
    auto const text = payload.substr(0, *length);
    payload.remove_prefix(*length);
    return text;
}

bool skipAttributeModifiers(std::string_view& payload) {
    auto const count = readVarUInt(payload);
    if (!count || *count > 1024 || *count > payload.size() / 15) return false;
    for (uint32_t i = 0; i < *count; ++i) {
        if (!readAttributeString(payload) || !readAttributeString(payload)) return false;
        // After ID and name: float amount, int32 operation, int32 operand, bool serializable.
        auto const amount = protocol::readFloat(payload);
        if (!amount || !std::isfinite(*amount) || payload.size() < 9 || static_cast<uint8_t>(payload[8]) > 1)
            return false;
        ByteBuffer fields(payload.substr(0, 8));
        if (fields.getUnsignedInt().value() > 3 || fields.getUnsignedInt().value() > 2) return false;
        payload.remove_prefix(9);
    }
    return true;
}

struct AttributeUpdate {
    uint64_t                           runtimeId, tick;
    std::vector<HudAttribute>          entries;
    std::map<std::string_view, size_t> index;
};

std::optional<AttributeUpdate> parseAttributeUpdate(std::string_view payload) {
    if (payload.size() > kMaxEquipmentBytes) return {};
    auto const runtime = readVarUInt(payload);
    auto const count   = readVarUInt(payload);
    if (!runtime || !validRuntimeId(*runtime) || !count || !*count || *count > kMaxAttributes || payload.empty()
        || *count > (payload.size() - 1) / kMinAttributeBytes)
        return {};
    AttributeUpdate update{*runtime, 0, {}, {}};
    update.entries.reserve(*count);
    for (uint32_t i = 0; i < *count; ++i) {
        auto const   start = payload;
        HudAttribute attribute{};
        for (float& value : attribute.values) {
            auto const field = protocol::readFloat(payload);
            if (!field || !std::isfinite(*field)) return {};
            value = *field;
        }
        auto const& [min, max, value, defaultMin, defaultMax, defaultValue] = attribute.values;
        if (value < min || value > max || defaultValue < defaultMin || defaultValue > defaultMax) return {};
        auto const name = readAttributeString(payload);
        if (!name || name->empty() || name->size() > 256 || name->find('\0') != std::string_view::npos
            || !skipAttributeModifiers(payload))
            return {};
        attribute.name            = *name;
        attribute.wire            = start.substr(0, start.size() - payload.size());
        auto const [it, inserted] = update.index.try_emplace(*name, update.entries.size());
        if (!inserted) {
            if (update.entries[it->second].wire != attribute.wire) return {};
            continue;
        }
        update.entries.push_back(attribute);
    }
    auto const tick = readVarUInt(payload);
    if (!tick || !payload.empty()) return {};
    update.tick = *tick;
    return update;
}

std::optional<std::string> mergeAttributes(uint64_t actor, std::string_view previous, std::string_view payload) {
    auto delta = parseAttributeUpdate(payload);
    if (!delta || delta->runtimeId != actor) return {};
    auto snapshot = parseAttributeUpdate(previous);
    if (snapshot && snapshot->runtimeId == actor) {
        for (auto const& replacement : delta->entries) {
            auto const [it, inserted] = snapshot->index.try_emplace(replacement.name, snapshot->entries.size());
            if (!inserted) snapshot->entries[it->second] = replacement;
            else if (snapshot->entries.size() < kMaxAttributes) snapshot->entries.push_back(replacement);
            else return {};
        }
        snapshot->tick = delta->tick;
    } else {
        snapshot = std::move(delta);
    }
    ByteBuffer out;
    out.writeUnsignedVarInt64(actor);
    out.writeUnsignedVarInt(static_cast<uint32_t>(snapshot->entries.size()));
    for (auto const& attribute : snapshot->entries) {
        if (attribute.wire.size() > kMaxEquipmentBytes - out.mBuffer.size()) return {};
        out.mBuffer.append(attribute.wire);
    }
    out.writeUnsignedVarInt64(snapshot->tick);
    if (out.mBuffer.size() > kMaxEquipmentBytes) return {};
    return std::move(out.mBuffer);
}
} // namespace

bool isActorEquipmentEvent(uint16_t id) noexcept {
    using namespace PacketIds;
    return id == PlayerEquipment || id == MobArmorEquipment || id == UpdateAttributes || id == AddPlayer
        || id == AddActor || id == AddItemActor || id == AddPainting || id == RemoveActor || id == Respawn;
}

void observeActorEquipment(ActorEquipmentCache& cache, uint16_t id, std::string_view payload, ActorSpawnIds removed) {
    using namespace PacketIds;
    auto forget = [&](uint64_t actor) {
        if (!validRuntimeId(actor)) return;
        for (uint16_t type :
             {PlayerEquipment, uint16_t(PlayerEquipment | 0x8000u), MobArmorEquipment, UpdateAttributes})
            cache.erase({type, actor});
    };
    auto bytes = payload;
    switch (id) {
    case AddPlayer:
        if (auto player = parseAddPlayerHeader(bytes)) forget(player->runtimeId);
        return;
    case AddActor:
    case AddItemActor:
    case AddPainting:
        if (auto spawn = parseActorSpawnIds(bytes)) forget(spawn->runtimeId);
        return;
    case RemoveActor:
        if (removed.uniqueId && removed.uniqueId != -1 && payload == encodeRemoveActor(removed.uniqueId))
            forget(removed.runtimeId);
        return;
    case Respawn: {
        for (int i = 0; i < 3; ++i) {
            auto value = protocol::readFloat(bytes);
            if (!value || !std::isfinite(*value)) return;
        }
        if (bytes.empty() || static_cast<uint8_t>(bytes.front()) > 2) return;
        bytes.remove_prefix(1);
        if (auto actor = readVarUInt(bytes); actor && bytes.empty()) forget(*actor);
        return;
    }
    case UpdateAttributes:
    case MobArmorEquipment:
    case PlayerEquipment:
        break;
    default:
        return;
    }
    auto actor = readVarUInt(bytes);
    if (!actor || !validRuntimeId(*actor) || bytes.empty() || payload.size() > kMaxEquipmentBytes) return;
    auto key = std::pair{id, *actor};
    if (id == PlayerEquipment) {
        if (bytes.size() < 4) return;
        if (bytes.back() == 119) key.first |= 0x8000u; // Offhand key only; preserve the wire ID.
        else if (bytes.back() != 0) return;
    }
    auto const it = cache.find(key);
    if (it == cache.end() && cache.size() >= 256) return;
    if (id == UpdateAttributes) {
        std::string_view previous;
        if (it != cache.end()) previous = it->second.payload;
        if (auto merged = mergeAttributes(*actor, previous, payload)) cache[key] = {id, std::move(*merged)};
    } else cache[key] = {id, std::string(payload)};
}

std::optional<std::string>
rewriteHudUpdateAttributesPacket(std::string_view payload, uint64_t targetRuntimeId, bool clampHealthMinOne) {
    if (!validRuntimeId(targetRuntimeId)) return {};
    auto update = parseAttributeUpdate(payload);
    if (!update) return {};
    std::erase_if(update->entries, [](HudAttribute const& attribute) {
        return std::ranges::find(kHudDefaults, attribute.name, &HudAttribute::name) == std::end(kHudDefaults);
    });
    if (update->entries.empty()) return {};
    for (auto& attr : update->entries) {
        if (clampHealthMinOne && attr.name == "minecraft:health" && attr.values[2] < 1.0f) attr.values[2] = 1.0f;
    }
    return encodeHudAttributes(targetRuntimeId, update->entries, update->tick);
}

std::string encodeDefaultHudUpdateAttributesPacket(uint64_t targetRuntimeId) {
    return encodeHudAttributes(targetRuntimeId, kHudDefaults, 0);
}

std::optional<std::string>
extendHudRestorePacket(std::string_view previousRestore, std::string_view observerBaseline, std::string_view mirrored) {
    auto written = parseAttributeUpdate(mirrored);
    if (!written) return {};
    auto saved = parseAttributeUpdate(previousRestore);
    auto own   = parseAttributeUpdate(observerBaseline);
    if ((!previousRestore.empty() && (!saved || saved->runtimeId != written->runtimeId))
        || (!observerBaseline.empty() && (!own || own->runtimeId != written->runtimeId)))
        return {};

    // Capture each field once, even if subsequent updates contain a different subset.
    std::vector<HudAttribute> restore;
    for (auto const& fallback : kHudDefaults) {
        auto name = fallback.name;
        if (saved && saved->index.contains(name)) restore.push_back(saved->entries[saved->index.at(name)]);
        else if (written->index.contains(name)) {
            restore.push_back(own && own->index.contains(name) ? own->entries[own->index.at(name)] : fallback);
        }
    }
    if (restore.empty()) return {};
    return encodeHudAttributes(written->runtimeId, restore, saved ? saved->tick : own ? own->tick : 0);
}

std::string encodeMinimalAddPlayer(MinimalAddPlayerSpec const& s) {
    if (s.name.size() > 256 || !validPose(s)) return {};
    ByteBuffer buf;
    buf.write(s.uuid.data(), s.uuid.size());
    buf.writeString(s.name);
    buf.writeUnsignedVarInt64(s.runtimeId);
    buf.writeString("");
    writePosition(buf, s);
    for (int i = 0; i < 3; ++i) buf.writeFloat(0.0f);
    writeRotation(buf, s);
    buf.writeUnsignedInt64(0); // Empty held item
    buf.writeVarInt(resolvePlayerGameType(s.gameType));
    for (int i = 0; i < 3; ++i) buf.writeUnsignedVarInt(0); // Metadata and properties
    buf.writeUnsignedInt64(static_cast<uint64_t>(s.uniqueId));
    buf.writeByte(0);
    buf.writeByte(0);
    buf.writeUnsignedVarInt(1); // One base ability layer
    buf.writeByte(1);
    buf.writeByte(0);
    buf.writeUnsignedInt(0x000fffffu);
    buf.writeUnsignedInt(0);
    buf.writeFloat(0.05f);
    buf.writeFloat(1.0f);
    buf.writeFloat(0.1f);
    buf.writeUnsignedVarInt(0); // Links
    buf.writeBool(false);       // PassengerOfBlockArguments
    buf.writeString("");
    buf.writeUnsignedInt(0xffffffffu);
    return std::move(buf.mBuffer);
}

namespace {

// Variable-length entries must be consumed in order. Never scan skin bytes for UUIDs.
bool readPlayerList(std::string_view payload, std::vector<PlayerListEntrySummary>& entries) {
    ByteBuffer buf(payload);
    auto const count = buf.getUnsignedVarInt();
    if (!count || !count.value() || count.value() > (payload.size() - buf.mReadPointer) / 18) return false;
    for (uint32_t i = 0; i < count.value(); ++i) {
        auto const variant = buf.getByte();
        auto const action  = buf.getByte();
        if (!variant || !action || action.value() > 1 || variant.value() != 1 - action.value()) return false;
        auto& entry = entries.emplace_back();
        if (!readBytes(buf, entry.uuid.data(), entry.uuid.size())) return false;
        entry.isRemove = action.value() == 1;
        if (entry.isRemove) continue;
        auto const id   = buf.getVarInt64();
        auto       name = buf.getString(256);
        if (!id || !name || !buf.getString(32768) || !buf.getString(32768)) return false;
        entry.uniqueId = id.value();
        entry.name     = std::move(name.value());
    }
    return buf.mReadPointer == payload.size();
}

bool parsePlayerListRemoveEntries(std::string_view payload, std::vector<PlayerListEntrySummary>& entries) {
    if (payload.empty()) return false;
    ByteBuffer buf(payload);
    // Flat Remove starts with action 1. Cereal's single Remove starts with 1,0,1.
    bool const flat = payload.front() == 1 && payload.size() > 1 && payload[1] != 0;
    if (flat) ++buf.mReadPointer;
    auto const count = buf.getUnsignedVarInt();
    if (!count || !count.value() || payload.size() - buf.mReadPointer != count.value() * (flat ? 16ull : 18ull)) {
        return false;
    }
    std::vector<PlayerListEntrySummary> parsed(count.value());
    for (auto& entry : parsed) {
        if (!flat) {
            auto const variant = buf.getByte();
            auto const action  = buf.getByte();
            if (!variant || !action || variant.value() != 0 || action.value() != 1) return false;
        }
        entry.isRemove = true;
        if (!readBytes(buf, entry.uuid.data(), entry.uuid.size())) return false;
    }
    entries = std::move(parsed);
    return true;
}

} // namespace

bool parsePlayerListEntries(std::string_view payload, std::vector<PlayerListEntrySummary>& out) noexcept try {
    std::vector<PlayerListEntrySummary> entries;
    if (readPlayerList(payload, entries) || parsePlayerListRemoveEntries(payload, entries)) {
        out = std::move(entries);
        return true;
    }
    if (auto add = firstAdd(payload)) {
        out.clear();
        out.push_back(std::move(add->entry));
        return true;
    }
    return false;
} catch (...) {
    return {};
}

namespace {
namespace Packets = core::protocol::PacketIds;

// Only consume fields through the last identity. Copy intervening bytes and the suffix verbatim.
struct RemapWire {
    std::string_view            remaining;
    LocalPlayerRemapSpec const& spec;
    ByteBuffer                  out{};
    std::string_view            pending{remaining};

    void replace(std::string_view start) {
        out.write(pending.data(), pending.size() - start.size());
        pending = remaining;
    }

    bool skip(std::size_t length) {
        if (length > remaining.size()) return false;
        remaining.remove_prefix(length);
        return true;
    }

    std::optional<uint32_t> var32() {
        auto value = readVarUInt(remaining);
        if (!value || *value > UINT32_MAX) return {};
        return static_cast<uint32_t>(*value);
    }

    bool skipString() {
        auto length = var32();
        return length && skip(*length);
    }

    bool unique() {
        auto const start = remaining;
        auto const raw   = readVarUInt(remaining);
        if (!raw) return false;
        auto id = static_cast<int64_t>(*raw >> 1) ^ -static_cast<int64_t>(*raw & 1);
        if (recording::remapUniqueIdIfMatches(id, spec)) {
            replace(start);
            out.writeVarInt64(id);
        }
        return true;
    }

    bool runtime() {
        auto const start = remaining;
        auto       id    = readVarUInt(remaining);
        if (!id) return false;
        if (recording::remapRuntimeIdIfMatches(*id, spec)) {
            replace(start);
            out.writeUnsignedVarInt64(*id);
        }
        return true;
    }

    bool abilities() {
        auto const start = remaining;
        auto const raw   = ByteBuffer(remaining).getUnsignedInt64();
        if (!raw) return false;
        remaining.remove_prefix(8);
        auto id = static_cast<int64_t>(raw.value());
        if (recording::remapUniqueIdIfMatches(id, spec)) {
            replace(start);
            out.writeUnsignedInt64(static_cast<uint64_t>(id));
        }
        return true;
    }

    bool emote() {
        if (!runtime() || !skipString() || !var32()) return false;
        auto const start = remaining;
        if (!skipString() || !skipString() || remaining.empty()) return false; // flags
        if (!out.mBuffer.empty()) {
            replace(start);
            out.writeString(""); // XUID
            out.writeString(""); // platform ID
        }
        return true;
    }

    bool animation() {
        if (!skipString() || !skipString() || !skipString() || !skip(4) || !skipString() || !skip(4)) return false;
        auto const count = var32();
        if (!count || *count > remaining.size()) return false;
        for (uint32_t i = 0; i < *count; ++i) {
            if (!runtime()) return false;
        }
        return true;
    }

    bool decode(uint16_t packetId) {
        switch (packetId) {
        case Packets::RemoveActor: return unique();
        case Packets::TakeItemActor: return runtime() && runtime();
        case Packets::SetActorLink: return unique() && unique();
        case Packets::Respawn: return skip(12 + 1) && runtime();
        case Packets::UpdateTrade: return skip(2) && var32() && var32() && unique() && unique();
        case Packets::SpawnParticleEffect: return skip(1) && unique();
        case Packets::Emote: return emote();
        case Packets::UpdatePlayerGameType: return var32() && unique();
        case Packets::TriggerAnimation: return animation();
        case Packets::UpdateAbilitiesPacket: return abilities();
        case Packets::MobEffect:
        case Packets::UpdateAttributes:
        case Packets::PlayerAction:
        case Packets::SetActorData:
        case Packets::SetActorMotion:
        case Packets::EmoteList:
        case Packets::MotionPredictionHints:
        case Packets::MovementEffect: return runtime();
        default: return false;
        }
    }
};
} // namespace

LocalPlayerRemapResult remapLocalPlayerPacket(
    uint16_t                        packetId,
    std::string_view                payload,
    LocalPlayerRemapSpec const&     spec,
    std::optional<uint32_t>         serializationMode,
    NativeLocalPlayerRemapFn const& nativeRemap
) {
    using Status = LocalPlayerRemapStatus;
    auto const precondition = recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
    if (precondition != Status::NotMatched) return {precondition, {}};
    if (!isSupportedSerializationMode(serializationMode)) return {Status::Unsupported, {}};
    if (payload.empty()) return {Status::Failed, {}};
    if (recording::isNativeLocalPlayerRemapPacket(packetId)) {
        if (!nativeRemap) return {Status::Unsupported, {}};
        return nativeRemap(packetId, payload, spec, serializationMode);
    }

    RemapWire rewrite{payload, spec};
    if (!rewrite.decode(packetId)) return {Status::Failed, {}};
    if (rewrite.out.mBuffer.empty()) return {Status::NotMatched, {}};
    rewrite.out.write(rewrite.pending.data(), rewrite.pending.size());
    return {Status::Remapped, std::move(rewrite.out.mBuffer)};
}

std::string encodeMovePlayer(MovePlayerSpec const& s) {
    if (!validPose(s)) return {};
    ByteBuffer buf;
    buf.writeUnsignedVarInt64(s.runtimeId);
    writePosition(buf, s);
    writeRotation(buf, s);
    buf.writeByte(s.teleport ? 2 : 0);
    buf.writeBool(s.onGround);
    buf.writeUnsignedVarInt64(0);
    buf.writeBool(s.teleport);
    if (s.teleport) {
        buf.writeUnsignedInt(0);
        buf.writeUnsignedInt(0);
    }
    buf.writeUnsignedVarInt64(s.tick);
    return std::move(buf.mBuffer);
}

std::string encodeMoveAbsoluteActor(MoveAbsoluteActorSpec const& s) {
    if (!validPose(s)) return {};
    ByteBuffer buf;
    buf.writeUnsignedVarInt64(s.runtimeId);
    buf.writeByte(static_cast<uint8_t>((s.onGround ? 1 : 0) | (s.teleport ? 2 : 0)));
    writePosition(buf, s);
    buf.writeByte(quantizeAngleByte(s.pitch));
    buf.writeByte(quantizeAngleByte(s.yaw));
    buf.writeByte(quantizeAngleByte(s.headYaw));
    return std::move(buf.mBuffer);
}

namespace {

constexpr uint32_t kMaxEntries = 8192;
constexpr uint32_t kMaxOffsets = 4096;

bool readCenter(ByteBuffer& buf, int32_t& x, int32_t& y, int32_t& z) {
    auto const cx = buf.getUnsignedInt();
    auto const cy = buf.getUnsignedInt();
    auto const cz = buf.getUnsignedInt();
    if (!cx || !cy || !cz) return false;
    x = static_cast<int32_t>(cx.value());
    y = static_cast<int32_t>(cy.value());
    z = static_cast<int32_t>(cz.value());
    return true;
}

bool readOffset(ByteBuffer& buf, SubChunkRequestOffset& offset) {
    auto const x = buf.getByte();
    auto const y = buf.getByte();
    auto const z = buf.getByte();
    if (!x || !y || !z) return false;
    offset = {static_cast<int8_t>(x.value()), static_cast<int8_t>(y.value()), static_cast<int8_t>(z.value())};
    return true;
}

std::optional<SubChunkCoord> absoluteCoord(SubChunkCoord center, SubChunkRequestOffset offset) {
    int64_t const x = static_cast<int64_t>(center.x) + offset.dx;
    int64_t const y = static_cast<int64_t>(center.y) + offset.dy;
    int64_t const z = static_cast<int64_t>(center.z) + offset.dz;
    if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(y) || !std::in_range<int32_t>(z)) return std::nullopt;
    return SubChunkCoord{center.dimension, static_cast<int32_t>(x), static_cast<int32_t>(y), static_cast<int32_t>(z)};
}

SubChunkHeightMap wireMap(uint8_t type, std::optional<HeightMap> const& data) {
    return {type, data ? std::string(reinterpret_cast<char const*>(data->data()), data->size()) : std::string{}};
}
void appendEntry(SubChunkPacket& packet, SubChunkRequestOffset offset, SubChunkEntryData const& data) {
    auto& entry  = packet.entries.emplace_back();
    entry.dx     = offset.dx;
    entry.dy     = offset.dy;
    entry.dz     = offset.dz;
    entry.result = data.result;
    if (data.serializedSubChunk) entry.payload = *data.serializedSubChunk;
    entry.heightMap        = wireMap(data.heightMapType, data.heightMapData);
    entry.renderHeightMap  = wireMap(data.renderHeightMapType, data.renderHeightMapData);
    entry.blobId           = data.blobId;
    packet.cacheEnabled   |= entry.blobId.has_value();
}
} // namespace

std::optional<LevelChunkHeader> parseLevelChunkHeader(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto       x     = buf.getVarInt();
    auto       z     = buf.getVarInt();
    auto       dim   = buf.getVarInt();
    auto       count = buf.getUnsignedVarInt();
    if (!x || !z || !dim || !count) return {};
    bool request = count.value() >= UINT32_MAX - 1;
    if (request) {
        if (count.value() == UINT32_MAX - 1 && (!buf.getByte() || !buf.getByte())) return {};
    } else if (!readFlag(buf, request) || (request && !buf.getVarInt())) return {};
    bool cache{};
    if (!readFlag(buf, cache)) return {};
    return LevelChunkHeader{dim.value(), x.value(), z.value(), cache, request};
} catch (...) {
    return {};
}

std::string encodeSubChunkPacket(
    int32_t                            dimension,
    int32_t                            centerX,
    int32_t                            centerY,
    int32_t                            centerZ,
    std::span<SubChunkEntryData const> entries
) {
    if (entries.size() > kMaxEntries) return {};
    SubChunkPacket packet{dimension, centerX, centerY, centerZ, false, false, {}};
    for (auto const& entry : entries) {
        if (entry.coord.dimension != dimension) return {};
        int64_t const dx = static_cast<int64_t>(entry.coord.x) - centerX;
        int64_t const dy = static_cast<int64_t>(entry.coord.y) - centerY;
        int64_t const dz = static_cast<int64_t>(entry.coord.z) - centerZ;
        if (!std::in_range<int8_t>(dx) || !std::in_range<int8_t>(dy) || !std::in_range<int8_t>(dz)) return {};
        SubChunkRequestOffset const offset{
            static_cast<int8_t>(dx),
            static_cast<int8_t>(dy),
            static_cast<int8_t>(dz),
        };
        appendEntry(packet, offset, entry);
    }
    return encodeSubChunkPacket(packet).payload;
}

bool parseSubChunkPacketEntries(std::string_view payload, std::vector<SubChunkEntryData>& out) {
    DecodedSubChunkPacket decoded;
    if (!parseSubChunkPacket(payload, decoded)) return false;
    out.insert(
        out.end(),
        std::make_move_iterator(decoded.entries.begin()),
        std::make_move_iterator(decoded.entries.end())
    );
    return true;
}

std::optional<DecodedSubChunkRequest> decodeSubChunkRequestPacket(std::string_view payload) noexcept try {
    // A 20-byte Cereal request can also look like an empty fixed-width request.
    for (bool cereal : {true, false}) {
        ByteBuffer             buf(payload);
        DecodedSubChunkRequest request;
        if (cereal) {
            auto const dim = buf.getVarInt();
            if (!dim) continue;
            request.dimension = dim.value();
        } else {
            auto const dim = buf.getUnsignedInt();
            if (!dim) continue;
            request.dimension = static_cast<int32_t>(dim.value());
        }
        auto const count = cereal ? buf.getUnsignedVarInt() : buf.getUnsignedInt();
        if (!count || count.value() > kMaxOffsets || payload.size() - buf.mReadPointer != 3u * count.value() + 12u) {
            continue;
        }
        request.offsets.resize(count.value());
        for (auto& offset : request.offsets) {
            if (!readOffset(buf, offset)) return std::nullopt;
        }
        if (!readCenter(buf, request.centerX, request.centerY, request.centerZ)) return std::nullopt;
        return request;
    }
    return std::nullopt;
} catch (...) {
    return {};
}

std::string encodeSubChunkResponsePacket(
    int32_t                                                                        dimension,
    int32_t                                                                        centerX,
    int32_t                                                                        centerY,
    int32_t                                                                        centerZ,
    std::span<SubChunkRequestOffset const>                                         offsets,
    std::unordered_map<SubChunkCoord, SubChunkEntryData, SubChunkCoordHash> const& index,
    std::size_t*                                                                   outMatchedCount,
    std::size_t*                                                                   outAllAirCount
) {
    if (outMatchedCount) *outMatchedCount = 0;
    if (outAllAirCount) *outAllAirCount = 0;
    if (offsets.size() > kMaxEntries) return {};
    SubChunkCoord const center{dimension, centerX, centerY, centerZ};
    SubChunkPacket      packet{dimension, centerX, centerY, centerZ, false, false, {}};
    SubChunkEntryData   air;
    air.result          = kSubChunkResultSuccessAllAir;
    std::size_t matched = 0;
    for (auto const& offset : offsets) {
        auto const coord = absoluteCoord(center, offset);
        if (!coord) return {};
        auto const it = index.find(*coord);
        appendEntry(packet, offset, it == index.end() ? air : it->second);
        if (it != index.end()) ++matched;
    }
    auto result = encodeSubChunkPacket(packet);
    if (result.payload.empty()) return {};
    if (outMatchedCount) *outMatchedCount = matched;
    if (outAllAirCount) *outAllAirCount = offsets.size() - matched;
    return std::move(result.payload);
}

EncodedPersistentChunkPackets encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) {
    if (col.subChunks.size() > kMaxEntries || !std::in_range<uint32_t>(col.biomesAndBorders.size())) return {};
    ByteBuffer level;
    level.writeVarInt(col.chunkX);
    level.writeVarInt(col.chunkZ);
    level.writeVarInt(col.dimensionId);
    level.writeUnsignedVarInt(0);
    level.writeBool(true);
    level.writeVarInt(-1);
    level.writeBool(false);
    level.writeUnsignedVarInt(0);
    level.writeString(col.biomesAndBorders);
    level.writeBool(false); // ClientBiomeUpdate

    SubChunkPacket      chunks{col.dimensionId, col.chunkX, col.minimumSubChunkY, col.chunkZ, false, false, {}};
    SubChunkCoord const center{col.dimensionId, col.chunkX, col.minimumSubChunkY, col.chunkZ};

    for (auto const& sub : col.subChunks) {
        SubChunkRequestOffset const offset{sub.offsetX, sub.offsetY, sub.offsetZ};
        if (!absoluteCoord(center, offset)) return {};
        SubChunkEntryData entry;
        entry.result = sub.allAir ? kSubChunkResultSuccessAllAir : kSubChunkResultSuccess;

        entry.heightMapType = static_cast<uint8_t>(sub.heightMapType);
        if (entry.heightMapType == 1) {
            if (sub.heightMapBytes.size() != 256) return {};
            std::memcpy(entry.heightMapData.emplace().data(), sub.heightMapBytes.data(), 256);
        }
        appendEntry(chunks, offset, entry);
        if (!sub.allAir || !sub.serializedSubChunk.empty()) chunks.entries.back().payload = sub.serializedSubChunk;
    }
    auto encoded = encodeSubChunkPacket(chunks);
    if (!col.subChunks.empty() && encoded.payload.empty()) return {};
    return {std::move(level.mBuffer), std::move(encoded.payload)};
}

std::optional<int32_t> extractPacketDimension(uint16_t packetId, std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    if (packetId == PacketIds::FullChunkData) { // FullChunkData: [chunkX: varint][chunkZ: varint][dimensionId: varint]
        if (!buf.getVarInt() || !buf.getVarInt()) return std::nullopt;
    } else if (packetId == PacketIds::SubChunkPacket) { // SubChunkPacket
        bool cache{};
        if (!readFlag(buf, cache)) return std::nullopt;
    } else if (packetId == PacketIds::ChangeDimension) { // ChangeDimension: [dimensionId: zigzag varint]
    } else {
        return std::nullopt;
    }
    auto const dimension = buf.getVarInt();
    if (!dimension) return std::nullopt;
    return dimension.value();
} catch (...) {
    return {};
}

std::string encodeSetTime(int32_t time) {
    ByteBuffer buf;
    buf.writeVarInt(time);
    return std::move(buf.mBuffer);
}

std::optional<SetTimePacketView> parseSetTime(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const time = buf.getVarInt();
    if (!time) return std::nullopt;
    return SetTimePacketView{.time = time.value()};
} catch (...) {
    return {};
}

std::string encodeLevelEvent(int32_t eventId, float x, float y, float z, int32_t data) {
    ByteBuffer buf;
    buf.writeVarInt(eventId);
    buf.writeFloat(x);
    buf.writeFloat(y);
    buf.writeFloat(z);
    buf.writeVarInt(data);
    return std::move(buf.mBuffer);
}

std::optional<LevelEventPacketView> parseLevelEvent(std::string_view payload) noexcept try {
    ByteBuffer           buf(payload);
    LevelEventPacketView out;
    auto const           eventId = buf.getVarInt();
    if (!eventId) return std::nullopt;
    out.eventId = eventId.value();
    if (!readFloat(buf, out.x) || !readFloat(buf, out.y) || !readFloat(buf, out.z)) return std::nullopt;
    auto const data = buf.getVarInt();
    if (!data) return std::nullopt;
    out.data = data.value();
    return out;
} catch (...) {
    return {};
}

namespace {

constexpr uint64_t kMaxGameRuleNameLength    = 64;
constexpr uint32_t kMaxGameRuleCount         = 256;
constexpr uint64_t kMaxWireStringLength      = 256;
constexpr uint64_t kMaxObjectiveStringLength = 4096;

bool knownGameRuleType(uint32_t type) noexcept try {
    return type == static_cast<uint32_t>(GameRuleType::Invalid) || type == static_cast<uint32_t>(GameRuleType::Bool)
        || type == static_cast<uint32_t>(GameRuleType::Int) || type == static_cast<uint32_t>(GameRuleType::Float);
} catch (...) {
    return {};
}

bool readGameRuleValue(ByteBuffer& buf, GameRuleEntry& entry) noexcept try {
    switch (entry.type) {
    case GameRuleType::Invalid:
        return true;
    case GameRuleType::Bool: {
        auto const value = buf.getByte();
        if (!value || value.value() > 1u) return false;
        entry.boolValue = value.value() != 0u;
        return true;
    }
    case GameRuleType::Int: {
        // GameRulesChanged writes a fixed little-endian uint32, not a zigzag varint.
        auto const value = buf.getUnsignedInt();
        if (!value) return false;
        entry.intBits = value.value();
        return true;
    }
    case GameRuleType::Float: {
        auto const value = buf.getFloat();
        if (!value || !std::isfinite(value.value())) return false;
        entry.floatValue = value.value();
        return true;
    }
    }
    return false;
} catch (...) {
    return {};
}

} // namespace

std::optional<GameRulesChangedPacketView> parseGameRulesChanged(std::string_view payload) noexcept try {
    ByteBuffer                 buf(payload);
    GameRulesChangedPacketView out;
    auto const                 count = buf.getUnsignedVarInt();
    if (!count || count.value() > kMaxGameRuleCount) return std::nullopt;
    out.rules.reserve(count.value());
    for (uint32_t index = 0; index < count.value(); ++index) {
        GameRuleEntry entry;
        auto          name = buf.getString(kMaxGameRuleNameLength);
        if (!name) return std::nullopt;
        entry.name          = std::move(name.value());
        auto const editable = buf.getByte();
        if (!editable || editable.value() > 1u) return std::nullopt;
        entry.editable  = editable.value() != 0u;
        auto const type = buf.getUnsignedVarInt();
        if (!type || !knownGameRuleType(type.value())) return std::nullopt;
        entry.type = static_cast<GameRuleType>(type.value());
        if (!readGameRuleValue(buf, entry)) return std::nullopt;
        out.rules.push_back(std::move(entry));
    }
    return out;
} catch (...) {
    return {};
}

std::string encodeGameRulesChanged(std::span<GameRuleEntry const> rules) {
    ByteBuffer buf;
    uint32_t   validCount = 0;
    for (auto const& rule : rules) {
        if (knownGameRuleType(static_cast<uint32_t>(rule.type))) ++validCount;
    }
    buf.writeUnsignedVarInt(validCount);
    for (auto const& rule : rules) {
        if (!knownGameRuleType(static_cast<uint32_t>(rule.type))) continue;
        buf.writeString(rule.name);
        buf.writeBool(rule.editable);
        buf.writeUnsignedVarInt(static_cast<uint32_t>(rule.type));
        switch (rule.type) {
        case GameRuleType::Invalid:
            break;
        case GameRuleType::Bool:
            buf.writeBool(rule.boolValue);
            break;
        case GameRuleType::Int:
            buf.writeUnsignedInt(rule.intBits);
            break;
        case GameRuleType::Float:
            buf.writeFloat(rule.floatValue);
            break;
        }
    }
    return std::string(buf.view());
}

std::optional<AddActorHeader> parseAddActorHeader(std::string_view payload) noexcept try {
    ByteBuffer     buf(payload);
    AddActorHeader out;
    auto const     unique = buf.getVarInt64();
    if (!unique) return std::nullopt;
    out.uniqueId       = unique.value();
    auto const runtime = buf.getUnsignedVarInt64();
    if (!runtime) return std::nullopt;
    out.runtimeId  = runtime.value();
    auto actorType = buf.getString(kMaxWireStringLength);
    if (!actorType) return std::nullopt;
    out.actorType = std::move(actorType.value());
    float velocity{};
    if (!readFloat(buf, out.x) || !readFloat(buf, out.y) || !readFloat(buf, out.z) || !readFloat(buf, velocity)
        || !readFloat(buf, velocity) || !readFloat(buf, velocity) || !readFloat(buf, out.pitch)
        || !readFloat(buf, out.yaw) || !readFloat(buf, out.headYaw)) {
        return std::nullopt;
    }
    auto const remaining = payload.size() - static_cast<std::size_t>(buf.mReadPointer);
    if (remaining >= sizeof(float)) {
        if (!readFloat(buf, out.bodyYaw)) return std::nullopt;
    } else {
        out.bodyYaw = out.yaw;
    }
    return out;
} catch (...) {
    return {};
}

std::string encodeRemoveActor(int64_t uniqueId) {
    ByteBuffer buf;
    buf.writeVarInt64(uniqueId);
    return std::move(buf.mBuffer);
}

std::optional<int64_t> parseRemoveActorUniqueId(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const unique = buf.getVarInt64();
    if (!unique) return std::nullopt;
    return unique.value();
} catch (...) {
    return {};
}

std::optional<SetDisplayObjectiveHeader> parseSetDisplayObjectiveHeader(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto       displaySlot = buf.getString(kMaxObjectiveStringLength);
    if (!displaySlot) return std::nullopt;
    auto objectiveName = buf.getString(kMaxObjectiveStringLength);
    if (!objectiveName) return std::nullopt;
    return SetDisplayObjectiveHeader{
        .displaySlot   = std::move(displaySlot.value()),
        .objectiveName = std::move(objectiveName.value()),
    };
} catch (...) {
    return {};
}

std::optional<std::string> parseRemoveObjectiveName(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto       name = buf.getString(kMaxObjectiveStringLength);
    if (!name || buf.mReadPointer != payload.size()) return std::nullopt;
    return std::move(name.value());
} catch (...) {
    return {};
}

std::string encodeRemoveObjective(std::string_view objectiveName) {
    ByteBuffer buf;
    buf.writeString(objectiveName);
    return std::move(buf.mBuffer);
}

std::optional<ContainerOpenHeader> parseContainerOpenHeader(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const containerId   = buf.getByte();
    auto const containerType = buf.getByte();
    if (!containerId || !containerType) return std::nullopt;
    auto const blockX = buf.getVarInt();
    auto const blockY = buf.getVarInt();
    auto const blockZ = buf.getVarInt();
    auto const entity = buf.getVarInt64();
    if (!blockX || !blockY || !blockZ || !entity || buf.mReadPointer != payload.size()) return std::nullopt;
    return ContainerOpenHeader{
        .containerId    = static_cast<int8_t>(containerId.value()),
        .containerType  = static_cast<int8_t>(containerType.value()),
        .blockX         = blockX.value(),
        .blockY         = blockY.value(),
        .blockZ         = blockZ.value(),
        .entityUniqueId = entity.value(),
    };
} catch (...) {
    return {};
}

std::optional<ContainerCloseHeader> parseContainerCloseHeader(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const containerId     = buf.getByte();
    auto const containerType   = buf.getByte();
    auto const serverInitiated = buf.getByte();
    if (!containerId || !containerType || !serverInitiated || serverInitiated.value() > 1u
        || buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return ContainerCloseHeader{
        .containerId          = static_cast<int8_t>(containerId.value()),
        .containerType        = static_cast<int8_t>(containerType.value()),
        .serverInitiatedClose = serverInitiated.value() != 0u,
    };
} catch (...) {
    return {};
}

std::string encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) {
    ByteBuffer buf;
    buf.writeByte(static_cast<uint8_t>(containerId));
    buf.writeByte(static_cast<uint8_t>(containerType));
    buf.writeBool(serverInitiatedClose);
    return std::move(buf.mBuffer);
}

std::optional<UpdateTradeHeader> parseUpdateTradeHeader(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const containerId   = buf.getByte();
    auto const containerType = buf.getByte();
    if (!containerId || !containerType) return std::nullopt;
    auto const size              = buf.getVarInt();
    auto const traderTier        = buf.getVarInt();
    auto const entity            = buf.getVarInt64();
    auto const lastTradingPlayer = buf.getVarInt64();
    if (!size || !traderTier || !entity || !lastTradingPlayer) return std::nullopt;
    return UpdateTradeHeader{
        .containerId       = static_cast<int8_t>(containerId.value()),
        .containerType     = static_cast<int8_t>(containerType.value()),
        .size              = size.value(),
        .traderTier        = traderTier.value(),
        .entityUniqueId    = entity.value(),
        .lastTradingPlayer = lastTradingPlayer.value(),
    };
} catch (...) {
    return {};
}

std::optional<UpdateEquipHeader> parseUpdateEquipHeader(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const containerId   = buf.getByte();
    auto const containerType = buf.getByte();
    if (!containerId || !containerType) return std::nullopt;
    auto const size   = buf.getVarInt();
    auto const entity = buf.getVarInt64();
    if (!size || !entity) return std::nullopt;
    return UpdateEquipHeader{
        .containerId    = static_cast<int8_t>(containerId.value()),
        .containerType  = static_cast<int8_t>(containerType.value()),
        .size           = size.value(),
        .entityUniqueId = entity.value(),
    };
} catch (...) {
    return {};
}

namespace {

constexpr uint32_t kArmorContainerId = 120u;

std::optional<std::string_view> readItemStackDescriptorWire(std::string_view& bytes, ArmorWireMode mode) noexcept {
    if (mode == ArmorWireMode::Unknown) return std::nullopt;
    std::string_view const start = bytes;

    if (mode == ArmorWireMode::ManualOnly) {
        auto const itemId = readZigZagVarInt32(bytes);
        if (!itemId) return std::nullopt;
        if (*itemId == 0) {
            return start.substr(0, start.size() - bytes.size());
        }
    } else {
        if (bytes.size() < 2) return std::nullopt;
        bytes.remove_prefix(2); // i16 LE itemId; CerealOnly never early-returns.
    }

    if (bytes.size() < 2) return std::nullopt;
    bytes.remove_prefix(2); // u16 LE count.

    if (!readEquipmentVarUInt32(bytes)) return std::nullopt; // uvarint32 aux.

    if (bytes.empty()) return std::nullopt;
    auto const hasNetId = static_cast<uint8_t>(bytes.front());
    bytes.remove_prefix(1);
    if (hasNetId > 1u) return std::nullopt;
    if (hasNetId == 1u && !readZigZagVarInt32(bytes)) return std::nullopt; // zigzag_varint32 netId.

    if (!readEquipmentVarUInt32(bytes)) return std::nullopt; // uvarint32 blockRuntimeId.

    auto const extraLen = readEquipmentVarUInt32(bytes); // uvarint32 extraLen.
    if (!extraLen || *extraLen > bytes.size()) return std::nullopt;
    bytes.remove_prefix(*extraLen);

    return start.substr(0, start.size() - bytes.size());
}

bool parseArmorDescriptors5(
    std::string_view                bytes,
    ArmorWireMode                   mode,
    std::array<std::string_view, 5>& out
) noexcept {
    if (mode == ArmorWireMode::Unknown) return false;
    for (auto& slot : out) {
        auto const desc = readItemStackDescriptorWire(bytes, mode);
        if (!desc) return false;
        slot = *desc;
    }
    return bytes.empty();
}

} // namespace

ArmorWireMode detectMobArmorEquipmentMode(std::string_view payload) noexcept {
    auto const runtimeId = readVarUInt(payload);
    if (!runtimeId || payload.size() > kMaxEquipmentBytes) return ArmorWireMode::Unknown;
    std::array<std::string_view, 5> cerealSlots{};
    std::array<std::string_view, 5> manualSlots{};
    bool const cerealOk = parseArmorDescriptors5(payload, ArmorWireMode::CerealOnly, cerealSlots);
    bool const manualOk = parseArmorDescriptors5(payload, ArmorWireMode::ManualOnly, manualSlots);
    if (cerealOk == manualOk) return ArmorWireMode::Unknown;
    return cerealOk ? ArmorWireMode::CerealOnly : ArmorWireMode::ManualOnly;
}

std::optional<ParsedMobArmorEquipment>
parseMobArmorEquipment(std::string_view payload, ArmorWireMode expectedMode) {
    auto const runtimeId = readVarUInt(payload);
    if (!runtimeId || payload.size() > kMaxEquipmentBytes) return std::nullopt;

    ArmorWireMode                   mode = expectedMode;
    std::array<std::string_view, 5> slotViews{};
    if (mode == ArmorWireMode::Unknown) {
        std::array<std::string_view, 5> cerealSlots{};
        std::array<std::string_view, 5> manualSlots{};
        bool const cerealOk = parseArmorDescriptors5(payload, ArmorWireMode::CerealOnly, cerealSlots);
        bool const manualOk = parseArmorDescriptors5(payload, ArmorWireMode::ManualOnly, manualSlots);
        if (cerealOk == manualOk) return std::nullopt;
        mode      = cerealOk ? ArmorWireMode::CerealOnly : ArmorWireMode::ManualOnly;
        slotViews = cerealOk ? cerealSlots : manualSlots;
    } else if (!parseArmorDescriptors5(payload, mode, slotViews)) {
        return std::nullopt;
    }

    ParsedMobArmorEquipment out;
    out.runtimeId = *runtimeId;
    out.mode      = mode;
    for (std::size_t i = 0; i < out.slots.size(); ++i) {
        out.slots[i] = std::string(slotViews[i]);
    }
    return out;
}

std::optional<ParsedArmorSlotUpdate>
parseInventorySlotArmor(std::string_view payload, ArmorWireMode mode) {
    if (mode == ArmorWireMode::Unknown || payload.size() > kMaxEquipmentBytes) return std::nullopt;
    auto const containerId = readEquipmentVarUInt32(payload);
    if (!containerId || *containerId != kArmorContainerId) return std::nullopt;
    auto const slot = readEquipmentVarUInt32(payload);
    if (!slot || *slot >= 5u) return std::nullopt;
    if (payload.size() < 2) return std::nullopt;
    auto const hasFullContainerName = static_cast<uint8_t>(payload[0]);
    auto const hasStorageItem       = static_cast<uint8_t>(payload[1]);
    payload.remove_prefix(2);
    if (hasFullContainerName != 0u || hasStorageItem != 0u) return std::nullopt;
    auto const desc = readItemStackDescriptorWire(payload, mode);
    if (!desc || !payload.empty()) return std::nullopt;
    return ParsedArmorSlotUpdate{.slot = *slot, .descriptor = std::string(*desc)};
}

std::optional<std::array<std::string, 5>>
parseInventoryContentArmor(std::string_view payload, ArmorWireMode mode) {
    if (mode == ArmorWireMode::Unknown || payload.size() > kMaxEquipmentBytes) return std::nullopt;
    auto const containerId = readEquipmentVarUInt32(payload);
    if (!containerId || *containerId != kArmorContainerId) return std::nullopt;
    auto const count = readEquipmentVarUInt32(payload);
    if (!count || *count != 5u) return std::nullopt;
    std::array<std::string_view, 5> slotViews{};
    for (auto& slot : slotViews) {
        auto const desc = readItemStackDescriptorWire(payload, mode);
        if (!desc) return std::nullopt;
        slot = *desc;
    }
    std::size_t const expectedTrailer = mode == ArmorWireMode::CerealOnly ? 10u : 3u;
    if (payload.size() != expectedTrailer) return std::nullopt;
    for (char ch : payload) {
        if (ch != 0) return std::nullopt;
    }
    std::array<std::string, 5> out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = std::string(slotViews[i]);
    }
    return out;
}

std::optional<std::string>
encodeMobArmorEquipment(uint64_t runtimeId, std::array<std::string, 5> const& slots) {
    if (!validRuntimeId(runtimeId)) return std::nullopt;
    std::size_t total = 10u; // Max uvarint64 bytes.
    for (auto const& slot : slots) {
        if (slot.empty() || slot.size() > kMaxEquipmentBytes || total > kMaxEquipmentBytes - slot.size()) {
            return std::nullopt;
        }
        total += slot.size();
    }
    ByteBuffer buf;
    buf.writeUnsignedVarInt64(runtimeId);
    for (auto const& slot : slots) {
        buf.mBuffer.append(slot);
    }
    return std::move(buf.mBuffer);
}

std::optional<ChangeDimensionTarget> parseChangeDimension(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const dimensionId = buf.getVarInt();
    if (!dimensionId) return std::nullopt;
    ChangeDimensionTarget target{.dimensionId = dimensionId.value()};
    if (buf.view().size() - buf.mReadPointer >= 12) {
        float x{};
        float y{};
        float z{};
        if (readFloat(buf, x) && readFloat(buf, y) && readFloat(buf, z)) {
            target.x           = x;
            target.y           = y;
            target.z           = z;
            target.hasPosition = true;
        }
    }
    return target;
} catch (...) {
    return {};
}

} // namespace playback::core::protocol
