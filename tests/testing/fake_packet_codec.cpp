#include "testing/fake_packet_codec.h"

#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"

#include <cmath>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <utility>

namespace playback::testing {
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

bool readIdentity(ByteBuffer& buf, ports::StartGameIdentity& id) {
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

bool readRules(ByteBuffer& buf, ports::StartGameEnvironmentValues& values) {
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
    uint32_t                      count{};
    std::size_t                   uuidStart{};
    std::size_t                   idEnd{};
    std::size_t                   nameEnd{};
    ports::PlayerListEntrySummary entry;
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

uint8_t rotationByte(float angle) {
    auto const scaled = std::floor(std::fmod(angle, 360.0f) * 256.0f / 360.0f);
    return static_cast<uint8_t>(static_cast<int>(scaled));
}

} // namespace

std::optional<ports::StartGameIdentity>
FakePacketCodec::parseStartGameIdentity(std::string_view payload) const noexcept {
    ByteBuffer               buf(payload);
    ports::StartGameIdentity id;
    if (!readIdentity(buf, id)) return std::nullopt;
    return id;
}

bool FakePacketCodec::parseStartGameEnvironment(
    std::string_view                   payload,
    ports::StartGameEnvironmentValues& out
) const noexcept {
    ByteBuffer                        buf(payload);
    ports::StartGameIdentity          id;
    ports::StartGameEnvironmentValues values;
    bool                              ignored{};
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
}

std::optional<ports::AddPlayerHeader> FakePacketCodec::parseAddPlayerHeader(std::string_view payload) const noexcept {
    ByteBuffer             buf(payload);
    ports::AddPlayerHeader player;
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
}

std::string FakePacketCodec::encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const& s) const {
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

bool parsePlayerListRemoveEntries(std::string_view payload, std::vector<ports::PlayerListEntrySummary>& entries) {
    if (payload.empty()) return false;
    ByteBuffer buf(payload);
    // Flat Remove starts with action 1. Cereal's single Remove starts with 1,0,1.
    bool const flat = payload.front() == 1 && payload.size() > 1 && payload[1] != 0;
    if (flat) ++buf.mReadPointer;
    auto const count = buf.getUnsignedVarInt();
    if (!count || !count.value() || payload.size() - buf.mReadPointer != count.value() * (flat ? 16ull : 18ull)) {
        return false;
    }
    std::vector<ports::PlayerListEntrySummary> parsed(count.value());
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

bool FakePacketCodec::parsePlayerListEntries(
    std::string_view                            payload,
    std::vector<ports::PlayerListEntrySummary>& out
) const noexcept {
    if (auto add = firstAdd(payload)) {
        out.clear();
        out.push_back(std::move(add->entry));
        return true;
    }
    std::vector<ports::PlayerListEntrySummary> entries;
    if (!parsePlayerListRemoveEntries(payload, entries)) return false;
    out = std::move(entries);
    return true;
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
    ByteBuffer                         in;
    ports::LocalPlayerRemapSpec const& spec;
    ByteBuffer                         out{};
    std::size_t                        copied{};
    bool                               hasRemoveWithoutUuid{false};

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

std::optional<ports::LocalPlayerRemapResult>
tryRemapMinimalAddPlayer(std::string_view payload, ports::LocalPlayerRemapSpec const& spec) {
    using ports::LocalPlayerRemapStatus;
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
    if (!local) return ports::LocalPlayerRemapResult{LocalPlayerRemapStatus::NotMatched, {}};

    rewrite.replace(deviceStart);
    rewrite.out.writeString("");
    rewrite.out.writeUnsignedInt(platform.value());
    return ports::LocalPlayerRemapResult{LocalPlayerRemapStatus::Remapped, std::move(rewrite.out.mBuffer)};
}
} // namespace

ports::LocalPlayerRemapResult FakePacketCodec::remapLocalPlayerPacket(
    uint16_t                           packetId,
    std::string_view                   payload,
    ports::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>            serializationMode
) const {
    using ports::LocalPlayerRemapStatus;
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
        // Older fixtures expose only the first Add header, even when the count exceeds one.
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

ports::PacketTransformResult FakePacketCodec::setPlayerSkinTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const {
    using ports::PacketTransformStatus;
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

ports::PacketTransformResult FakePacketCodec::setPlayerListSkinsTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const {
    using ports::PacketTransformStatus;
    if (serializationMode.has_value() && *serializationMode != 0u) {
        return {PacketTransformStatus::Unsupported, {}};
    }
    auto const add = firstAdd(payload);
    if (!add) {
        std::vector<ports::PlayerListEntrySummary> removeEntries;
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

std::string FakePacketCodec::encodeMovePlayer(ports::MovePlayerSpec const& s) const {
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

std::string FakePacketCodec::encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const& s) const {
    if (!validPose(s)) return {};
    ByteBuffer buf;
    buf.writeUnsignedVarInt64(s.runtimeId);
    buf.writeByte(static_cast<uint8_t>((s.onGround ? 1 : 0) | (s.teleport ? 2 : 0)));
    writePosition(buf, s);
    buf.writeByte(rotationByte(s.pitch));
    buf.writeByte(rotationByte(s.yaw));
    buf.writeByte(rotationByte(s.headYaw));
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

bool readOffset(ByteBuffer& buf, ports::SubChunkRequestOffset& offset) {
    auto const x = buf.getByte();
    auto const y = buf.getByte();
    auto const z = buf.getByte();
    if (!x || !y || !z) return false;
    offset = {static_cast<int8_t>(x.value()), static_cast<int8_t>(y.value()), static_cast<int8_t>(z.value())};
    return true;
}

std::optional<ports::SubChunkCoord> absoluteCoord(ports::SubChunkCoord center, ports::SubChunkRequestOffset offset) {
    int64_t const x = static_cast<int64_t>(center.x) + offset.dx;
    int64_t const y = static_cast<int64_t>(center.y) + offset.dy;
    int64_t const z = static_cast<int64_t>(center.z) + offset.dz;
    if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(y) || !std::in_range<int32_t>(z)) return std::nullopt;
    return ports::SubChunkCoord{
        center.dimension,
        static_cast<int32_t>(x),
        static_cast<int32_t>(y),
        static_cast<int32_t>(z)
    };
}

bool readMap(ByteBuffer& buf, uint8_t& type, std::optional<HeightMap>& map) {
    auto const tag = buf.getByte();
    bool       present{};
    if (!tag || tag.value() > 3 || !readFlag(buf, present)) return false;
    type = tag.value();
    if (!present) return true;
    auto& data = map.emplace();
    for (std::size_t row = 0; row < 16; ++row) {
        // Short synthetic rows occupy the start of a zero-initialized 16-byte row.
        auto const length = buf.getUnsignedVarInt();
        if (!length || length.value() > 16 || !readBytes(buf, data.data() + row * 16, length.value())) return false;
    }
    return true;
}

bool readEntry(ByteBuffer& buf, ports::SubChunkEntryData& entry) {
    auto const result = buf.getByte();
    bool       present{};
    if (!result || result.value() > 6 || !readFlag(buf, present)) return false;
    entry.result = result.value();
    if (present) {
        auto bytes = buf.getString(buf.view().size());
        if (!bytes) return false;
        entry.serializedSubChunk = std::move(bytes.value());
    }
    if (!readMap(buf, entry.heightMapType, entry.heightMapData)
        || !readMap(buf, entry.renderHeightMapType, entry.renderHeightMapData) || !readFlag(buf, present))
        return false;
    if (present) {
        auto const blob = buf.getUnsignedInt64();
        if (!blob) return false;
        entry.blobId = blob.value();
    }
    return true;
}

void writeHeader(ByteBuffer& buf, ports::SubChunkCoord center, std::size_t count) {
    buf.writeBool(false);
    buf.writeVarInt(center.dimension);
    buf.writeUnsignedInt(static_cast<uint32_t>(center.x));
    buf.writeUnsignedInt(static_cast<uint32_t>(center.y));
    buf.writeUnsignedInt(static_cast<uint32_t>(center.z));
    buf.writeUnsignedVarInt(static_cast<uint32_t>(count));
}

void writeMap(ByteBuffer& buf, uint8_t type, std::optional<HeightMap> const& map) {
    buf.writeByte(type);
    buf.writeBool(map.has_value());
    if (!map) return;
    for (std::size_t row = 0; row < 16; ++row) {
        buf.writeUnsignedVarInt(16);
        buf.write(map->data() + row * 16, 16);
    }
}

bool writeEntry(ByteBuffer& buf, ports::SubChunkRequestOffset offset, ports::SubChunkEntryData const& entry) {
    if (entry.result > 6 || entry.heightMapType > 3 || entry.renderHeightMapType > 3
        || (entry.serializedSubChunk && !std::in_range<uint32_t>(entry.serializedSubChunk->size())))
        return false;
    buf.writeByte(static_cast<uint8_t>(offset.dx));
    buf.writeByte(static_cast<uint8_t>(offset.dy));
    buf.writeByte(static_cast<uint8_t>(offset.dz));
    buf.writeByte(entry.result);
    buf.writeBool(entry.serializedSubChunk.has_value());
    if (entry.serializedSubChunk) buf.writeString(*entry.serializedSubChunk);
    writeMap(buf, entry.heightMapType, entry.heightMapData);
    writeMap(buf, entry.renderHeightMapType, entry.renderHeightMapData);
    buf.writeBool(entry.blobId.has_value());
    if (entry.blobId) buf.writeUnsignedInt64(*entry.blobId);
    return true;
}

} // namespace

std::optional<ports::LevelChunkHeader> FakePacketCodec::parseLevelChunkHeader(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const chunkX    = buf.getVarInt();
    auto const chunkZ    = buf.getVarInt();
    auto const dimension = buf.getVarInt();
    auto const count     = buf.getUnsignedVarInt();
    if (!chunkX || !chunkZ || !dimension || !count) return std::nullopt;
    bool requestMode{};
    if (!readFlag(buf, requestMode)) return std::nullopt;
    if (requestMode) {
        if (!buf.getVarInt()) return std::nullopt;
    }
    bool cacheEnabled{};
    if (!readFlag(buf, cacheEnabled)) return std::nullopt;
    return ports::LevelChunkHeader{
        .dimension    = dimension.value(),
        .chunkX       = chunkX.value(),
        .chunkZ       = chunkZ.value(),
        .cacheEnabled = cacheEnabled,
        .requestMode  = requestMode,
    };
}

bool FakePacketCodec::parseSubChunkPacket(std::string_view payload, ports::DecodedSubChunkPacket& out) const {
    ByteBuffer buf(payload);
    bool       cache{};
    if (!readFlag(buf, cache)) return false;
    auto const           dimension = buf.getVarInt();
    ports::SubChunkCoord center;
    if (!dimension || !readCenter(buf, center.x, center.y, center.z)) return false;
    center.dimension = dimension.value();
    auto const count = buf.getUnsignedVarInt();
    if (!count || count.value() > kMaxEntries || count.value() > (payload.size() - buf.mReadPointer) / 10) return false;
    ports::DecodedSubChunkPacket decoded;
    decoded.dimension    = center.dimension;
    decoded.centerX      = center.x;
    decoded.centerY      = center.y;
    decoded.centerZ      = center.z;
    decoded.cacheEnabled = cache;
    decoded.entries.resize(count.value());
    for (auto& entry : decoded.entries) {
        ports::SubChunkRequestOffset offset;
        if (!readOffset(buf, offset)) return false;
        auto const coord = absoluteCoord(center, offset);
        if (!coord || !readEntry(buf, entry)) return false;
        entry.coord = *coord;
    }
    if (buf.mReadPointer != payload.size()) return false;
    out = std::move(decoded);
    return true;
}

std::string FakePacketCodec::encodeSubChunkPacket(
    int32_t                                   dimension,
    int32_t                                   centerX,
    int32_t                                   centerY,
    int32_t                                   centerZ,
    std::span<ports::SubChunkEntryData const> entries
) const {
    if (entries.size() > kMaxEntries) return {};
    ByteBuffer                 buf;
    ports::SubChunkCoord const center{dimension, centerX, centerY, centerZ};
    writeHeader(buf, center, entries.size());
    for (auto const& entry : entries) {
        if (entry.coord.dimension != dimension) return {};
        int64_t const dx = static_cast<int64_t>(entry.coord.x) - centerX;
        int64_t const dy = static_cast<int64_t>(entry.coord.y) - centerY;
        int64_t const dz = static_cast<int64_t>(entry.coord.z) - centerZ;
        if (!std::in_range<int8_t>(dx) || !std::in_range<int8_t>(dy) || !std::in_range<int8_t>(dz)) return {};
        ports::SubChunkRequestOffset const offset{
            static_cast<int8_t>(dx),
            static_cast<int8_t>(dy),
            static_cast<int8_t>(dz),
        };
        if (!writeEntry(buf, offset, entry)) return {};
    }
    return std::move(buf.mBuffer);
}

bool FakePacketCodec::parseSubChunkPacketEntries(
    std::string_view                       payload,
    std::vector<ports::SubChunkEntryData>& out
) const {
    ports::DecodedSubChunkPacket decoded;
    if (!parseSubChunkPacket(payload, decoded)) return false;
    out.insert(
        out.end(),
        std::make_move_iterator(decoded.entries.begin()),
        std::make_move_iterator(decoded.entries.end())
    );
    return true;
}

std::optional<ports::DecodedSubChunkRequest>
FakePacketCodec::decodeSubChunkRequestPacket(std::string_view payload) const noexcept {
    // A 20-byte Cereal request can also look like an empty fixed-width request.
    for (bool cereal : {true, false}) {
        ByteBuffer                    buf(payload);
        ports::DecodedSubChunkRequest request;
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
}

std::string FakePacketCodec::encodeSubChunkResponsePacket(
    int32_t                                                                                             dimension,
    int32_t                                                                                             centerX,
    int32_t                                                                                             centerY,
    int32_t                                                                                             centerZ,
    std::span<ports::SubChunkRequestOffset const>                                                       offsets,
    std::unordered_map<ports::SubChunkCoord, ports::SubChunkEntryData, ports::SubChunkCoordHash> const& index,
    std::size_t*                                                                                        outMatchedCount,
    std::size_t*                                                                                        outAllAirCount
) const {
    if (outMatchedCount) *outMatchedCount = 0;
    if (outAllAirCount) *outAllAirCount = 0;
    if (offsets.size() > kMaxEntries) return {};
    ByteBuffer                 buf;
    ports::SubChunkCoord const center{dimension, centerX, centerY, centerZ};
    writeHeader(buf, center, offsets.size());
    ports::SubChunkEntryData air;
    air.result          = 6;
    std::size_t matched = 0;
    for (auto const& offset : offsets) {
        auto const coord = absoluteCoord(center, offset);
        if (!coord) return {};
        auto const it = index.find(*coord);
        if (!writeEntry(buf, offset, it == index.end() ? air : it->second)) return {};
        if (it != index.end()) ++matched;
    }
    if (outMatchedCount) *outMatchedCount = matched;
    if (outAllAirCount) *outAllAirCount = offsets.size() - matched;
    return std::move(buf.mBuffer);
}

ports::EncodedPersistentChunkPackets
FakePacketCodec::encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const {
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

    ByteBuffer                 chunks;
    ports::SubChunkCoord const center{col.dimensionId, col.chunkX, col.minimumSubChunkY, col.chunkZ};
    if (!col.subChunks.empty()) writeHeader(chunks, center, col.subChunks.size());
    for (auto const& sub : col.subChunks) {
        ports::SubChunkRequestOffset const offset{sub.offsetX, sub.offsetY, sub.offsetZ};
        if (!absoluteCoord(center, offset)) return {};
        ports::SubChunkEntryData entry;
        entry.result = sub.allAir ? 6 : 1;
        if (!sub.allAir || !sub.serializedSubChunk.empty()) entry.serializedSubChunk = sub.serializedSubChunk;
        entry.heightMapType = static_cast<uint8_t>(sub.heightMapType);
        if (entry.heightMapType == 1) {
            if (sub.heightMapBytes.size() != 256) return {};
            std::memcpy(entry.heightMapData.emplace().data(), sub.heightMapBytes.data(), 256);
        }
        if (!writeEntry(chunks, offset, entry)) return {};
    }
    return {std::move(level.mBuffer), std::move(chunks.mBuffer)};
}

std::optional<int32_t>
FakePacketCodec::extractPacketDimension(uint16_t packetId, std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    if (packetId == 58) { // FullChunkData: [chunkX: varint][chunkZ: varint][dimensionId: varint]
        if (!buf.getVarInt() || !buf.getVarInt()) return std::nullopt;
    } else if (packetId == 174) { // SubChunkPacket
        bool cache{};
        if (!readFlag(buf, cache)) return std::nullopt;
    } else if (packetId == 61) { // ChangeDimension: [dimensionId: zigzag varint]
    } else {
        return std::nullopt;
    }
    auto const dimension = buf.getVarInt();
    if (!dimension) return std::nullopt;
    return dimension.value();
}

std::optional<ports::SetTimePacketView> FakePacketCodec::parseSetTime(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const time = buf.getVarInt();
    if (!time) return std::nullopt;
    return ports::SetTimePacketView{.time = time.value()};
}

std::optional<ports::LevelEventPacketView> FakePacketCodec::parseLevelEvent(std::string_view payload) const noexcept {
    ByteBuffer                  buf(payload);
    ports::LevelEventPacketView out;
    auto const                  eventId = buf.getVarInt();
    if (!eventId) return std::nullopt;
    out.eventId = eventId.value();
    if (!readFloat(buf, out.x) || !readFloat(buf, out.y) || !readFloat(buf, out.z)) return std::nullopt;
    auto const data = buf.getVarInt();
    if (!data) return std::nullopt;
    out.data = data.value();
    return out;
}

namespace {

constexpr uint64_t kMaxGameRuleNameLength    = 64;
constexpr uint32_t kMaxGameRuleCount         = 256;
constexpr uint64_t kMaxWireStringLength      = 256;
constexpr uint64_t kMaxObjectiveStringLength = 4096;

bool knownGameRuleType(uint32_t type) noexcept {
    return type == static_cast<uint32_t>(ports::GameRuleType::Invalid)
        || type == static_cast<uint32_t>(ports::GameRuleType::Bool)
        || type == static_cast<uint32_t>(ports::GameRuleType::Int)
        || type == static_cast<uint32_t>(ports::GameRuleType::Float);
}

bool readGameRuleValue(ByteBuffer& buf, ports::GameRuleEntry& entry) noexcept {
    switch (entry.type) {
    case ports::GameRuleType::Invalid:
        return true;
    case ports::GameRuleType::Bool: {
        auto const value = buf.getByte();
        if (!value || value.value() > 1u) return false;
        entry.boolValue = value.value() != 0u;
        return true;
    }
    case ports::GameRuleType::Int: {
        // GameRulesChanged writes a fixed little-endian uint32, not a zigzag varint.
        auto const value = buf.getUnsignedInt();
        if (!value) return false;
        entry.intBits = value.value();
        return true;
    }
    case ports::GameRuleType::Float: {
        auto const value = buf.getFloat();
        if (!value || !std::isfinite(value.value())) return false;
        entry.floatValue = value.value();
        return true;
    }
    }
    return false;
}

} // namespace

std::optional<ports::GameRulesChangedPacketView>
FakePacketCodec::parseGameRulesChanged(std::string_view payload) const noexcept {
    ByteBuffer                        buf(payload);
    ports::GameRulesChangedPacketView out;
    auto const                        count = buf.getUnsignedVarInt();
    if (!count || count.value() > kMaxGameRuleCount) return std::nullopt;
    out.rules.reserve(count.value());
    for (uint32_t index = 0; index < count.value(); ++index) {
        ports::GameRuleEntry entry;
        auto                 name = buf.getString(kMaxGameRuleNameLength);
        if (!name) return std::nullopt;
        entry.name          = std::move(name.value());
        auto const editable = buf.getByte();
        if (!editable || editable.value() > 1u) return std::nullopt;
        entry.editable  = editable.value() != 0u;
        auto const type = buf.getUnsignedVarInt();
        if (!type || !knownGameRuleType(type.value())) return std::nullopt;
        entry.type = static_cast<ports::GameRuleType>(type.value());
        if (!readGameRuleValue(buf, entry)) return std::nullopt;
        out.rules.push_back(std::move(entry));
    }
    return out;
}

std::string FakePacketCodec::encodeGameRulesChanged(std::span<ports::GameRuleEntry const> rules) const {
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
        case ports::GameRuleType::Invalid:
            break;
        case ports::GameRuleType::Bool:
            buf.writeBool(rule.boolValue);
            break;
        case ports::GameRuleType::Int:
            buf.writeUnsignedInt(rule.intBits);
            break;
        case ports::GameRuleType::Float:
            buf.writeFloat(rule.floatValue);
            break;
        }
    }
    return std::string(buf.view());
}

std::optional<ports::AddActorHeader> FakePacketCodec::parseAddActorHeader(std::string_view payload) const noexcept {
    ByteBuffer            buf(payload);
    ports::AddActorHeader out;
    auto const            unique = buf.getVarInt64();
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
}

std::string FakePacketCodec::encodeRemoveActor(int64_t uniqueId) const {
    ByteBuffer buf;
    buf.writeVarInt64(uniqueId);
    return std::move(buf.mBuffer);
}

std::optional<int64_t> FakePacketCodec::parseRemoveActorUniqueId(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const unique = buf.getVarInt64();
    if (!unique) return std::nullopt;
    return unique.value();
}

std::optional<ports::SetDisplayObjectiveHeader>
FakePacketCodec::parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto       displaySlot = buf.getString(kMaxObjectiveStringLength);
    if (!displaySlot) return std::nullopt;
    auto objectiveName = buf.getString(kMaxObjectiveStringLength);
    if (!objectiveName) return std::nullopt;
    return ports::SetDisplayObjectiveHeader{
        .displaySlot   = std::move(displaySlot.value()),
        .objectiveName = std::move(objectiveName.value()),
    };
}

std::optional<std::string> FakePacketCodec::parseRemoveObjectiveName(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto       name = buf.getString(kMaxObjectiveStringLength);
    if (!name || buf.mReadPointer != payload.size()) return std::nullopt;
    return std::move(name.value());
}

std::string FakePacketCodec::encodeRemoveObjective(std::string_view objectiveName) const {
    ByteBuffer buf;
    buf.writeString(objectiveName);
    return std::move(buf.mBuffer);
}

std::optional<ports::ContainerOpenHeader>
FakePacketCodec::parseContainerOpenHeader(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const containerId   = buf.getByte();
    auto const containerType = buf.getByte();
    if (!containerId || !containerType) return std::nullopt;
    auto const blockX = buf.getVarInt();
    auto const blockY = buf.getVarInt();
    auto const blockZ = buf.getVarInt();
    auto const entity = buf.getVarInt64();
    if (!blockX || !blockY || !blockZ || !entity || buf.mReadPointer != payload.size()) return std::nullopt;
    return ports::ContainerOpenHeader{
        .containerId    = static_cast<int8_t>(containerId.value()),
        .containerType  = static_cast<int8_t>(containerType.value()),
        .blockX         = blockX.value(),
        .blockY         = blockY.value(),
        .blockZ         = blockZ.value(),
        .entityUniqueId = entity.value(),
    };
}

std::optional<ports::ContainerCloseHeader>
FakePacketCodec::parseContainerCloseHeader(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const containerId     = buf.getByte();
    auto const containerType   = buf.getByte();
    auto const serverInitiated = buf.getByte();
    if (!containerId || !containerType || !serverInitiated || serverInitiated.value() > 1u
        || buf.mReadPointer != payload.size()) {
        return std::nullopt;
    }
    return ports::ContainerCloseHeader{
        .containerId          = static_cast<int8_t>(containerId.value()),
        .containerType        = static_cast<int8_t>(containerType.value()),
        .serverInitiatedClose = serverInitiated.value() != 0u,
    };
}

std::string
FakePacketCodec::encodeContainerClose(int8_t containerId, int8_t containerType, bool serverInitiatedClose) const {
    ByteBuffer buf;
    buf.writeByte(static_cast<uint8_t>(containerId));
    buf.writeByte(static_cast<uint8_t>(containerType));
    buf.writeBool(serverInitiatedClose);
    return std::move(buf.mBuffer);
}

std::optional<ports::UpdateTradeHeader>
FakePacketCodec::parseUpdateTradeHeader(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const containerId   = buf.getByte();
    auto const containerType = buf.getByte();
    if (!containerId || !containerType) return std::nullopt;
    auto const size              = buf.getVarInt();
    auto const traderTier        = buf.getVarInt();
    auto const entity            = buf.getVarInt64();
    auto const lastTradingPlayer = buf.getVarInt64();
    if (!size || !traderTier || !entity || !lastTradingPlayer) return std::nullopt;
    return ports::UpdateTradeHeader{
        .containerId       = static_cast<int8_t>(containerId.value()),
        .containerType     = static_cast<int8_t>(containerType.value()),
        .size              = size.value(),
        .traderTier        = traderTier.value(),
        .entityUniqueId    = entity.value(),
        .lastTradingPlayer = lastTradingPlayer.value(),
    };
}

std::optional<ports::UpdateEquipHeader>
FakePacketCodec::parseUpdateEquipHeader(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const containerId   = buf.getByte();
    auto const containerType = buf.getByte();
    if (!containerId || !containerType) return std::nullopt;
    auto const size   = buf.getVarInt();
    auto const entity = buf.getVarInt64();
    if (!size || !entity) return std::nullopt;
    return ports::UpdateEquipHeader{
        .containerId    = static_cast<int8_t>(containerId.value()),
        .containerType  = static_cast<int8_t>(containerType.value()),
        .size           = size.value(),
        .entityUniqueId = entity.value(),
    };
}

std::optional<ports::ChangeDimensionTarget>
FakePacketCodec::parseChangeDimension(std::string_view payload) const noexcept {
    ByteBuffer buf(payload);
    auto const dimensionId = buf.getVarInt();
    if (!dimensionId) return std::nullopt;
    ports::ChangeDimensionTarget target{.dimensionId = dimensionId.value()};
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
}

} // namespace playback::testing
