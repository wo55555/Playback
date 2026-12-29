#include "playback/core/recording/WorldCapture.h"

#include "playback/configuration/ConfigStore.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/io/ReplayPackArchive.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/game/System.h"
#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/CameraPresentationCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/RenderAudioCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"
#include "playback/io/ArchiveEntryWriter.h"
#include "playback/media/ImageCodec.h"
#include "playback/core/protocol/CustomPacketFilter.h"
#include "playback/core/protocol/PacketLifecycle.h"
#include "playback/utils/Log.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <limits>
#include <span>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>

namespace playback::core::recording {

namespace {

template <typename T>
void appendMoved(std::vector<T>& dst, std::vector<T>& src) {
    if (src.empty()) return;
    dst.insert(dst.end(), std::make_move_iterator(src.begin()), std::make_move_iterator(src.end()));
    src.clear();
}


// Wire ID of the version-zero registration handshake. It never enters the replay timeline.
constexpr uint64_t kRegistrationPacketId = 0xbf7bd08f9f419cdaull;
struct LocalIdentity {
    std::optional<int64_t>                 uniqueId;
    std::optional<uint64_t>                runtimeId;
    std::optional<std::array<uint8_t, 16>> uuid;
};
LocalIdentity localIdentity(game::SessionState const& state) {
    LocalIdentity result;
    if (!state.guard.sessionId || !state.localIdentityTrusted) return result;
    if (state.localActorId) result.uniqueId = state.localActorId;
    if (state.localRuntimeId) result.runtimeId = state.localRuntimeId;
    if (state.localPlayerUuid) result.uuid = state.localPlayerUuid;
    return result;
}

bool conflicts(protocol::LocalPlayerRemapSpec const& spec, LocalIdentity const& live) {
    return (spec.sourceUniqueId && live.uniqueId && spec.sourceUniqueId != live.uniqueId)
        || (spec.sourceRuntimeId && live.runtimeId && spec.sourceRuntimeId != live.runtimeId)
        || (spec.sourceUuid && live.uuid && spec.sourceUuid != live.uuid);
}

[[nodiscard]] bool isPassiveCachePacket(uint16_t packetId, packet::PacketLifecycleSemantics const& semantics) noexcept {
    return packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket
        || packetId == core::protocol::PacketIds::SetTime || packetId == core::protocol::PacketIds::PlayerList
        || packetId == core::protocol::PacketIds::PlayerSkin || semantics.isConfiguration();
}

namespace ids = protocol::PacketIds;
constexpr uint16_t kPlayerHotbar     = 48;
constexpr uint16_t kInventoryContent = 49;
constexpr uint16_t kInventorySlot    = 50;
constexpr uint32_t kContainerInv     = 0;
constexpr uint32_t kContainerOffhand = 119;
constexpr uint32_t kContainerArmor   = 120;
constexpr size_t   kHudInvSlots      = 36;
constexpr size_t   kHudArmorSlots    = 4;
constexpr size_t   kHudOffhandKey    = kHudInvSlots + kHudArmorSlots;
constexpr size_t   kHudSlotCount     = kHudOffhandKey + 1;

std::optional<size_t> localHudSlotIndex(uint32_t containerId, uint32_t slot) noexcept {
    if (containerId == kContainerInv && slot < kHudInvSlots) return static_cast<size_t>(slot);
    if (containerId == kContainerArmor && slot < kHudArmorSlots) return kHudInvSlots + static_cast<size_t>(slot);
    if (containerId == kContainerOffhand && slot == 0) return kHudOffhandKey;
    return std::nullopt;
}

std::optional<size_t> localHudContentBucket(uint32_t containerId) noexcept {
    switch (containerId) {
    case kContainerInv: return 0;
    case kContainerOffhand: return 1;
    case kContainerArmor: return 2;
    default: return std::nullopt;
    }
}

std::optional<uint32_t> readLocalHudVarUInt32(std::string_view& bytes) noexcept {
    auto const value = protocol::readVarUInt(bytes);
    if (!value || *value > (std::numeric_limits<uint32_t>::max)()) return std::nullopt;
    return static_cast<uint32_t>(*value);
}

std::optional<int32_t> readLocalHudZigZag32(std::string_view& bytes) noexcept {
    auto const raw = readLocalHudVarUInt32(bytes);
    if (!raw) return std::nullopt;
    return static_cast<int32_t>((*raw >> 1) ^ (~(*raw & 1u) + 1u));
}

std::optional<std::string_view> readLocalHudDescriptor(std::string_view& bytes, protocol::ArmorWireMode mode) noexcept {
    if (mode == protocol::ArmorWireMode::Unknown) return std::nullopt;
    std::string_view const start = bytes;
    if (mode == protocol::ArmorWireMode::ManualOnly) {
        auto const itemId = readLocalHudZigZag32(bytes);
        if (!itemId) return std::nullopt;
        if (*itemId == 0) return start.substr(0, start.size() - bytes.size());
    } else {
        if (bytes.size() < 2) return std::nullopt;
        bytes.remove_prefix(2);
    }
    if (bytes.size() < 2) return std::nullopt;
    bytes.remove_prefix(2); // u16 count
    if (!readLocalHudVarUInt32(bytes)) return std::nullopt; // aux
    if (bytes.empty()) return std::nullopt;
    auto const hasNetId = static_cast<uint8_t>(bytes.front());
    bytes.remove_prefix(1);
    if (hasNetId > 1u) return std::nullopt;
    if (hasNetId == 1u && !readLocalHudZigZag32(bytes)) return std::nullopt;
    if (!readLocalHudVarUInt32(bytes)) return std::nullopt; // blockRuntimeId
    auto const extraLen = readLocalHudVarUInt32(bytes);
    if (!extraLen || *extraLen > bytes.size()) return std::nullopt;
    bytes.remove_prefix(*extraLen);
    return start.substr(0, start.size() - bytes.size());
}

std::string buildInventorySlotPayload(uint32_t containerId, uint32_t slot, std::string_view descriptor) {
    format::ByteBuffer wire;
    wire.writeUnsignedVarInt(containerId);
    wire.writeUnsignedVarInt(slot);
    wire.writeByte(0); // hasFullContainerName = false
    wire.writeByte(0); // hasStorageItem = false
    wire.mBuffer.append(descriptor);
    return std::move(wire.mBuffer);
}

bool parseInventoryContentIntoSlots(
    uint32_t                                               containerId,
    std::string_view                                       payload,
    protocol::ArmorWireMode                                expectedMode,
    std::array<std::optional<std::string>, kHudSlotCount>& outSlots
) {
    if (containerId == kContainerArmor) {
        std::optional<std::array<std::string, 5>> parsed;
        if (expectedMode != protocol::ArmorWireMode::Unknown) {
            parsed = protocol::parseInventoryContentArmor(payload, expectedMode);
        } else {
            auto cereal = protocol::parseInventoryContentArmor(payload, protocol::ArmorWireMode::CerealOnly);
            auto manual = protocol::parseInventoryContentArmor(payload, protocol::ArmorWireMode::ManualOnly);
            if (cereal.has_value() == manual.has_value()) return false;
            parsed = cereal ? std::move(cereal) : std::move(manual);
        }
        if (!parsed) return false;
        for (uint32_t i = 0; i < kHudArmorSlots; ++i) {
            if (auto idx = localHudSlotIndex(containerId, i)) {
                outSlots[*idx] = buildInventorySlotPayload(containerId, i, (*parsed)[i]);
            }
        }
        return true;
    }
    auto tryMode = [&](protocol::ArmorWireMode mode) -> std::optional<std::vector<std::string_view>> {
        if (mode == protocol::ArmorWireMode::Unknown) return std::nullopt;
        std::string_view bytes = payload;
        auto const       cid   = readLocalHudVarUInt32(bytes);
        auto const       count = readLocalHudVarUInt32(bytes);
        if (!cid || *cid != containerId || !count || *count == 0 || *count > 256u) return std::nullopt;
        std::vector<std::string_view> descriptors;
        descriptors.reserve(*count);
        for (uint32_t i = 0; i < *count; ++i) {
            auto desc = readLocalHudDescriptor(bytes, mode);
            if (!desc) return std::nullopt;
            descriptors.push_back(*desc);
        }
        size_t const expectedTrailer = mode == protocol::ArmorWireMode::CerealOnly ? 10u : 3u;
        if (bytes.size() != expectedTrailer) return std::nullopt;
        for (char ch : bytes) {
            if (ch != 0) return std::nullopt;
        }
        return descriptors;
    };
    std::optional<std::vector<std::string_view>> descriptors;
    if (expectedMode != protocol::ArmorWireMode::Unknown) {
        descriptors = tryMode(expectedMode);
    } else {
        auto cereal = tryMode(protocol::ArmorWireMode::CerealOnly);
        auto manual = tryMode(protocol::ArmorWireMode::ManualOnly);
        if (cereal.has_value() == manual.has_value()) return false;
        descriptors = cereal ? std::move(cereal) : std::move(manual);
    }
    if (!descriptors) return false;
    for (uint32_t i = 0; i < descriptors->size(); ++i) {
        if (auto idx = localHudSlotIndex(containerId, i)) {
            outSlots[*idx] = buildInventorySlotPayload(containerId, i, (*descriptors)[i]);
        }
    }
    return true;
}

bool sameAfterRuntimeId(std::string_view lhs, uint64_t lhsId, std::string_view rhs, uint64_t rhsId) noexcept {
    return protocol::readVarUInt(lhs) == lhsId && protocol::readVarUInt(rhs) == rhsId && lhs == rhs;
}

bool isLocalArmorEquipment(format::SerializedPacket const& packet, uint64_t runtimeId) noexcept {
    if (packet.packetId != ids::MobArmorEquipment) return false;
    std::string_view bytes = packet.payload;
    return protocol::readVarUInt(bytes) == runtimeId;
}

bool isLocalOffhandEquipment(format::SerializedPacket const& packet, uint64_t runtimeId) noexcept {
    if (packet.packetId != ids::PlayerEquipment) return false;
    std::string_view bytes = packet.payload;
    return protocol::readVarUInt(bytes) == runtimeId && bytes.size() >= 4
        && static_cast<uint8_t>(bytes.back()) == kContainerOffhand;
}

void appendDistinctLocalPacket(
    std::vector<format::SerializedPacket>& packets,
    format::SerializedPacket               packet,
    uint64_t                               runtimeId,
    bool                                   offhand
) {
    auto const last = std::find_if(packets.rbegin(), packets.rend(), [&](auto const& existing) {
        if (packet.packetId == ids::MobArmorEquipment) return isLocalArmorEquipment(existing, runtimeId);
        if (packet.packetId == ids::PlayerEquipment && offhand) return isLocalOffhandEquipment(existing, runtimeId);
        return false;
    });
    if (last == packets.rend() || last->payload != packet.payload) packets.push_back(std::move(packet));
}

struct ParsedLocalHudPackets {
    std::array<std::optional<std::string>, kHudSlotCount> slots{};
    std::array<std::optional<std::string>, 3>             rawContent{};
    std::array<bool, 3>                                   clearRawContent{};
    std::optional<format::SerializedPacket>               mainHandEquipment;
    std::optional<format::SerializedPacket>               offhandEquipment;
    std::optional<format::SerializedPacket>               armorEquipment;
};

ParsedLocalHudPackets parseLocalHudPackets(
    std::vector<format::SerializedPacket> const& packets,
    uint64_t                                     runtimeId,
    protocol::ArmorWireMode                      expectedMode
) {
    auto effectiveMode = expectedMode;
    if (effectiveMode == protocol::ArmorWireMode::Unknown) {
        for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
            if (!isLocalArmorEquipment(*it, runtimeId)) continue;
            auto const detected = protocol::detectMobArmorEquipmentMode(it->payload);
            if (detected != protocol::ArmorWireMode::Unknown) effectiveMode = detected;
            break;
        }
    }
    ParsedLocalHudPackets parsed;
    for (auto const& packet : packets) {
        if (packet.packetId == kInventorySlot) {
            std::string_view bytes = packet.payload;
            auto const       cid   = readLocalHudVarUInt32(bytes);
            auto const       slot  = readLocalHudVarUInt32(bytes);
            if (!cid || !slot) continue;
            if (auto const idx = localHudSlotIndex(*cid, *slot)) {
                parsed.slots[*idx] = packet.payload;
            }
        } else if (packet.packetId == kInventoryContent) {
            std::string_view bytes = packet.payload;
            auto const       cid   = readLocalHudVarUInt32(bytes);
            if (!cid) continue;
            auto const bucket = localHudContentBucket(*cid);
            if (!bucket) continue;
            if (parseInventoryContentIntoSlots(*cid, packet.payload, effectiveMode, parsed.slots)) {
                parsed.rawContent[*bucket].reset();
                parsed.clearRawContent[*bucket] = true;
            } else {
                parsed.rawContent[*bucket]      = packet.payload;
                parsed.clearRawContent[*bucket] = false;
            }
        } else if (isLocalArmorEquipment(packet, runtimeId)) {
            parsed.armorEquipment = packet;
        } else if (isLocalOffhandEquipment(packet, runtimeId)) {
            parsed.offhandEquipment = packet;
        } else if (packet.packetId == ids::PlayerEquipment) {
            std::string_view bytes = packet.payload;
            if (protocol::readVarUInt(bytes) == runtimeId && bytes.size() >= 4
                && static_cast<uint8_t>(bytes.back()) == kContainerInv) {
                parsed.mainHandEquipment = packet;
            }
        }
    }
    return parsed;
}

// The native codec owns the variable-size descriptor (including the version-specific air encoding).
// Local equipment always ends in matching inventory and hotbar slots followed by ContainerID::Inventory.
int mainHandSlot(format::SerializedPacket const& packet, uint64_t runtimeId) {
    if (packet.packetId != ids::PlayerEquipment) return -1;
    std::string_view bytes = packet.payload;
    if (protocol::readVarUInt(bytes) != runtimeId || bytes.size() < 4 || bytes.back() != 0) return -1;
    auto const tail = bytes.substr(bytes.size() - 3);
    int const  slot = static_cast<uint8_t>(tail[1]);
    return slot < 9 && tail[0] == tail[1] ? slot : -1;
}

void appendLocalSelection(
    std::vector<format::SerializedPacket>& packets,
    int                                    slot,
    format::SerializedPacket               hand,
    uint64_t                               runtimeId
) {
    // Only the last observation of each kind matters if the server echoed the selection this tick.
    std::string bar{static_cast<char>(slot), char(0), char(1)};
    auto const  lastBar =
        std::find_if(packets.rbegin(), packets.rend(), [](auto const& p) { return p.packetId == kPlayerHotbar; });
    auto const lastHand =
        std::find_if(packets.rbegin(), packets.rend(), [&](auto const& p) { return mainHandSlot(p, runtimeId) >= 0; });
    bool const writeHand = lastHand == packets.rend() || lastHand->payload != hand.payload;
    if (lastBar == packets.rend() || lastBar->payload != bar) packets.push_back({kPlayerHotbar, std::move(bar)});
    if (writeHand) packets.push_back(std::move(hand));
}

format::SerializedPacket encodeLocalSwing(uint64_t runtimeId, bool includeHand) {
    format::ByteBuffer payload;
    payload.writeByte(1); // Animate::Swing
    payload.writeUnsignedVarInt64(runtimeId);
    payload.writeFloat(0.0f);
    payload.writeBool(true); // Explicit ActorSwingSource::None
    payload.writeString("none");
    if (includeHand) payload.writeByte(0); // Main hand since 26.60
    return {ids::Animate, std::move(payload.mBuffer)};
}

constexpr bool isPersistentUpdatePacketId(uint16_t packetId) noexcept {
    switch (packetId) {
    case ids::PlayerEquipment:
    case ids::MobArmorEquipment:
    case ids::UpdateBlock:
    case ids::UpdateBlockSynced:
    case ids::UpdateSubChunkBlocks: return true;
    default: return false;
    }
}

bool embedServerPacksEnabled(game::ISystemCap& system) {
    auto                  pref = system.readPreference(game::PreferenceFile::Config);
    auto const*           text = std::get_if<0>(&pref);
    configuration::Config config{};
    if (!text || (*text && !configuration::parseConfigJson(**text, config))) return false;
    return config.record.embedServerPacks;
}

// Manual ResourcePacksInfo uses a serialization mode, four flags and a template PackIdVersion.
std::set<std::string> announcedInfo(std::string_view payload) {
    format::ByteBuffer buf(payload);
    auto               mode = buf.getByte();
    if (!mode || mode.value() >= 5 || (mode.value() && !buf.getBool())) return {};
    constexpr size_t headerBytes = 4 + 16 + 3 * sizeof(uint32_t) + 1;
    if (buf.mReadPointer + headerBytes > payload.size()) return {};
    buf.mReadPointer += headerBytes;
    auto count        = buf.getUnsignedVarInt();
    if (!count || count.value() > 4096) return {};
    std::set<std::string> keys;
    for (uint32_t i = 0; i < count.value(); ++i) {
        game::UuidBytes uuid{};
        // Bedrock encodes the two UUID halves as little-endian integers.
        for (auto offset : {0, 8}) {
            auto half = buf.getUnsignedInt64();
            if (!half) return {};
            for (int j = 0; j < 8; ++j) uuid[offset + 7 - j] = static_cast<uint8_t>(half.value() >> (8 * j));
        }
        auto version = buf.getString(256);
        if (!version || version.value().empty() || !buf.getUnsignedInt64() || !buf.getString(32768)
            || !buf.getString(32768) || !buf.getString(32768) || !buf.getBool() || !buf.getBool() || !buf.getBool()
            || !buf.getString(32768))
            return {};
        keys.insert(core::io::packs::packKey(protocol::formatUuidString(uuid), version.value()));
    }
    return keys;
}

std::optional<std::set<std::string>> readStack(std::string_view payload) {
    format::ByteBuffer buf(payload);
    constexpr size_t   uuidLength = 36;
    auto               count      = buf.getUnsignedVarInt();
    if (!count || count.value() > 4096) return {};
    std::set<std::string> keys;
    for (uint32_t i = 0; i < count.value(); ++i) {
        auto uuid    = buf.getString(uuidLength);
        auto version = buf.getString(256);
        if (!uuid || uuid.value().size() != uuidLength || !version || version.value().empty() || !buf.getString(32768))
            return {};
        keys.insert(core::io::packs::packKey(uuid.value(), version.value()));
    }
    return keys;
}

std::set<std::string> announcedStack(std::string_view payload) {
    // Wire stacks may prefix the manual count with a required flag.
    if (!payload.empty() && static_cast<uint8_t>(payload.front()) <= 1) {
        if (auto keys = readStack(payload.substr(1))) return std::move(*keys);
    }
    return readStack(payload).value_or(std::set<std::string>{});
}
using Spec    = protocol::LocalPlayerRemapSpec;
using Packets = SnapshotCaptureCallbacks::Packets;

void appendWorldState(Packets& packets, game::WorldSample const& sample) {
    if (std::ranges::none_of(packets, [](auto const& packet) { return packet.packetId == ids::SetTime; })) {
        packets.push_back({ids::SetTime, protocol::encodeSetTime(static_cast<int32_t>(sample.timeOfDay))});
    }
    protocol::GameRuleEntry const rules[]{
        {.name = "dodaylightcycle", .type = protocol::GameRuleType::Bool, .boolValue = sample.daylightCycle},
        {.name = "doweathercycle", .type = protocol::GameRuleType::Bool, .boolValue = sample.weatherCycle},
    };
    packets.push_back({ids::GameRulesChanged, protocol::encodeGameRulesChanged(rules)});
    auto weather = [&](float level, int32_t start, int32_t stop) {
        auto const data = level > 0 ? static_cast<int32_t>(std::min(level, 1.0f) * 65535.0f) : 0;
        packets.push_back({ids::LevelEvent, protocol::encodeLevelEvent(level > 0 ? start : stop, 0, 0, 0, data)});
    };
    weather(sample.rainLevel, 3001, 3003);
    weather(sample.lightningLevel, 3002, 3004);
}

struct CaptureError {
    std::optional<game::Error> first;
    void                       fail(std::string message, game::ErrorCode code = game::ErrorCode::Failed) {
        if (!first) first = game::makeError(code, {}, "WorldCapture", std::move(message));
    }
    bool transient() const {
        return first && (first->code == game::ErrorCode::Busy || first->code == game::ErrorCode::StaleSession);
    }
    std::string message() const { return first ? first->primitive + ": " + first->reason : std::string{}; }
    bool        matches(game::WorldGuard guard, int32_t dimension) {
        if (dimension != guard.dimensionId)
            fail("Dimension does not match capture guard", game::ErrorCode::StaleSession);
        return !first;
    }
    template <class T>
    T read(game::Result<T> result) {
        if (auto* e = game::errorOf(result)) {
            if (!first) first = *e;
            return {};
        }
        return std::get<0>(std::move(result));
    }
};

TerrainReconstructCallbacks
columnCallbacks(game::ITerrainAccessCap& terrain, game::WorldGuard guard, bool persistent, CaptureError& error) {
    TerrainReconstructCallbacks cb;
    cb.readColumnState = [&terrain, guard, &error](int32_t d, int32_t x, int32_t z) {
        if (!error.matches(guard, d)) return ColumnState{};
        return error.read(terrain.readColumnState(guard, {x, z}));
    };
    cb.serializeColumn =
        [&terrain, guard, persistent, &error](int32_t d, int32_t x, int32_t z) -> std::optional<SerializedColumn> {
        if (!error.matches(guard, d)) return {};
        auto column = error.read(terrain.serializeColumn(guard, {x, z}, persistent));
        if (error.first) return {};
        if (persistent && column.persistentChunk.empty()) {
            error.fail("Missing persistent column");
            return {};
        }
        return column;
    };
    return cb;
}

protocol::NativeLocalPlayerRemapFn nativeRemap(game::IClientPacketCap& packets) {
    return [&packets](auto id, auto payload, auto const& spec, auto mode) -> protocol::LocalPlayerRemapResult {
        game::LocalPlayerRemapSpec const gameSpec{
            spec.sourceUniqueId,
            spec.sourceRuntimeId,
            spec.sourceUuid,
            spec.targetUniqueId,
            spec.targetRuntimeId,
            spec.targetUuid,
        };
        auto result = packets.remapLocalPlayerPacket(id, payload, gameSpec, mode);
        auto toProtocolStatus = [](game::LocalPlayerRemapStatus s) {
            using S = game::LocalPlayerRemapStatus;
            switch (s) {
            case S::NotApplicable: return protocol::LocalPlayerRemapStatus::NotApplicable;
            case S::SourceUnresolved: return protocol::LocalPlayerRemapStatus::SourceUnresolved;
            case S::NotMatched: return protocol::LocalPlayerRemapStatus::NotMatched;
            case S::Remapped: return protocol::LocalPlayerRemapStatus::Remapped;
            case S::Unsupported: return protocol::LocalPlayerRemapStatus::Unsupported;
            case S::Failed: return protocol::LocalPlayerRemapStatus::Failed;
            }
            return protocol::LocalPlayerRemapStatus::Failed;
        };
        return {toProtocolStatus(result.status), std::move(result.payload)};
    };
}

bool remapActorPacket(game::IPlatformHost& host, format::SerializedPacket& packet, Spec const& spec, CaptureError& error) {
    auto result = protocol::remapLocalPlayerPacket(
        packet.packetId, packet.payload, spec, std::nullopt, nativeRemap(host.clientPackets())
    );
    if (result.failed() || result.sourceUnresolved() || result.unsupported()) {
        auto const* status = result.sourceUnresolved() ? "SourceUnresolved" : result.unsupported() ? "Unsupported" : "Failed";
        auto message = "Actor packet remap failed: packetId=" + std::to_string(packet.packetId) + " status=" + status;
        host.system().log(game::LogLevel::Warn, message);
        error.fail(std::move(message));
        return false;
    }
    if (result.remapped()) packet.payload = std::move(result.payload);
    return true;
}

game::world::ActorCaptureBatch readActors(
    game::IPlatformHost&               host,
    game::WorldGuard                   guard,
    Spec const&                        spec,
    std::vector<game::ActorKey> const* known,
    CaptureError&                      error,
    std::optional<int>                 previousSlot = std::nullopt
) {
    game::world::ActorCaptureOptions options{
        .excludeActor      = {spec.sourceUniqueId.value_or(0), spec.sourceRuntimeId.value_or(0)},
        .includeLocalActor = true,
        .localDetail       = known ? game::ActorDetail::Pose : game::ActorDetail::WithSpawn,
        .unknownDetail     = game::ActorDetail::WithSpawn,
        .previousLocalSlot = previousSlot,
    };
    if (known) options.knownActors = *known;
    auto batch = error.read(host.actors().captureActorStates(guard, options));
    // Use the tracker's independent unique/runtime ID sets before remapping or remembering any spawns.
    batch.actors = filterAndNormalizeActors(batch.actors, guard.dimensionId, spec);
    std::erase_if(batch.actors, [&](auto const& actor) { return actor.uniqueId == spec.targetUniqueId; });
    for (auto& actor : batch.actors) {
        if (actor.spawnPacket && !remapActorPacket(host, *actor.spawnPacket, spec, error)) return {};
    }
    // The snapshot's local player callback handles the local spawn separately.
    return batch;
}

bool hasActorSpawn(game::ActorState const& actor) {
    if (!actor.spawnPacket || actor.spawnPacket->payload.empty()) return false;
    auto const id = actor.spawnPacket->packetId;
    return id == ids::AddActor || id == ids::AddItemActor || id == ids::AddPlayer;
}

CameraPose cameraPose(LivePoseSample const& p) {
    return {
        {p.x, p.y, p.z},
        p.yaw,
        p.pitch,
        0,
        p.fovValid() ? p.fov : 70.f,
        p.isComplete()
    };
}
} // namespace

WorldCapture::WorldCapture(game::Context& context, CapabilityReader readCapabilities)
: WorldCapture(game::host(context), std::move(readCapabilities)) {}

WorldCapture::WorldCapture(game::IPlatformHost& host, CapabilityReader readCapabilities)
: mHost(host),
  mReadCapabilities(std::move(readCapabilities)) {}

game::CapabilityBits WorldCapture::refreshCapabilities() const {
    auto const bits = mReadCapabilities
        ? game::capabilityBitsOf(mReadCapabilities(mHost.context()))
        : mHost.clientSession().capabilityBits();
    mCaptureFlags.store({
        .mCachedPersistentBlocks = bits.has(game::CapBit::PersistentBlocks),
        .mCachedPersistentItems  = bits.has(game::CapBit::PersistentItems),
        .mCachedFrameCapture     = bits.has(game::CapBit::FrameCapture),
        .mCachedWorldSnapshot    = bits.has(game::CapBit::WorldSnapshot),
    }, std::memory_order_relaxed);
    return bits;
}

static RecordingCapabilities recordingCapabilitiesFromBits(game::CapabilityBits bits) noexcept {
    bool const snapshot = bits.has(game::CapBit::WorldSnapshot);
    return {
        .packetCapture                  = bits.has(game::CapBit::PacketCapture),
        .packetCodec                    = bits.has(game::CapBit::PacketCodec),
        .clientTick                     = bits.has(game::CapBit::ClientTick),
        .passivePacketCache             = true,
        .requireInWorldToStart          = true,
        .supportsPersistentCrossVersion = snapshot && bits.has(game::CapBit::PersistentChunks),
        .supportsResourcePackEmbed      = bits.has(game::CapBit::PackEmbedding),
        .supportsAsyncExport            = snapshot && bits.has(game::CapBit::AsyncExport)
    };
}

RecordingCapabilities WorldCapture::capabilities() const noexcept {
    return recordingCapabilitiesFromBits(refreshCapabilities());
}

RecordingCapabilities WorldCapture::capabilitiesFrom(game::CapabilitySnapshot const& caps) noexcept {
    return recordingCapabilitiesFromBits(game::capabilityBitsOf(caps));
}

RecordingViewRotation WorldCapture::readLocalViewRotation() const {
    auto pose = readLivePose();
    return {pose.pitch, pose.yaw, pose.rotationValid()};
}
RecordingDimensionInfo WorldCapture::currentDimension() const {
    auto guard = mHost.clientSession().sessionState().guard;
    if (!guard.sessionId || guard.dimensionId < 0) return {};
    auto  result = mHost.worldSession().readDimensionProfile(guard);
    auto* p      = std::get_if<0>(&result);
    if (!p || p->dimensionId != guard.dimensionId
        || !protocol::DimensionHeightBounds::validRange(p->bounds.minY, p->bounds.maxY))
        return {};
    return {guard.dimensionId, p->bounds.minY, p->bounds.maxY, p->name, true, p->bounds.degraded};
}
int64_t WorldCapture::currentLocalPlayerRuntimeId() const {
    std::lock_guard lock(mMutex);
    auto const      state     = mHost.clientSession().sessionState();
    auto const      sessionId = state.guard.sessionId;
    auto const      live      = localIdentity(state);
    bool const      verified  = live.uniqueId || live.runtimeId || live.uuid;
    if (verified && live.runtimeId) return static_cast<int64_t>(*live.runtimeId);
    if (mLocalSourceWorldSessionId && sessionId != mLocalSourceWorldSessionId) return 0;
    auto spec = mPassiveCache.buildLocalPlayerRemapSpec(activeTargetUuidLocked());
    if (!mHandshakeRejected) {
        if (verified && conflicts(spec, live)) return 0;
        if (spec.sourceRuntimeId) return static_cast<int64_t>(*spec.sourceRuntimeId);
    }
    spec.sourceUniqueId  = mLocalSourceUniqueId;
    spec.sourceUuid      = mLocalSourceUuid;
    spec.sourceRuntimeId = mLocalSourceRuntimeId;
    return verified && conflicts(spec, live) ? 0 : static_cast<int64_t>(spec.sourceRuntimeId.value_or(0));
}

LivePoseSample WorldCapture::readLivePose() const {
    auto result = mHost.camera().readPlayerPose(mHost.clientSession().sessionState().guard);
    if (auto* pose = std::get_if<0>(&result)) return *pose;
    return {};
}
void WorldCapture::refreshPassiveCacheNonEmptyLocked() {
    mPassiveCacheNonEmpty.store(!mPassiveCache.empty(), std::memory_order_release);
}

void WorldCapture::onWorldSessionChanged(game::WorldGuard guard) {
    refreshCapabilities();
    std::lock_guard lock(mMutex);
    mTickActorBatchCache.reset();
    syncWorldSessionLocked(guard);
}

void WorldCapture::discardTickActorBatch() noexcept {
    std::lock_guard lock(mMutex);
    mTickActorBatchCache.reset();
}

void WorldCapture::resetCaptureCachesLocked() {
    mTerrain.clear();
    mEntities.clear();
    mLocalSelection = {};
    mLocalHud.reset();
    mLastLocalPlayerSwingTime.reset();
    mTickActorBatchCache.reset();
    mKnownActorKeys.clear();
    mCamera.resetCache();
    mReconstructedTerrain.clear();
    mStagedDimensionId.reset();
    mStagedColumns.clear();
}

void WorldCapture::seedLocalHudLocked(
    game::WorldGuard                             guard,
    game::ActorKey                               actor,
    std::vector<format::SerializedPacket> const& packets,
    uint64_t                                     targetRuntimeId
) {
    static_assert(kHudInvSlots == LocalHudState::kInventorySlots);
    static_assert(kHudArmorSlots == LocalHudState::kArmorSlots);
    static_assert(kHudSlotCount == LocalHudState::kSlotCount);
    mLocalHud.reset();
    mLocalHud.guard      = guard;
    mLocalHud.actor      = actor;
    auto const armorMode = protocol::inferArmorWireModeForProtocol(mHost.system().protocolVersion());
    auto       parsed    = parseLocalHudPackets(packets, targetRuntimeId, armorMode);
    mLocalHud.slots      = std::move(parsed.slots);
    mLocalHud.rawContent = std::move(parsed.rawContent);
    if (parsed.mainHandEquipment) mLocalHud.mainHandEquipment = std::move(parsed.mainHandEquipment->payload);
    if (parsed.offhandEquipment) mLocalHud.offhandEquipment = std::move(parsed.offhandEquipment->payload);
    if (parsed.armorEquipment) mLocalHud.armorEquipment = std::move(parsed.armorEquipment->payload);
}

void WorldCapture::syncWorldSessionLocked(game::WorldGuard guard) {
    auto const sessionId = guard.sessionId;
    mSnapshots.onSessionChanged(sessionId);
    // A confirmed dimension switch may also advance the native session epoch.
    // The staged queues still belong to the same connection.
    if (sessionId && sessionId != mLocalSourceWorldSessionId && mStagedDimensionId
        && *mStagedDimensionId == guard.dimensionId) {
        mLocalSourceWorldSessionId = sessionId;
        mCamera.resetCache();
        mTickActorBatchCache.reset();
        mKnownActorKeys.clear();
        return;
    }
    if (!sessionId || mLocalSourceWorldSessionId != sessionId) mPassiveCache.onWorldSessionChanged(sessionId);
    if (mLocalSourceWorldSessionId && mLocalSourceWorldSessionId != sessionId) {
        resetCaptureCachesLocked();
        mAnnouncedPacks.clear();
        mConfig.reset();
        mObservedColumns.clear();
        mFailure.clear();
        resetLocalSourceLocked();
        mDeferredSensitivePackets.dropAllUnresolved();
        mStagedSensitivePackets.dropAllUnresolved();
        mCurrentDimensionId = 0;
        refreshPassiveCacheNonEmptyLocked();
    }
    mLocalSourceWorldSessionId = sessionId;
}

void WorldCapture::onPassiveObservedPacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
    onPassiveObservedPacket(packetId, std::move(payload), serializationMode, mHost.clientSession().sessionState());
}

void WorldCapture::onPassiveObservedPacket(
    uint16_t                  packetId,
    std::string               payload,
    std::optional<uint32_t>   serializationMode,
    game::SessionState const& state
) {
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(state.guard);
    observeConfiguration(packetId, payload);
    observeColumns(packetId, payload);
    if (packetId == core::protocol::PacketIds::ChangeDimension) {
        if (auto const dimId = extractPacketDimension(packetId, payload); dimId.has_value()) {
            mCurrentDimensionId = *dimId;
            mPassiveCache.setCurrentDimension(*dimId);
        }
        return;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    bool const isChunk =
        packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket;
    if (isChunk) return;
    if (!isPassiveCachePacket(packetId, semantics)) {
        return;
    }

    if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame)
        resetLocalSourceLocked();
    mPassiveCache.observePacket(packetId, std::move(payload), serializationMode);
    refreshPassiveCacheNonEmptyLocked();
}

TerrainFilterStats WorldCapture::terrainStats() const noexcept {
    std::lock_guard lock(mMutex);
    return mTerrainStats;
}

SensitivePacketStats WorldCapture::sensitivePacketStats() const noexcept {
    std::lock_guard lock(mMutex);
    auto            stats         = mDeferredSensitivePackets.stats();
    auto const      staged        = mStagedSensitivePackets.stats();
    stats.deferredCount          += staged.deferredCount;
    stats.flushedRemappedCount   += staged.flushedRemappedCount;
    stats.flushedRemoteCount     += staged.flushedRemoteCount;
    stats.droppedOverflowCount   += staged.droppedOverflowCount;
    stats.droppedUnresolvedCount += staged.droppedUnresolvedCount;
    stats.droppedFailedCount     += staged.droppedFailedCount;
    stats.droppedUnresolvedCount += mSnapshotDroppedUnresolved;
    stats.droppedFailedCount     += mSnapshotDroppedFailed;
    return stats;
}

bool WorldCapture::filterObservedPacket(
    uint16_t                packetId,
    std::string&            payload,
    std::optional<uint32_t> serializationMode
) {
    return filterObservedPacket(packetId, payload, serializationMode, mHost.clientSession().sessionState());
}

bool WorldCapture::filterObservedPacket(
    uint16_t                  packetId,
    std::string&              payload,
    std::optional<uint32_t>   serializationMode,
    game::SessionState const& state
) {
    std::unique_lock lock(mMutex);
    syncWorldSessionLocked(state.guard);
    observeConfiguration(packetId, payload);
    observeColumns(packetId, payload);
    if (packetId == core::protocol::PacketIds::CustomRuntimePacket
        && (packet::extractRuntimePacketId(payload) == kRegistrationPacketId
            || packet::isIgnoredCustomPacket(payload))) {
        return false;
    }

    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        if (!packet::isEntityMovementPacket(packetId)) {
            return false;
        }
        auto const runtimeId = packet::readMovementPacketRuntimeId(packetId, payload);
        if (!runtimeId) {
            return false;
        }
        auto const spec = buildLocalPlayerRemapSpecLocked(state);
        if (spec.sourceRuntimeId && *spec.sourceRuntimeId == *runtimeId) {
            return false;
        }
        mEntities.observePacket(packetId, payload, mCurrentDimensionId, spec, mStagedDimensionId);
        return true;
    }

    bool const isConfig = semantics.isConfiguration();
    bool const isChunk =
        packetId == core::protocol::PacketIds::FullChunkData || packetId == core::protocol::PacketIds::SubChunkPacket;
    bool const isSnapshotGame = packetId == core::protocol::PacketIds::SetTime
                             || packetId == core::protocol::PacketIds::PlayerList
                             || packetId == core::protocol::PacketIds::PlayerSkin;

    if (isChunk) {
        auto terrain = mTerrain.handleTerrainCapturePacket(packetId, payload);
        if (terrain.disposition == TerrainCaptureDisposition::Failed) {
            mFailure = mTerrain.lastFailure();
            return false;
        }
        if (terrain.disposition == TerrainCaptureDisposition::DeferredForReconstruction) {
            ++mTerrainStats.deferredTerrainReconstructions;
            return false;
        }
        auto filter = filterTerrainPacket(packetId, payload);
        if (filter.status == TerrainFilterStatus::DegradedBlobDependent) {
            ++mTerrainStats.degradedBlobTerrainPackets;
            return false;
        }
        if (filter.status == TerrainFilterStatus::DegradedInvalid) {
            if (filter.decoded) {
                ++mTerrainStats.degradedInvalidTerrainPackets;
                return false;
            }
            ++mTerrainStats.degradedUnparsedTerrainPackets;
        } else if (filter.status == TerrainFilterStatus::Filtered) {
            payload = std::move(filter.filteredPayload);
            ++mTerrainStats.filteredSubChunkPackets;
            mTerrainStats.droppedSubChunkEntries += filter.droppedSubChunks;
        }
    }
    if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame)
        resetLocalSourceLocked();
    if (isConfig || isSnapshotGame) {
        mPassiveCache.observePacket(packetId, payload, serializationMode);
        refreshPassiveCacheNonEmptyLocked();
    }

    if (isConfig) {
        if (semantics.startsConfigurationEpoch || packetId == core::protocol::PacketIds::StartGame) {
            (void)buildLocalPlayerRemapSpecLocked(state);
        }
        return false;
    }

    auto const             spec      = buildLocalPlayerRemapSpecLocked(state);
    std::optional<int32_t> stagedDim = mStagedDimensionId;
    if (stagedDim) {
        if (auto const packetDim = extractPacketDimension(packetId, payload); packetDim && *packetDim != *stagedDim) {
            stagedDim.reset();
        }
    }
    auto&      queue       = stagedDim ? mStagedSensitivePackets : mDeferredSensitivePackets;
    auto const beforeStats = queue.stats();
    switch (queue.processIncoming(packetId, payload, serializationMode, spec, stagedDim, nativeRemap(mHost.clientPackets()))) {
    case SensitivePacketDecision::PassThrough:
    case SensitivePacketDecision::Remapped: {
        mEntities.observePacket(packetId, payload, mCurrentDimensionId, spec, stagedDim);
        if (isPersistentUpdatePacketId(packetId) && state.guard.dimensionId == stagedDim.value_or(mCurrentDimensionId)) {
            bool const items = packetId == ids::PlayerEquipment || packetId == ids::MobArmorEquipment;
            auto const flags = mCaptureFlags.load(std::memory_order_relaxed);
            if (!(items ? flags.mCachedPersistentItems : flags.mCachedPersistentBlocks)) {
                auto const bit = items ? game::CapBit::PersistentItems : game::CapBit::PersistentBlocks;
                if (!refreshCapabilities().has(bit)) return true;
            }
            auto updates = mHost.persistentWorld().readPersistentUpdates(state.guard, packetId, payload);
            if (auto* err = game::errorOf(updates)) mFailure = err->primitive + ": " + err->reason;
            else {
                auto& u = std::get<0>(updates);
                mEntities.observePersistentUpdates(
                    mCurrentDimensionId,
                    std::move(u.blocks),
                    std::move(u.items),
                    spec,
                    stagedDim
                );
            }
        }
        return true;
    }
    case SensitivePacketDecision::Deferred:
        return false;
    case SensitivePacketDecision::Drop: {
        auto const afterStats = queue.stats();
        mHost.system().log(
            game::LogLevel::Warn,
            "Dropping packet during recording: packetId=" + std::to_string(packetId)
                + " droppedFailed=" + std::to_string(afterStats.droppedFailedCount - beforeStats.droppedFailedCount)
                + " droppedOverflow="
                + std::to_string(afterStats.droppedOverflowCount - beforeStats.droppedOverflowCount)
                + " hasUnique=" + (spec.sourceUniqueId.has_value() ? "true" : "false")
                + " hasRuntime=" + (spec.sourceRuntimeId.has_value() ? "true" : "false")
                + " hasUuid=" + (spec.sourceUuid.has_value() ? "true" : "false")
        );
        return false;
    }
    }
    return false;
}

void WorldCapture::clearPassiveCache() {
    refreshCapabilities();
    std::lock_guard lock(mMutex);
    mPassiveCache.clear();
    mConfig.reset();
    mObservedColumns.clear();
    mSnapshots.invalidateCache();
    resetCaptureCachesLocked();
    mAnnouncedPacks.clear();
    mFailure.clear();
    resetLocalSourceLocked();
    mLocalSourceWorldSessionId = 0;
    mCurrentDimensionId        = 0;
    mPassiveCacheNonEmpty.store(false, std::memory_order_release);
}

bool WorldCapture::hasPassiveCacheData() const noexcept {
    return mPassiveCacheNonEmpty.load(std::memory_order_acquire);
}


struct WorldCapture::ThumbnailCapture {
    std::mutex                mutex;
    game::FrameCaptureReceipt receipt;
};

bool WorldCapture::hasThumbnailProvider(bool refreshIfMissing) const noexcept {
    bool const cached = mCaptureFlags.load(std::memory_order_relaxed).mCachedFrameCapture;
    if (!refreshIfMissing || (cached && mRecordingActive.load(std::memory_order_acquire))) return cached;
    return refreshCapabilities().has(game::CapBit::FrameCapture);
}

bool WorldCapture::requestThumbnailCapture(uint64_t sessionId) {
    if (!sessionId || !hasThumbnailProvider()) return false;
    auto const flags = mCaptureFlags.load(std::memory_order_relaxed);
    auto const state = mHost.clientSession().sessionState();
    if ((!state.inWorld && !state.inServer) || (flags.mCachedWorldSnapshot && !state.worldReady)) return false;
    auto capture = std::make_shared<ThumbnailCapture>();
    {
        std::lock_guard lock(mMutex);
        mThumbnailSessionId = sessionId;
        mThumbnail          = capture;
    }
    // Each submission has its own lifetime, including repeated requests for the same session.
    auto ticket = mHost.render().requestFrameCapture(
        state.guard,
        {.purpose = game::CapturePurpose::Thumbnail, .targetWidth = 640, .targetHeight = 360,
         .frameIndex = sessionId, .alphaKey = std::nullopt},
        [weak = std::weak_ptr{capture}, sessionId](game::FrameCaptureReceipt receipt) {
            if (receipt.frameIndex != sessionId || receipt.error.code != game::ErrorCode::None) return;
            if (auto target = weak.lock()) {
                std::lock_guard lock(target->mutex);
                target->receipt = std::move(receipt);
            }
        }
    );
    if (!game::isOk(ticket)) {
        std::lock_guard lock(mMutex);
        if (mThumbnail == capture) {
            mThumbnail.reset();
            mThumbnailSessionId = 0;
        }
        return false;
    }
    return true;
}

void WorldCapture::cancelThumbnailCapture(uint64_t sessionId) {
    std::lock_guard lock(mMutex);
    if (sessionId && sessionId != mThumbnailSessionId) return;
    mThumbnailSessionId = 0;
    mThumbnail.reset();
}

bool WorldCapture::saveCapturedThumbnailPng(uint64_t sessionId, std::filesystem::path const& outPath) {
    std::shared_ptr<ThumbnailCapture> capture;
    {
        std::lock_guard lock(mMutex);
        if (!sessionId || sessionId != mThumbnailSessionId) return false;
        capture             = std::move(mThumbnail);
        mThumbnailSessionId = 0;
    }
    if (!capture || outPath.empty()) return false;
    game::FrameCaptureReceipt frame;
    {
        std::lock_guard lock(capture->mutex);
        frame = std::move(capture->receipt);
    }
    if (!frame.width || !frame.height || frame.width > std::numeric_limits<uint32_t>::max() / 4u
        || uint64_t{frame.width} * 4u * frame.height != frame.rgbaBytes.size())
        return false;
    std::error_code ec;
    if (auto const parent = outPath.parent_path(); !parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return false;
        }
    }

    std::filesystem::path tmpPath  = outPath;
    tmpPath                       += ".tmp";
    if (!media::encodeRgbaPngToFile(
            tmpPath,
            frame.width,
            frame.height,
            reinterpret_cast<uint8_t const*>(frame.rgbaBytes.data()),
            frame.width * 4u,
            false
        )) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    std::filesystem::rename(tmpPath, outPath, ec);
    if (ec) {
        std::filesystem::remove(tmpPath, ec);
        return false;
    }
    return true;
}

void WorldCapture::resetLocalSourceLocked() {
    mLocalSourceUniqueId.reset();
    mLocalSourceRuntimeId.reset();
    mLocalSourceUuid.reset();
    mLocalSourceName.clear();
    mHandshakeRejected = false;
}

protocol::LocalPlayerRemapSpec WorldCapture::buildLocalPlayerRemapSpecLocked(game::SessionState const& state) {
    auto const live     = localIdentity(state);
    bool const verified = live.uniqueId || live.runtimeId || live.uuid;
    auto       spec     = mPassiveCache.buildLocalPlayerRemapSpec(activeTargetUuidLocked());
    if (!mHandshakeRejected && verified && conflicts(spec, live)) {
        // Keep unrelated configuration and terrain, but quarantine this handshake until the next epoch.
        resetLocalSourceLocked();
        mHandshakeRejected = true;
    }
    if (mHandshakeRejected) {
        spec.sourceUniqueId.reset();
        spec.sourceRuntimeId.reset();
        spec.sourceUuid.reset();
    }
    auto const& player = mPassiveCache.localPlayerIdentity();
    std::string name   = !mHandshakeRejected && player ? player->name : std::string{};
    if (verified) {
        if (live.uniqueId) spec.sourceUniqueId = live.uniqueId;
        if (live.runtimeId) spec.sourceRuntimeId = live.runtimeId;
        if (live.uuid) spec.sourceUuid = live.uuid;
    }
    bool const sameSource =
        (!spec.sourceUniqueId || !mLocalSourceUniqueId || spec.sourceUniqueId == mLocalSourceUniqueId)
        && (!spec.sourceRuntimeId || !mLocalSourceRuntimeId || spec.sourceRuntimeId == mLocalSourceRuntimeId)
        && (!spec.sourceUuid || !mLocalSourceUuid || spec.sourceUuid == mLocalSourceUuid);
    if (sameSource) {
        if (!spec.sourceUniqueId) spec.sourceUniqueId = mLocalSourceUniqueId;
        if (!spec.sourceRuntimeId) spec.sourceRuntimeId = mLocalSourceRuntimeId;
        if (!spec.sourceUuid) spec.sourceUuid = mLocalSourceUuid;
        if (name.empty()) name = mLocalSourceName;
    }
    mLocalSourceUniqueId  = spec.sourceUniqueId;
    mLocalSourceRuntimeId = spec.sourceRuntimeId;
    mLocalSourceUuid      = spec.sourceUuid;
    mLocalSourceName      = std::move(name);
    return spec;
}

void WorldCapture::onRecordingStarted(game::SessionState const& state, RecordingSessionIdentity const& session) {
    auto const                           bits = refreshCapabilities();
    std::vector<game::ResourcePackEntry> active;
    bool                                 hasAnnouncements;
    {
        std::lock_guard lock(mMutex);
        syncWorldSessionLocked(state.guard);
        hasAnnouncements = !mAnnouncedPacks.empty();
    }
    if (hasAnnouncements && bits.has(game::CapBit::PackEmbedding) && embedServerPacksEnabled(mHost.system())) {
        auto packs = mHost.system().activeResourcePacks();
        if (auto* entries = std::get_if<0>(&packs)) active = std::move(*entries);
        else log::warn(mHost.context(), game::errorOf(packs)->reason);
    }
    std::lock_guard lock(mMutex);
    std::erase_if(active, [this](auto const& pack) {
        return pack.path.empty() || !mAnnouncedPacks.contains(core::io::packs::packKey(pack.uuid, pack.version));
    });
    mPacks = std::move(active);
    mPassiveCache.clearSyntheticConfigurationPackets();
    resetCaptureCachesLocked();
    mRecordingFinished     = false;
    mActiveSessionIdentity = session;
    mRecordingActive.store(true, std::memory_order_release);
    if (activeTargetUuidLocked() == std::array<uint8_t, 16>{}) {
        mActiveSessionIdentity.localPlayerTargetUuid = core::protocol::kSyntheticRecordedPlayerUuid;
    }
    mTerrainStats = {};
    mDeferredSensitivePackets.clearAndResetStats();
    mStagedSensitivePackets.clearAndResetStats();
    mSnapshotDroppedUnresolved = 0;
    mSnapshotDroppedFailed     = 0;
    if (state.guard.dimensionId >= 0) {
        mCurrentDimensionId = state.guard.dimensionId;
    }
    mPassiveCache.setCurrentDimension(mCurrentDimensionId);
    mPersistent = bits.has(game::CapBit::PersistentChunks);
    mSnapshots.invalidateCache();
    mFailure.clear();
}
void WorldCapture::onRecordingStopped() { finishRecording(false); }

void WorldCapture::onRecordingAborted() { finishRecording(true); }

void WorldCapture::onRecordingFailed(std::string_view /*reason*/) {
    // Recorder already logged the reason and will follow up with onRecordingAborted().
    uint64_t sessionId;
    {
        std::lock_guard lock(mMutex);
        if (mRecordingFinished) return;
        sessionId = mActiveSessionIdentity.sessionId ? mActiveSessionIdentity.sessionId : mThumbnailSessionId;
    }
    if (sessionId) cancelThumbnailCapture(sessionId);
    discardRotationSnapshot();
    finishRecording(true);
}

void WorldCapture::finishRecording(bool aborted) {
    std::size_t dropped = 0;
    {
        std::lock_guard lock(mMutex);
        if (mRecordingFinished) return;
        mRecordingFinished = true;
        mRecordingActive.store(false, std::memory_order_release);
        resetCaptureCachesLocked();
        dropped = mDeferredSensitivePackets.dropAllUnresolved() + mStagedSensitivePackets.dropAllUnresolved();
        mActiveSessionIdentity = {0, core::protocol::kSyntheticRecordedPlayerUuid};
    }
    if (dropped > 0) {
        mHost.system().log(
            game::LogLevel::Warn,
            "Dropped " + std::to_string(dropped) + " unresolved sensitive packet(s) when recording stopped"
        );
    }
    mSnapshots.invalidateCache();
    if (aborted) mPacks.clear();
}
void                   WorldCapture::onPendingRecordingDiscarded() { mPacks.clear(); }
std::optional<int32_t> WorldCapture::extractPacketDimension(uint16_t packetId, std::string_view payload) const {
    if (packetId == core::protocol::PacketIds::ChangeDimension || packetId == core::protocol::PacketIds::FullChunkData
        || packetId == core::protocol::PacketIds::SubChunkPacket) {
        return protocol::extractPacketDimension(packetId, payload);
    }
    return std::nullopt;
}

void WorldCapture::beginDimensionTransitionStaging(int32_t targetDimensionId) {
    std::unique_lock lock(mMutex);
    auto const       previous = mStagedDimensionId;
    if (previous == targetDimensionId) return;
    bool const superseded = previous && *previous != targetDimensionId;
    if (superseded) {
        mStagedSensitivePackets.dropAllUnresolved();
        mReconstructedTerrain.erase(*previous);
        mStagedColumns.clear();
    }
    mStagedDimensionId = targetDimensionId;
    if (superseded) mEntities.discardStaged(previous);
    mTerrain.stageDimensionTransition(targetDimensionId);
}

void WorldCapture::abortDimensionTransitionStaging() {
    std::unique_lock lock(mMutex);
    mStagedSensitivePackets.dropAllUnresolved();
    if (mStagedDimensionId) mReconstructedTerrain.erase(*mStagedDimensionId);
    mStagedDimensionId.reset();
    mStagedColumns.clear();
    mTerrain.abortDimensionStaging();
    mEntities.discardStaged();
}

void WorldCapture::partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) {
    {
        std::lock_guard lock(mMutex);
        mCurrentDimensionId = oldDimensionId;
    }
    beginDimensionTransitionStaging(newDimensionId);
    std::unique_lock lock(mMutex);
    std::erase_if(mReconstructedTerrain, [&](auto const& entry) {
        return entry.first != newDimensionId && (!keepOldPackets || entry.first != oldDimensionId);
    });
    if (keepOldPackets) return;
    mDeferredSensitivePackets.dropAllUnresolved();
    (void)mEntities.drainPersistentUpdates();
}

void WorldCapture::commitDimensionTransition(int32_t newDimensionId) {
    std::unique_lock lock(mMutex);
    // Unresolved origin packets must never be remapped against the destination snapshot.
    mDeferredSensitivePackets.dropAllUnresolved();
    std::swap(mDeferredSensitivePackets, mStagedSensitivePackets);
    mDeferredSensitivePackets.promoteStagedDimension(newDimensionId);
    std::erase_if(mReconstructedTerrain, [=](auto const& entry) { return entry.first != newDimensionId; });
    mCurrentDimensionId = newDimensionId;
    mPassiveCache.setCurrentDimension(newDimensionId);
    if (mStagedDimensionId && *mStagedDimensionId == newDimensionId) {
        mObservedColumns[newDimensionId].merge(mStagedColumns);
    }
    mStagedColumns.clear();
    mStagedDimensionId.reset();
    mTerrain.commitDimensionTransition(newDimensionId);
    mEntities.promoteStaged(newDimensionId);
}

void WorldCapture::onDimensionChanged(int32_t, int32_t newDimensionId) {
    std::lock_guard lock(mMutex);
    mSnapshots.onDimensionChanged(newDimensionId);
    mCamera.resetCache();
    mLocalSelection = {};
    mLocalHud.reset();
    mLastLocalPlayerSwingTime.reset();
    mTickActorBatchCache.reset();
    mKnownActorKeys.clear();
}
void WorldCapture::flushDeferredTerrainBeforeTick(
    std::vector<core::format::SerializedPacket>& packets,
    std::vector<std::string>&                    persistentChunks
) {
    flushDeferredTerrainBeforeTick(packets, persistentChunks, mHost.clientSession().sessionState());
}

protocol::LocalPlayerRemapSpec WorldCapture::flushDeferredTerrainBeforeTick(
    std::vector<format::SerializedPacket>& packets,
    std::vector<std::string>&              persistentChunks,
    game::SessionState const&              state
) {
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(state.guard);
    if (auto it = mReconstructedTerrain.find(mCurrentDimensionId); it != mReconstructedTerrain.end()) {
        appendMoved(packets, it->second.packets);
        appendMoved(persistentChunks, it->second.persistentChunks);
        mReconstructedTerrain.erase(it);
    }
    std::erase_if(mReconstructedTerrain, [this](auto const& entry) { return entry.first != mStagedDimensionId; });
    auto const spec = buildLocalPlayerRemapSpecLocked(state);
    mDeferredSensitivePackets.drainResolved(spec, packets, nativeRemap(mHost.clientPackets()));
    return spec;
}

void WorldCapture::observeConfiguration(uint16_t id, std::string_view bytes) {
    if (packet::describePacketLifecycle(id).startsConfigurationEpoch) {
        mConfig.reset();
        mAnnouncedPacks.clear();
    }
    if (id == ids::ResourcePacksInfo) mAnnouncedPacks = announcedInfo(bytes);
    if (id == ids::ResourcePackStack) mAnnouncedPacks = announcedStack(bytes);
    std::string reason;
    if ((id == ids::StartGame && !mConfig.setStartGamePacket(bytes, &reason))
        || (id == ids::DimensionDataPacket && !mConfig.setDimensionDataPacket(bytes, &reason))
        || (id == ids::ItemRegistryPacket && !mConfig.setItemRegistryPacket(bytes, &reason))) {
        mFailure = reason.empty() ? "Invalid world configuration" : std::move(reason);
    }
}

void WorldCapture::observeColumns(uint16_t id, std::string_view payload) {
    mSnapshots.markColumnsDirtyFromPacket(id, payload, mStagedDimensionId.value_or(mCurrentDimensionId));
    if (id != ids::FullChunkData && id != ids::SubChunkPacket) return;
    if (auto decoded = decodeTerrainPacket(id, payload)) {
        for (auto [d, x, z] : decoded->columns) {
            auto& keys = mStagedDimensionId == d ? mStagedColumns : mObservedColumns[d];
            if (keys.size() < kMaxStagedPassiveChunks) keys.emplace(x, z);
        }
    }
}

void WorldCapture::drainTerrain(bool finish) {
    if (!mTerrain.pendingCount()) return;
    auto guard = mHost.clientSession().sessionState().guard;
    if (!guard.sessionId || guard.dimensionId != mCurrentDimensionId) return;
    CaptureError error;
    if (!mPersistent) mPersistent = refreshCapabilities().has(game::CapBit::PersistentChunks);
    auto ready = mTerrain.drainReconstructed(
        guard.dimensionId,
        columnCallbacks(mHost.terrain(), guard, mPersistent, error),
        finish
    );
    if (error.first && !error.transient()) mFailure = error.message();
    else if (ready.disposition == TerrainCaptureDisposition::Failed) mFailure = mTerrain.lastFailure();
    if (ready.packets.empty()) return;
    std::lock_guard lock(mMutex);
    mTerrainStats.reconstructedTerrainPackets += ready.packets.size();
    auto& batch                                = mReconstructedTerrain[guard.dimensionId];
    appendMoved(batch.packets, ready.packets);
    appendMoved(batch.persistentChunks, ready.persistentChunks);
}

std::optional<RecordingCameraSample>
WorldCapture::sampleCamera(game::WorldGuard guard, LivePoseSample const* pin, bool snapshot) {
    auto pose = mHost.camera().readPlayerPose(guard);
    if (!game::isOk(pose)) return {};
    auto camera = mHost.camera().readRenderedCamera(guard);
    if (!game::isOk(camera)) return {};
    auto const& rendered = std::get<0>(camera);
    auto        fov      = mHost.camera().readRenderedFov(guard, rendered.frameIndex);
    if (!game::isOk(fov) || !rendered.pose.valid) return {};
    auto                   live   = cameraPose(std::get<0>(pose));
    auto                   pinned = pin ? cameraPose(*pin) : CameraPose{};
    RecordingCameraSampler isolated;
    return (snapshot ? isolated : mCamera)
        .sample(
            rendered.pose.position,
            std::get<0>(fov),
            live,
            pin ? &pinned : nullptr,
            rendered.sleepingView ? &*rendered.sleepingView : nullptr,
            rendered.foreignCamera
        );
}

WorldSnapshotStepRequest
WorldCapture::makeSnapshotRequest(game::SessionState const& state, bool finishNow, bool pending) {
    auto const               guard = state.guard;
    WorldSnapshotStepRequest request;
    request.dimensionId              = guard.dimensionId;
    request.finishNow                = finishNow;
    request.pendingDimensionSnapshot = pending;
    request.camera                   = sampleCamera(guard, nullptr, true);
    std::lock_guard lock(mMutex);
    syncWorldSessionLocked(guard);
    request.session   = mActiveSessionIdentity;
    request.remapSpec = buildLocalPlayerRemapSpecLocked(state);
    return request;
}

WorldSnapshotStepResult WorldCapture::stepInitialSnapshot(bool finishNow, bool pending) {
    return stepSnapshot(false, finishNow, pending);
}

bool WorldCapture::beginRotationSnapshot(std::string* reason) {
    auto const state = mHost.clientSession().sessionState();
    if (!state.guard.sessionId) return false;
    if (mSnapshots.beginRotation(makeSnapshotRequest(state, false, false))) return true;
    if (reason) *reason = "Unable to begin snapshot rotation";
    return false;
}

void WorldCapture::discardRotationSnapshot() { mSnapshots.discardRotation(); }

WorldSnapshotStepResult WorldCapture::stepRotationSnapshot(bool finalPass) {
    return stepSnapshot(true, finalPass, false);
}

WorldSnapshotStepResult WorldCapture::stepSnapshot(bool rotation, bool finishNow, bool pending) {
    using Status                    = RecordingSnapshotStatus;
    auto                    session = mHost.clientSession().sessionState();
    auto                    guard   = session.guard;
    WorldSnapshotStepResult result;
    if (!session.inWorld || !guard.sessionId || session.loadingScreenVisible || session.waitingForDimensionAck
        || !session.playerAvailable || !session.clientAvailable || !session.readyToRender || guard.dimensionId < 0) {
        mSnapshots.resetActiveJob();
        result.error = "Waiting for the player, dimension and renderer";
        return result;
    }
    PassiveWorldSnapshot seed;
    auto                 request = makeSnapshotRequest(session, finishNow, pending);
    if (!rotation) {
        request.timeBudget         = std::chrono::milliseconds(16);
        request.maxColumnsPerSlice = 32;
    }
    std::string          localSourceName;
    {
        std::lock_guard lock(mMutex);
        auto const&     spec = request.remapSpec;
        if (spec.sourceUniqueId == mLocalSourceUniqueId && spec.sourceRuntimeId == mLocalSourceRuntimeId
            && spec.sourceUuid == mLocalSourceUuid) {
            localSourceName = mLocalSourceName;
        }
        if (!protocol::isExplicitPlayerGameType(session.gameType)) {
            protocol::StartGameEnvironmentValues env{};
            if (protocol::parseStartGameEnvironment(mConfig.startGamePacket(), env)
                && protocol::isExplicitPlayerGameType(env.worldDefaultGameType)) {
                session.gameType = env.worldDefaultGameType;
            } else {
                auto const& start = mPassiveCache.startGameIdentity();
                session.gameType = start ? protocol::resolvePlayerGameType(start->gameType) : 0;
            }
        }
    }
    CaptureError             error;
    SnapshotCaptureCallbacks cb;
    if (!mPersistent) mPersistent = refreshCapabilities().has(game::CapBit::PersistentChunks);
    static_cast<TerrainReconstructCallbacks&>(cb) = columnCallbacks(mHost.terrain(), guard, mPersistent, error);
    cb.isWorldReady  = [this, guard, &error] { return error.read(mHost.worldSession().isWorldReady(guard)); };
    cb.readLocalPose = [this, guard, &error]() -> std::optional<LivePoseSample> {
        return error.read(mHost.camera().readPlayerPose(guard));
    };
    cb.readDimensionProfile = [this, guard, &error](int32_t d) {
        if (!error.matches(guard, d)) return protocol::DimensionProfile{};
        return error.read(mHost.worldSession().readDimensionProfile(guard));
    };
    cb.readConfigurationPackets = [this, &seed, &request] {
        std::lock_guard lock(mMutex);
        seed = mPassiveCache.collectSnapshot(
            request.remapSpec, request.dimensionId, activeTargetUuidLocked(), nativeRemap(mHost.clientPackets()), false
        );
        return std::move(seed.configurationPackets);
    };
    cb.synthesizeItemRegistry = [this, guard, &error]() -> std::optional<std::string> {
        auto bytes = error.read(mHost.actors().serializeItemRegistry(guard));
        if (bytes.empty()) error.fail("Missing item registry");
        return bytes;
    };
    cb.readDimensionDefinitions = [this, guard, &error] {
        return error.read(mHost.worldSession().readDimensionDefinitions(guard));
    };
    auto const& extra         = mObservedColumns[guard.dimensionId];
    cb.enumerateLoadedColumns = [this, guard, &error, &extra](int32_t d, int32_t x, int32_t z) {
        if (!error.matches(guard, d)) return SnapshotCaptureCallbacks::Columns{};
        auto keys = error.read(mHost.terrain().enumerateLoadedColumns(guard, {x, z}, 12));
        keys.insert(keys.end(), extra.begin(), extra.end());
        return keys;
    };
    Packets                        inventory;
    game::world::ActorCaptureBatch batch;
    cb.captureActorSpawns = [this, guard, &error, &batch](int32_t d, Spec const& spec) {
        Packets packets;
        if (!error.matches(guard, d)) return packets;
        batch = readActors(mHost, guard, spec, nullptr, error);
        for (auto const& actor : batch.actors)
            if (hasActorSpawn(actor)) packets.push_back(*actor.spawnPacket);
        return packets;
    };
    cb.captureLocalPlayer = [this, guard, &error, &batch, &inventory, localSourceName, gameType = session.gameType](
                                Spec const& spec
                            ) -> std::optional<std::string> {
        if (error.first) return {};
        auto& actor = batch.localActor;
        if (!actor || !spec.sourceRuntimeId || !spec.sourceUniqueId) {
            error.fail("Waiting for local identity", game::ErrorCode::Busy);
            return {};
        }
        if (actor->runtimeId != spec.sourceRuntimeId || actor->uniqueId != spec.sourceUniqueId
            || actor->dimensionId != guard.dimensionId
            || filterAndNormalizeActors({*actor}, guard.dimensionId, spec).empty()) {
            error.fail("Invalid local actor identity or pose");
            return {};
        }
        std::string payload;
        if (actor->spawnPacket && actor->spawnPacket->packetId == ids::AddPlayer) {
            if (!remapActorPacket(mHost, *actor->spawnPacket, spec, error)) return {};
            payload = std::move(actor->spawnPacket->payload);
        } else {
            protocol::MinimalAddPlayerSpec local;
            local.uuid      = spec.targetUuid;
            local.uniqueId  = spec.targetUniqueId;
            local.runtimeId = spec.targetRuntimeId;
            if (!actor->displayName.empty() && !protocol::isLegacyPlaybackPlaceholderName(actor->displayName)) {
                local.name = actor->displayName;
            } else if (!localSourceName.empty() && !protocol::isLegacyPlaybackPlaceholderName(localSourceName)) {
                local.name = localSourceName;
            }
            local.x        = actor->position.x;
            local.y        = actor->position.y - core::camera::kPlayerEyeHeight;
            local.z        = actor->position.z;
            local.pitch    = actor->pitch;
            local.yaw      = actor->yaw;
            local.headYaw  = actor->headYaw;
            local.gameType = gameType;
            payload        = protocol::encodeMinimalAddPlayer(local);
        }
        auto header = protocol::parseAddPlayerHeader(payload);
        if (!header || header->runtimeId != spec.targetRuntimeId || header->uuid != spec.targetUuid) {
            error.fail("Invalid recorded player spawn");
            return {};
        }
        inventory = error.read(mHost.actors().readInventoryAndHud(guard, {actor->uniqueId, actor->runtimeId}));
        for (auto& packet : inventory)
            if (!remapActorPacket(mHost, packet, spec, error)) return {};
        return payload;
    };
    result = rotation ? mSnapshots.stepRotation(request, finishNow, cb) : mSnapshots.stepInitial(request, cb);
    int  snapshotSlot = -1;
    auto snapshotHand = inventory.end();
    if (result.status == Status::Ready && !error.first && !inventory.empty()) {
        auto bar = std::ranges::find(inventory, kPlayerHotbar, &format::SerializedPacket::packetId);
        if (bar != inventory.end() && bar->payload.size() == 3 && bar->payload[1] == 0 && bar->payload[2] == 1)
            snapshotSlot = static_cast<uint8_t>(bar->payload[0]);
        snapshotHand = std::ranges::find_if(inventory, [&](auto const& packet) {
            return mainHandSlot(packet, request.remapSpec.targetRuntimeId) == snapshotSlot;
        });
        if (snapshotSlot < 0 || snapshotSlot >= 9 || snapshotHand == inventory.end())
            error.fail("Invalid local snapshot selection or main hand");
    }
    auto& passive = seed.snapshotGamePackets;
    if (result.status == Status::Ready && !error.first) {
        auto const sample = error.read(mHost.terrain().sampleWorld(guard));
        if (!error.first) appendWorldState(passive, sample);
    }
    if (mHost.clientSession().sessionState().guard != guard)
        error.fail("World changed during snapshot", game::ErrorCode::StaleSession);
    if (error.first) {
        mSnapshots.discardRotation();
        result        = {};
        result.status = error.transient() ? Status::NotReady : Status::Failed;
        result.error  = error.message();
        if (rotation && error.transient()) mSnapshots.beginRotation(request);
    } else if (result.status == Status::Ready) {
        std::lock_guard lock(mMutex);
        mSnapshotDroppedUnresolved += seed.droppedUnresolvedSnapshotPackets;
        mSnapshotDroppedFailed     += seed.droppedFailedSnapshotPackets;
        if (!rotation) {
            mKnownActorKeys.clear();
            for (auto const& actor : batch.actors)
                if (actor.alive && hasActorSpawn(actor)) mKnownActorKeys.push_back({actor.uniqueId, actor.runtimeId});
            for (auto const& packet : result.entityPackets)
                mEntities.observePacket(packet.packetId, packet.payload, guard.dimensionId, request.remapSpec);
        }
        // A rotation can close the previous chunk with this same batch, or finish without a delta
        // during catch-up. Preserve the old chunk's transition before advancing the new baseline.
        game::ActorKey const key{batch.localActor->uniqueId, batch.localActor->runtimeId};
        if (rotation && snapshotHand != inventory.end() && snapshotSlot != mLocalSelection.previous(guard, key))
            batch.localMainHand = *snapshotHand;
        mLocalSelection = {guard, key, snapshotSlot};
        if (!inventory.empty()) seedLocalHudLocked(guard, key, inventory, request.remapSpec.targetRuntimeId);
        else mLocalHud.reset();
        batch.localActor->spawnPacket.reset();
        mTickActorBatchCache.emplace(TickActorBatch{guard, std::move(batch)});
        appendMoved(passive, result.entityPackets);
        result.entityPackets = std::move(passive);
        appendMoved(result.entityPackets, inventory);
        result.entityPackets.push_back({
            ids::UpdatePlayerGameType,
            protocol::encodeUpdatePlayerGameType(session.gameType, protocol::kRecordedPlayerUniqueId)
        });
        for (auto const& packet : result.configurationPackets) {
            if (packet.packetId == ids::ItemRegistryPacket && mConfig.itemRegistryPacket().empty()) {
                observeConfiguration(packet.packetId, packet.payload);
                mPassiveCache.observeSyntheticConfigurationPacket(packet.packetId, packet.payload);
            }
        }
        mCurrentDimensionId = guard.dimensionId;
        mPassiveCache.setCurrentDimension(guard.dimensionId);
    }
    return result;
}

void WorldCapture::onChunkSnapshotCommitted(WorldSnapshotStepResult const& result) {
    mSnapshots.notifyCommitted(result);
    mCamera.resetCache();
}

void WorldCapture::collectPendingPacketsDelta(RecordingTickDelta& out) {
    collectPendingPacketsDelta(out, mHost.clientSession().sessionState());
}

protocol::LocalPlayerRemapSpec
WorldCapture::collectPendingPacketsDelta(RecordingTickDelta& out, game::SessionState const& state) {
    auto spec                    = flushDeferredTerrainBeforeTick(out.packets, out.persistentChunks, state);
    auto updates                 = mEntities.drainPersistentUpdates();
    out.persistentBlockUpdates   = std::move(updates.persistentBlockUpdates);
    out.persistentBlockDimension = updates.persistentBlockDimension;
    out.persistentItemUpdates    = std::move(updates.persistentItemUpdates);
    out.failure                  = std::exchange(mFailure, {});
    return spec;
}

void WorldCapture::collectTickStateDelta(RecordingTickDelta& out, LivePoseSample const* pin) {
    auto const state = mHost.clientSession().sessionState();
    auto const spec  = collectPendingPacketsDelta(out, state);
    auto const guard = state.guard;
    std::unique_lock lock(mMutex);
    auto             cached = std::exchange(mTickActorBatchCache, std::nullopt);
    game::ActorKey const localKey{spec.sourceUniqueId.value_or(0), spec.sourceRuntimeId.value_or(0)};
    int const            previousSlot = mLocalSelection.previous(guard, localKey);
    lock.unlock();
    if (!out.failure.empty() || !guard.sessionId || guard.dimensionId != mCurrentDimensionId) return;
    CaptureError error;
    bool const   fromSnapshot = cached && cached->guard == guard;
    auto         batch =
        fromSnapshot ? std::move(cached->batch) : readActors(mHost, guard, spec, &mKnownActorKeys, error, previousSlot);
    if (error.first) {
        if (!error.transient()) out.failure = error.message();
        return;
    }
    auto& local = batch.localActor;
    if (!local || local->dimensionId != guard.dimensionId || local->runtimeId != spec.sourceRuntimeId
        || local->uniqueId != spec.sourceUniqueId)
        return;
    struct PendingSelection {
        int                      slot{};
        format::SerializedPacket hand;
    };
    std::optional<PendingSelection> pendingSelection;
    std::optional<std::string>      emittedSelectionHand;
    if (batch.localMainHand) {
        auto&     hand = *batch.localMainHand;
        int const slot = mainHandSlot(hand, fromSnapshot ? spec.targetRuntimeId : local->runtimeId);
        if (slot < 0) {
            out.failure = "Invalid local main hand packet";
            return;
        }
        if (fromSnapshot || slot != previousSlot) {
            if (!fromSnapshot
                && (!remapActorPacket(mHost, hand, spec, error) || mainHandSlot(hand, spec.targetRuntimeId) != slot)) {
                out.failure = error.first ? error.message() : "Local main hand remap mismatch";
                return;
            }
            emittedSelectionHand = hand.payload;
            pendingSelection.emplace(PendingSelection{slot, std::move(hand)});
            std::lock_guard selectionLock(mMutex);
            mLocalSelection = {guard, localKey, slot};
        }
    }
    if (!fromSnapshot) {
        CaptureError hudError;
        auto         hudPackets = hudError.read(mHost.actors().readLocalInventoryAndHud(guard, localKey));
        if (!hudError.first && !hudPackets.empty()) {
            auto const    armorMode = protocol::inferArmorWireModeForProtocol(mHost.system().protocolVersion());
            auto          parsed    = parseLocalHudPackets(hudPackets, local->runtimeId, armorMode);
            LocalHudState prev;
            bool          sameDimension = true;
            {
                std::lock_guard hudLock(mMutex);
                sameDimension = mCurrentDimensionId == guard.dimensionId;
                if (sameDimension) {
                    if (mLocalHud.matches(guard, localKey)) {
                        prev = mLocalHud;
                    } else {
                        prev.guard = guard;
                        prev.actor = localKey;
                    }
                }
            }
            if (sameDimension) {
                LocalHudState next = prev;
                for (size_t i = 0; i < kHudSlotCount; ++i) {
                    if (!parsed.slots[i]) continue;
                    if (!prev.slots[i] || *prev.slots[i] != *parsed.slots[i]) {
                        out.packets.push_back({kInventorySlot, *parsed.slots[i]});
                        next.slots[i] = std::move(parsed.slots[i]);
                    }
                }
                for (size_t i = 0; i < parsed.rawContent.size(); ++i) {
                    if (parsed.clearRawContent[i]) {
                        next.rawContent[i].reset();
                        continue;
                    }
                    if (!parsed.rawContent[i]) continue;
                    if (!prev.rawContent[i] || *prev.rawContent[i] != *parsed.rawContent[i]) {
                        out.packets.push_back({kInventoryContent, *parsed.rawContent[i]});
                        next.rawContent[i] = std::move(parsed.rawContent[i]);
                    }
                }
                // Emit selection/hand after inventory deltas so replayers resolve the new slot against updated items.
                if (pendingSelection) {
                    appendLocalSelection(
                        out.packets, pendingSelection->slot, std::move(pendingSelection->hand), spec.targetRuntimeId
                    );
                    pendingSelection.reset();
                }
                if (emittedSelectionHand) {
                    next.mainHandEquipment = std::move(emittedSelectionHand);
                } else if (parsed.mainHandEquipment) {
                    auto& hand = *parsed.mainHandEquipment;
                    if (!prev.mainHandEquipment
                        || !sameAfterRuntimeId(
                            hand.payload, local->runtimeId, *prev.mainHandEquipment, spec.targetRuntimeId
                        )) {
                        CaptureError remapErr;
                        if (remapActorPacket(mHost, hand, spec, remapErr)) {
                            next.mainHandEquipment = hand.payload;
                            auto const lastHand    = std::find_if(out.packets.rbegin(), out.packets.rend(), [&](auto const& p) {
                                return mainHandSlot(p, spec.targetRuntimeId) >= 0;
                            });
                            if (lastHand == out.packets.rend() || lastHand->payload != hand.payload)
                                out.packets.push_back(std::move(hand));
                        }
                    }
                }
                if (parsed.offhandEquipment) {
                    auto& offhand = *parsed.offhandEquipment;
                    if (!prev.offhandEquipment
                        || !sameAfterRuntimeId(
                            offhand.payload, local->runtimeId, *prev.offhandEquipment, spec.targetRuntimeId
                        )) {
                        CaptureError remapErr;
                        if (remapActorPacket(mHost, offhand, spec, remapErr)) {
                            next.offhandEquipment = offhand.payload;
                            appendDistinctLocalPacket(out.packets, std::move(offhand), spec.targetRuntimeId, true);
                        }
                    }
                }
                if (parsed.armorEquipment) {
                    auto& armor = *parsed.armorEquipment;
                    if (!prev.armorEquipment
                        || !sameAfterRuntimeId(
                            armor.payload, local->runtimeId, *prev.armorEquipment, spec.targetRuntimeId
                        )) {
                        CaptureError remapErr;
                        if (remapActorPacket(mHost, armor, spec, remapErr)) {
                            next.armorEquipment = armor.payload;
                            appendDistinctLocalPacket(out.packets, std::move(armor), spec.targetRuntimeId, false);
                        }
                    }
                }
                std::lock_guard hudLock(mMutex);
                if (mCurrentDimensionId == guard.dimensionId) mLocalHud = std::move(next);
            }
        } else if (emittedSelectionHand) {
            std::lock_guard hudLock(mMutex);
            if (mLocalHud.matches(guard, localKey)) mLocalHud.mainHandEquipment = std::move(emittedSelectionHand);
        }
    } else if (emittedSelectionHand) {
        std::lock_guard hudLock(mMutex);
        if (mLocalHud.matches(guard, localKey)) mLocalHud.mainHandEquipment = std::move(emittedSelectionHand);
    }
    if (pendingSelection) {
        appendLocalSelection(
            out.packets, pendingSelection->slot, std::move(pendingSelection->hand), spec.targetRuntimeId
        );
    }
    bool startedSwing = false;
    {
        std::lock_guard swingLock(mMutex);
        if (!local->swinging) {
            mLastLocalPlayerSwingTime.reset();
        } else {
            startedSwing = !mLastLocalPlayerSwingTime || local->swingTime < *mLastLocalPlayerSwingTime;
            mLastLocalPlayerSwingTime = local->swingTime;
        }
    }
    if (startedSwing) {
        bool const includeHand = protocol::isGameVersionAtLeast(mHost.system().gameVersion(), 60);
        out.packets.push_back(encodeLocalSwing(spec.targetRuntimeId, includeHand));
    }
    // Suppress repeated snapshot spawns while tracking movement even without a synthetic spawn.
    std::unordered_map<int64_t, uint64_t> previous;
    previous.reserve(mKnownActorKeys.size());
    for (auto const& key : mKnownActorKeys) previous.emplace(key.uniqueId, key.runtimeId);
    mKnownActorKeys.clear();
    mKnownActorKeys.reserve(batch.actors.size());
    for (auto& actor : batch.actors) {
        auto const it = previous.find(actor.uniqueId);
        if (it != previous.end() && it->second == actor.runtimeId) actor.spawnPacket.reset();
        if (actor.alive) mKnownActorKeys.push_back({actor.uniqueId, actor.runtimeId});
    }
    batch.actors.push_back(std::move(*local));
    auto delta = mEntities.collectDelta(batch.actors, guard.dimensionId, pin, spec);
    appendMoved(out.packets, delta.packets);
    out.entityMoves  = std::move(delta.entityMoves);
    out.cameraSample = sampleCamera(guard, pin, false);
}

RecordingPackExportJob WorldCapture::takePackExportJob() {
    RecordingPackExportJob job;
    if (mPacks.empty() || !embedServerPacksEnabled(mHost.system())) return job;
    job.finalizeStagedPacks = [packs = mPacks](std::filesystem::path const& dir) {
        core::io::packs::ServerPackSnapshot snapshot;
        for (auto const& pack : packs) {
            auto key       = core::io::packs::packKey(pack.uuid, pack.version);
            auto directory = core::io::packs::fromUtf8(pack.path);
            if (core::io::packs::manifestKey(directory) != key) continue;
            snapshot.announced.push_back(
                {pack.uuid, pack.version, core::io::packs::folderFor(key), std::move(directory)}
            );
        }
        if (!snapshot.announced.empty()) core::io::packs::embedServerPacks(dir, snapshot);
        core::io::packs::completeServerPacks(dir);
    };
    job.writeResourcePacks = [](playback::io::ArchiveEntryWriter& writer, std::filesystem::path const& dir) {
        auto stats = core::io::packs::writeReplayResourcePacks(writer, dir);
        return ReplayResourcePackStats{stats.packs, stats.entries, stats.bytes};
    };
    return job;
}

} // namespace playback::core::recording
