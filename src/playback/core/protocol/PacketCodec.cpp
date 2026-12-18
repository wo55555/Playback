#include "playback/core/protocol/PacketCodec.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"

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
    std::size_t            uuidStart{};
    std::size_t            idEnd{};
    std::size_t            nameEnd{};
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
    add.count     = count.value();
    add.uuidStart = buf.mReadPointer;
    if (!readBytes(buf, add.entry.uuid.data(), add.entry.uuid.size())) return std::nullopt;
    auto const id = buf.getVarInt64();
    add.idEnd     = buf.mReadPointer;
    auto name     = buf.getString(256);
    add.nameEnd   = buf.mReadPointer;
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
    if (!buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt() || !readFlag(buf, ignored) || !buf.getVarInt()
        || !buf.getVarInt() || !buf.getVarInt() || !buf.getVarInt())
        return false;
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
    buf.writeVarInt(s.gameType);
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
using core::recording::kLocalPlayerRemapPackets;
using core::recording::matchesLocalPlayerIdentity;
using core::recording::remapRuntimeIdIfMatches;
using core::recording::remapUniqueIdIfMatches;
using core::recording::remapUuidIfMatches;

enum class Wire {
    StartGame,
    Unique,
    Runtime,
    Skin,
    Player,
    Links,
    Pair,
    List,
    Trade,
    Score,
    Identity,
    Emote,
    Items,
    Animation
};
struct Dispatch {
    uint16_t id;
    Wire     wire;
};
constexpr Dispatch kDispatch[]{
    {Packets::StartGame,                         Wire::StartGame},
    {Packets::AddPlayer,                         Wire::Player   },
    {Packets::AddActor,                          Wire::Links    },
    {Packets::RemoveActor,                       Wire::Unique   },
    {Packets::TakeItemActor,                     Wire::Items    },
    {Packets::ActorEvent,                        Wire::Runtime  },
    {Packets::MobEffect,                         Wire::Runtime  },
    {Packets::UpdateAttributes,                  Wire::Runtime  },
    {Packets::PlayerEquipment,                   Wire::Runtime  },
    {Packets::MobArmorEquipment,                 Wire::Runtime  },
    {Packets::PlayerAction,                      Wire::Runtime  },
    {Packets::SetActorData,                      Wire::Runtime  },
    {Packets::SetActorMotion,                    Wire::Runtime  },
    {Packets::SetActorLink,                      Wire::Pair     },
    {Packets::Animate,                           Wire::Runtime  },
    {Packets::Respawn,                           Wire::Runtime  },
    {Packets::PlayerList,                        Wire::List     },
    {Packets::BossEvent,                         Wire::Unique   },
    {Packets::UpdateTrade,                       Wire::Trade    },
    {Packets::PlayerSkin,                        Wire::Skin     },
    {Packets::SetScore,                          Wire::Score    },
    {Packets::SetScoreboardIdentity,             Wire::Identity },
    {Packets::SpawnParticleEffect,               Wire::Unique   },
    {Packets::LevelSoundEvent,                   Wire::Unique   },
    {Packets::Emote,                             Wire::Emote    },
    {Packets::UpdatePlayerGameType,              Wire::Unique   },
    {Packets::EmoteList,                         Wire::Runtime  },
    {Packets::MotionPredictionHints,             Wire::Runtime  },
    {Packets::TriggerAnimation,                  Wire::Animation},
    {Packets::UpdateAbilitiesPacket,             Wire::Unique   },
    {Packets::MovementEffect,                    Wire::Runtime  },
    {Packets::PlayerUpdateEntityOverridesPacket, Wire::Unique   },
    {Packets::PlayerLocation,                    Wire::Unique   },
};
static_assert(std::size(kDispatch) == 33 && std::size(kDispatch) == kLocalPlayerRemapPackets.size());
static_assert([] {
    for (std::size_t i = 0; i < std::size(kDispatch); ++i) {
        if (kDispatch[i].id != kLocalPlayerRemapPackets[i].packetId) return false;
    }
    return true;
}());

// Copy untouched ranges verbatim, starting only at the first match.
struct RemapWire {
    ByteBuffer                  in;
    LocalPlayerRemapSpec const& spec;
    ByteBuffer                  out{};
    std::size_t                 copied{};
    bool                        hasRemoveWithoutUuid{false};

    void replace(std::size_t start) {
        out.write(in.view().data() + copied, start - copied);
        copied = in.mReadPointer;
    }

    bool unique() {
        auto const start = in.mReadPointer;
        auto       id    = in.getVarInt64();
        if (!id) return false;
        if (remapUniqueIdIfMatches(id.value(), spec)) {
            replace(start);
            out.writeVarInt64(id.value());
        }
        return true;
    }

    bool runtime(bool emote = false) {
        auto const start = in.mReadPointer;
        auto       id    = in.getUnsignedVarInt64();
        if (!id) return false;
        if (remapRuntimeIdIfMatches(id.value(), spec)) {
            replace(start);
            out.writeUnsignedVarInt64(id.value());
            if (emote) return privacy(true);
        }
        return true;
    }

    bool privacy(bool local) {
        auto const start = in.mReadPointer;
        if (!in.getString(32768) || !in.getString(32768)) return false;
        if (local) {
            replace(start);
            out.writeString("");
            out.writeString("");
        }
        return true;
    }

    bool repeated(auto field) {
        auto const count = in.getUnsignedVarInt();
        if (!count) return false;
        for (uint32_t i = 0; i < count.value(); ++i) {
            if (!field()) return false;
        }
        return true;
    }

    bool links() {
        return repeated([&] { return unique() && unique(); });
    }

    bool player() {
        auto const uid = in.getVarInt64();
        auto const rid = in.getUnsignedVarInt64();
        Uuid       uuid{};
        if (!uid || !rid || !readBytes(in, uuid.data(), uuid.size())) return false;
        bool const local = matchesLocalPlayerIdentity(uid.value(), rid.value(), uuid, spec);
        if (local) {
            replace(0);
            out.writeVarInt64(spec.targetUniqueId);
            out.writeUnsignedVarInt64(spec.targetRuntimeId);
            out.write(spec.targetUuid.data(), spec.targetUuid.size());
        }
        return links() && privacy(local);
    }

    bool trade() {
        if (!in.getByte() || !in.getByte() || !in.getVarInt() || !in.getVarInt()) return false;
        return unique() && unique();
    }

    bool listEntry() {
        auto const variant = in.getByte();
        auto const action  = in.getByte();
        if (!variant || !action || action.value() > 1 || variant.value() != 1 - action.value()) return false;
        auto const start = in.mReadPointer;
        Uuid       uuid{};
        if (!readBytes(in, uuid.data(), uuid.size())) return false;
        if (action.value() == 1) {
            if (!spec.sourceUuid.has_value()) {
                hasRemoveWithoutUuid = true;
            } else if (remapUuidIfMatches(uuid, spec)) {
                replace(start);
                out.write(uuid.data(), uuid.size());
            }
            return true;
        }
        auto const uid = in.getVarInt64();
        if (!uid) return false;
        bool const local = matchesLocalPlayerIdentity(uid.value(), std::nullopt, uuid, spec);
        if (local) {
            replace(start);
            out.write(spec.targetUuid.data(), spec.targetUuid.size());
            out.writeVarInt64(spec.targetUniqueId);
        }
        return in.getString(256) && privacy(local);
    }

    bool decode(Wire wire) {
        switch (wire) {
        case Wire::StartGame:
            return unique() && runtime();
        case Wire::Unique:
            return unique();
        case Wire::Runtime:
            return runtime();
        case Wire::Player:
            return player();
        case Wire::Links:
            return links();
        case Wire::Pair:
            return unique() && unique();
        case Wire::List:
            return repeated([&] { return listEntry(); });
        case Wire::Trade:
            return trade();
        case Wire::Score:
            return repeated([&] {
                auto const type = in.getByte();
                if (!type) return false;
                if (type.value() == 3) return static_cast<bool>(in.getString(256));
                return (type.value() == 1 || type.value() == 2) && unique();
            });
        case Wire::Identity: {
            auto const action = in.getByte();
            if (!action) return false;
            if (action.value() == 1) return true;
            return action.value() == 0 && repeated([&] { return in.getVarInt64() && unique(); });
        }
        case Wire::Emote:
            return runtime(true);
        case Wire::Items:
            return runtime() && runtime();
        case Wire::Animation:
            return repeated([&] { return runtime(); });
        case Wire::Skin:
            return false;
        }
        return false;
    }
};

std::optional<LocalPlayerRemapResult>
tryRemapMinimalAddPlayer(std::string_view payload, LocalPlayerRemapSpec const& spec) {
    RemapWire rewrite{ByteBuffer(payload), spec};
    auto&     buf = rewrite.in;
    Uuid      uuid{};
    if (!readBytes(buf, uuid.data(), uuid.size())) return std::nullopt;
    auto const name    = buf.getString(256);
    auto const runtime = buf.getUnsignedVarInt64();
    if (!name || !runtime || !buf.getString(256)) return std::nullopt;

    auto const poseStart = buf.mReadPointer;
    float      ignored{};
    for (int i = 0; i < 9; ++i) {
        if (!readFloat(buf, ignored)) return std::nullopt;
    }
    if (!buf.getUnsignedInt64() || !buf.getVarInt()) return std::nullopt;
    for (int i = 0; i < 3; ++i) {
        auto const count = buf.getUnsignedVarInt();
        if (!count || count.value() != 0) return std::nullopt;
    }
    auto const uniqueStart = buf.mReadPointer;
    auto const unique      = buf.getUnsignedInt64();
    if (!unique) return std::nullopt;
    bool const local = matchesLocalPlayerIdentity(static_cast<int64_t>(unique.value()), runtime.value(), uuid, spec);
    if (local) {
        rewrite.out.write(spec.targetUuid.data(), spec.targetUuid.size());
        rewrite.out.writeString(name.value());
        rewrite.out.writeUnsignedVarInt64(spec.targetRuntimeId);
        rewrite.out.writeString("");
        rewrite.copied = poseStart;
        rewrite.replace(uniqueStart);
        rewrite.out.writeUnsignedInt64(static_cast<uint64_t>(spec.targetUniqueId));
    }

    if (!buf.getByte() || !buf.getByte()) return std::nullopt;
    bool const layers = rewrite.repeated([&] {
        return buf.getByte() && buf.getByte() && buf.getUnsignedInt() && buf.getUnsignedInt() && readFloat(buf, ignored)
            && readFloat(buf, ignored) && readFloat(buf, ignored);
    });
    bool       passenger{};
    if (!layers || !rewrite.links() || !readFlag(buf, passenger)) return std::nullopt;
    auto const deviceStart = buf.mReadPointer;
    if (!buf.getString(256)) return std::nullopt;
    auto const platform = buf.getUnsignedInt();
    if (!platform || buf.mReadPointer != payload.size()) return std::nullopt;
    if (!local) return LocalPlayerRemapResult{LocalPlayerRemapStatus::NotMatched, {}};

    rewrite.replace(deviceStart);
    rewrite.out.writeString("");
    rewrite.out.writeUnsignedInt(platform.value());
    return LocalPlayerRemapResult{LocalPlayerRemapStatus::Remapped, std::move(rewrite.out.mBuffer)};
}
} // namespace

LocalPlayerRemapResult remapLocalPlayerPacket(
    uint16_t                    packetId,
    std::string_view            payload,
    LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>     serializationMode
) {
    auto const precondition = core::recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
    if (precondition != LocalPlayerRemapStatus::NotMatched) {
        return {precondition, {}};
    }
    if (serializationMode.has_value() && *serializationMode != 0u) {
        return {LocalPlayerRemapStatus::Unsupported, {}};
    }
    if (payload.empty()) {
        return {LocalPlayerRemapStatus::Failed, {}};
    }
    auto const* desc = core::recording::findLocalPlayerRemapDescriptor(packetId);
    auto const  wire = kDispatch[desc - core::recording::kLocalPlayerRemapPackets.data()].wire;

    if (wire == Wire::Skin) {
        if (payload.size() < 17) return {LocalPlayerRemapStatus::Failed, {}};
        Uuid uuid{};
        std::memcpy(uuid.data(), payload.data(), uuid.size());
        if (!core::recording::remapUuidIfMatches(uuid, spec)) return {LocalPlayerRemapStatus::NotMatched, {}};
        std::string out(payload);
        std::memcpy(out.data(), uuid.data(), uuid.size());
        return {LocalPlayerRemapStatus::Remapped, std::move(out)};
    }

    RemapWire  rewrite{ByteBuffer(payload), spec};
    bool const decoded = rewrite.decode(wire);
    if (wire == Wire::Player && (!decoded || rewrite.in.mReadPointer != payload.size())) {
        if (auto result = tryRemapMinimalAddPlayer(payload, spec)) return std::move(*result);
        return {LocalPlayerRemapStatus::Failed, {}};
    }
    if (wire == Wire::List) {
        // decode() treats byte 0 as count, so a legacy flat Add ([0][1][uuid]...) looks like
        // count == 0 with unread trailing bytes. Require a complete read before the Cereal path.
        if (decoded && rewrite.in.mReadPointer == payload.size()) {
            if (rewrite.copied) {
                rewrite.out.write(payload.data() + rewrite.copied, payload.size() - rewrite.copied);
                return {LocalPlayerRemapStatus::Remapped, std::move(rewrite.out.mBuffer)};
            }
            if (rewrite.hasRemoveWithoutUuid) {
                return {LocalPlayerRemapStatus::SourceUnresolved, {}};
            }
            return {LocalPlayerRemapStatus::NotMatched, {}};
        }
        // Flat Add carries a variable-length skin following the player header.
        if (auto const add = firstAdd(payload)) {
            if (!core::recording::matchesLocalPlayerIdentity(
                    add->entry.uniqueId,
                    std::nullopt,
                    add->entry.uuid,
                    spec
                )) {
                return {LocalPlayerRemapStatus::NotMatched, {}};
            }
            ByteBuffer buf;
            buf.write(payload.data(), add->uuidStart);
            buf.write(spec.targetUuid.data(), spec.targetUuid.size());
            buf.writeVarInt64(spec.targetUniqueId);
            buf.write(payload.data() + add->idEnd, payload.size() - add->idEnd);
            return {LocalPlayerRemapStatus::Remapped, std::move(buf.mBuffer)};
        }
        // Flat Remove: [1][count][16B uuid * count]
        if (payload.front() == 1 && payload.size() > 1 && payload[1] != 0) {
            ByteBuffer buf(payload);
            ++buf.mReadPointer;
            auto const count = buf.getUnsignedVarInt();
            if (count && count.value() && payload.size() - buf.mReadPointer == count.value() * 16ull) {
                if (!spec.sourceUuid.has_value()) {
                    return {LocalPlayerRemapStatus::SourceUnresolved, {}};
                }
                std::string out(payload);
                bool        matched = false;
                for (uint32_t i = 0; i < count.value(); ++i) {
                    std::size_t const off = buf.mReadPointer + static_cast<std::size_t>(i) * 16u;
                    Uuid              uuid{};
                    std::memcpy(uuid.data(), out.data() + off, uuid.size());
                    if (core::recording::remapUuidIfMatches(uuid, spec)) {
                        std::memcpy(out.data() + off, uuid.data(), uuid.size());
                        matched = true;
                    }
                }
                if (matched) return {LocalPlayerRemapStatus::Remapped, std::move(out)};
                return {LocalPlayerRemapStatus::NotMatched, {}};
            }
        }
        return {LocalPlayerRemapStatus::Failed, {}};
    }

    if (!decoded) return {LocalPlayerRemapStatus::Failed, {}};
    if (!rewrite.copied) return {LocalPlayerRemapStatus::NotMatched, {}};
    rewrite.out.write(payload.data() + rewrite.copied, payload.size() - rewrite.copied);
    return {LocalPlayerRemapStatus::Remapped, std::move(rewrite.out.mBuffer)};
}

PacketTransformResult
setPlayerSkinTrusted(std::string_view payload, bool trusted, std::optional<uint32_t> serializationMode) {
    if (serializationMode.has_value() && *serializationMode != 0u) {
        return {PacketTransformStatus::Unsupported, {}};
    }
    if (payload.size() < 17) return {PacketTransformStatus::Invalid, {}};
    auto const raw = static_cast<uint8_t>(payload[16]);
    if (raw > 1u) return {PacketTransformStatus::Invalid, {}};
    bool const current = raw != 0u;
    if (current == trusted) return {PacketTransformStatus::Unchanged, {}};
    std::string out(payload);
    out[16] = static_cast<char>(trusted ? 1 : 0);
    return {PacketTransformStatus::Changed, std::move(out)};
}

PacketTransformResult
setPlayerListSkinsTrusted(std::string_view payload, bool trusted, std::optional<uint32_t> serializationMode) {
    if (serializationMode.has_value() && *serializationMode != 0u) {
        return {PacketTransformStatus::Unsupported, {}};
    }
    auto const add = firstAdd(payload);
    if (!add) {
        std::vector<PlayerListEntrySummary> removeEntries;
        if (parsePlayerListRemoveEntries(payload, removeEntries)) {
            return {PacketTransformStatus::Unchanged, {}};
        }
        return {PacketTransformStatus::Invalid, {}};
    }
    if (add->nameEnd >= payload.size()) return {PacketTransformStatus::Invalid, {}};
    auto const raw = static_cast<uint8_t>(payload[add->nameEnd]);
    if (raw > 1u) return {PacketTransformStatus::Invalid, {}};
    bool const current = raw != 0u;
    if (current == trusted) return {PacketTransformStatus::Unchanged, {}};
    std::string out(payload);
    out[add->nameEnd] = static_cast<char>(trusted ? 1 : 0);
    return {PacketTransformStatus::Changed, std::move(out)};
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

std::optional<SetTimePacketView> parseSetTime(std::string_view payload) noexcept try {
    ByteBuffer buf(payload);
    auto const time = buf.getVarInt();
    if (!time) return std::nullopt;
    return SetTimePacketView{.time = time.value()};
} catch (...) {
    return {};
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
