#if defined(_WIN32)

#include "playback/platform/windows/WindowsNativePacketCodec.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/game/compat/DimensionCompat.h"

#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ContainerClosePacket.h"
#include "mc/network/packet/ContainerOpenPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/SubChunkRequestPacket.h"
#include "mc/network/packet/UpdateEquipPacket.h"
#include "mc/network/packet/UpdateTradePacket.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/LevelSeed64.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"

#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <type_traits>
#include <utility>
#include <variant>

namespace playback::platform::windows {
namespace {

using UuidBytes      = std::array<uint8_t, 16>;
using SubChunkResult = SubChunkPacket::SubChunkRequestResult;
using MapType        = SubChunkPacket::HeightMapDataType;
using NativeMap      = std::array<std::array<schar, 16>, 16>;
using FlatMap        = std::array<int8_t, 256>;

template <class T = Packet>
std::shared_ptr<T> makePacket(MinecraftPacketIds id) {
    auto packet = MinecraftPackets::createPacket(id);
    if (!packet || packet->getId() != id) return {};
    return std::static_pointer_cast<T>(std::move(packet));
}

template <class T>
std::shared_ptr<T>
readPacket(MinecraftPacketIds id, std::string_view payload, std::optional<uint32_t> serializationMode = std::nullopt) {
    // Some payload packets hide Packet::read(stream) with a reflection overload.
    auto packet = makePacket(id);
    if (!packet) return {};
    if (serializationMode) {
        using Mode = std::remove_cvref_t<decltype(packet->getSerializationMode())>;
        packet->setSerializationMode(static_cast<Mode>(*serializationMode));
    }
    ReadOnlyBinaryStream stream(payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return {};
    return std::static_pointer_cast<T>(std::move(packet));
}

std::string writePacket(Packet const& packet) {
    BinaryStream stream;
    packet.write(stream);
    return std::move(stream.mBuffer);
}

// Before 26.40 the action applies to the whole list. Later SDKs store it per entry.
template <class List, class Add, class Remove>
void visitPlayerList(List& list, Add add, Remove remove) {
    for (auto& entry : *list.mEntries) {
        if constexpr (requires { list.mAction; }) {
            if (list.mAction == PlayerListPacketType::Add) add(entry);
            else if (list.mAction == PlayerListPacketType::Remove) remove(entry);
        } else {
            std::visit(
                [&](auto& item) {
                    if constexpr (requires { item.mId; }) add(item);
                    else remove(item);
                },
                entry
            );
        }
    }
}

template <class ActorPacket>
std::string actorTypeName(ActorPacket const* packet) {
    if constexpr (requires { packet->mActorType; }) {
        return *packet->mActorType;
    } else {
        auto const& name = packet->mType->mCanonicalName->mStr;
        return name.empty() ? *packet->mType->mFullName : name;
    }
}

template <class Move>
void setTeleport(Move& move, bool teleport) {
    using Mode          = PlayerPositionModeComponent::PositionMode;
    move.mResetPosition = teleport ? Mode::Teleport : Mode::Normal;
    if constexpr (requires { move.mTeleportData; }) {
        auto& data = *move.mTeleportData;
        using Data = std::remove_cvref_t<decltype(data)>;
        if constexpr (requires { data.reset(); }) {
            if (teleport) data = typename Data::value_type{0, -1};
            else data.reset();
        } else if (teleport) {
            data = Data{0, -1};
        }
    } else if (teleport) {
        move.mCause            = 0;
        move.mSourceEntityType = -1;
    }
}

schar rotationByte(float degrees) {
    if (!std::isfinite(degrees)) return 0;
    return static_cast<schar>(static_cast<int>(std::floor(std::fmod(degrees, 360.0f) * 256.0f / 360.0f)));
}

ports::SubChunkCoord absoluteCoord(int32_t dimension, SubChunkPos const& center, ports::SubChunkRequestOffset off) {
    return {
        dimension,
        static_cast<int32_t>(int64_t{center.x} + off.dx),
        static_cast<int32_t>(int64_t{center.y} + off.dy),
        static_cast<int32_t>(int64_t{center.z} + off.dz)
    };
}

template <class Map>
std::optional<FlatMap> readMap(Map const& map, MapType type) {
    if constexpr (requires { map.has_value(); }) {
        if (map) return std::bit_cast<FlatMap>(*map);
    } else if (type == MapType::HasData) {
        return std::bit_cast<FlatMap>(map);
    }
    return std::nullopt;
}

template <class Field, class T>
void setOptional(Field& field, std::optional<T> const& value) {
    if constexpr (requires { field.reset(); }) field = value;
    else if (value) field = *value;
    else field = Field{};
}

template <class Entry>
ports::SubChunkEntryData readEntry(Entry const& entry, bool cached) {
    ports::SubChunkEntryData data;
    data.result              = static_cast<uint8_t>(entry.mResult);
    data.serializedSubChunk  = *entry.mSerializedSubChunk;
    auto const& maps         = *entry.mHeightMapData;
    data.heightMapType       = static_cast<uint8_t>(maps.mHeightMapType);
    data.renderHeightMapType = static_cast<uint8_t>(maps.mRenderHeightMapType);
    data.heightMapData       = readMap(*maps.mSubchunkHeightMap, maps.mHeightMapType);
    data.renderHeightMapData = readMap(*maps.mSubchunkRenderHeightMap, maps.mRenderHeightMapType);
    if constexpr (requires { entry.mBlobId->has_value(); }) data.blobId = *entry.mBlobId;
    else if (cached) data.blobId = entry.mBlobId;
    return data;
}

std::shared_ptr<SubChunkPacket> makeSubChunks(int32_t dimension, SubChunkPos const& center, std::size_t count) {
    auto packet = makePacket<SubChunkPacket>(MinecraftPacketIds::SubChunkPacket);
    if (!packet) return {};
    packet->mCacheEnabled  = false;
    packet->mDimensionType = game::compat::makeDimensionType(dimension);
    packet->mCenterPos     = center;
    packet->mSubChunkData->clear();
    packet->mSubChunkData->reserve(count);
    return packet;
}

void appendEntry(SubChunkPacket& packet, ports::SubChunkRequestOffset off, ports::SubChunkEntryData const& data) {
    SubChunkPacket::SubChunkPosOffset offset{};
    offset.mX   = off.dx;
    offset.mY   = off.dy;
    offset.mZ   = off.dz;
    auto& entry = packet.mSubChunkData->emplace_back(offset, static_cast<SubChunkResult>(data.result));
    setOptional(*entry.mSerializedSubChunk, data.serializedSubChunk);
    [](auto& e, auto const& blob) {
        if constexpr (requires { e.mBlobId->reset(); }) *e.mBlobId = blob;
        else e.mBlobId = blob.value_or(0);
    }(entry, data.blobId);
    auto& maps                = *entry.mHeightMapData;
    maps.mHeightMapType       = static_cast<MapType>(data.heightMapType);
    maps.mRenderHeightMapType = static_cast<MapType>(data.renderHeightMapType);
    auto toNative             = [](std::optional<FlatMap> const& map) -> std::optional<NativeMap> {
        if (map) return std::bit_cast<NativeMap>(*map);
        return std::nullopt;
    };
    setOptional(*maps.mSubchunkHeightMap, toNative(data.heightMapData));
    setOptional(*maps.mSubchunkRenderHeightMap, toNative(data.renderHeightMapData));
}

} // namespace

std::optional<ports::StartGameIdentity>
WindowsNativePacketCodec::parseStartGameIdentity(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<StartGamePacket>(MinecraftPacketIds::StartGame, payload);
        if (!packet) return std::nullopt;
        return ports::StartGameIdentity{
            packet->mEntityId->rawID,
            packet->mRuntimeId->rawID,
            static_cast<int32_t>(packet->mEntityGameType),
            packet->mPos->x,
            packet->mPos->y,
            packet->mPos->z,
            packet->mRot->x,
            packet->mRot->y
        };
    } catch (...) {
        return std::nullopt;
    }
}

bool WindowsNativePacketCodec::parseStartGameEnvironment(
    std::string_view                   payload,
    ports::StartGameEnvironmentValues& out
) const noexcept {
    try {
        auto packet = readPacket<StartGamePacket>(MinecraftPacketIds::StartGame, payload);
        if (!packet) return false;
        auto const& settings  = *packet->mSettings;
        auto        values    = out;
        auto const  cycle     = settings.mDaylightCycle;
        values.daylightLocked = cycle == DaylightCycle::AlwaysDay || cycle == DaylightCycle::LockTime;
        auto rule             = [&](GameRules::GameRulesIndex id) {
            return settings.mGameRules->getBool(GameRuleId{static_cast<int>(id)}, true);
        };
        if (!values.daylightLocked) values.gameRuleDoDaylightCycle = rule(GameRules::GameRulesIndex::DoDaylightCycle);
        values.gameRuleDoWeatherCycle = rule(GameRules::GameRulesIndex::DoWeatherCycle);
        values.rainLevel              = settings.mRainLevel;
        values.lightningLevel         = settings.mLightningLevel;
        values.randomSeed             = static_cast<int64_t>(settings.mSeed->mValue);
        out                           = values;
        return true;
    } catch (...) {
        return false;
    }
}

std::optional<ports::AddPlayerHeader>
WindowsNativePacketCodec::parseAddPlayerHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<AddPlayerPacket>(MinecraftPacketIds::AddPlayer, payload);
        if (!packet) return std::nullopt;
        return ports::AddPlayerHeader{
            std::bit_cast<UuidBytes>(*packet->mUuid),
            *packet->mName,
            packet->mRuntimeId->rawID,
            packet->mPos->x,
            packet->mPos->y,
            packet->mPos->z,
            packet->mRot->x,
            packet->mRot->y,
            packet->mYHeadRot
        };
    } catch (...) {
        return std::nullopt;
    }
}

std::string WindowsNativePacketCodec::encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const& spec) const {
    auto packet = makePacket<AddPlayerPacket>(MinecraftPacketIds::AddPlayer);
    if (!packet) return {};
    packet->mUuid           = std::bit_cast<mce::UUID>(spec.uuid);
    packet->mName           = spec.name;
    packet->mRuntimeId      = ActorRuntimeID{spec.runtimeId};
    packet->mPos            = Vec3{spec.x, spec.y, spec.z};
    packet->mRot            = Vec2{spec.pitch, spec.yaw};
    packet->mYHeadRot       = spec.headYaw;
    packet->mPlayerGameType = static_cast<GameType>(spec.gameType);
    [](auto& p, ActorUniqueID id) {
        if constexpr (requires { p.mAbilitiesData; }) p.mAbilitiesData->mTargetPlayer = id;
        else p.mEntityId = id;
    }(*packet, ActorUniqueID{spec.uniqueId});
    return writePacket(*packet);
}

std::vector<ports::PlayerListEntrySummary>
WindowsNativePacketCodec::parsePlayerListEntries(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<PlayerListPacket>(MinecraftPacketIds::PlayerList, payload);
        if (!packet) return {};
        std::vector<ports::PlayerListEntrySummary> entries;
        entries.reserve(packet->mEntries->size());
        visitPlayerList(
            *packet,
            [&](auto const& item) {
                entries.push_back({std::bit_cast<UuidBytes>(*item.mUUID), item.mId->rawID, *item.mName, false});
            },
            [&](auto const& item) { entries.push_back({std::bit_cast<UuidBytes>(*item.mUUID), 0, {}, true}); }
        );
        return entries;
    } catch (...) {
        return {};
    }
}

std::optional<std::string> WindowsNativePacketCodec::remapLocalPlayerPacket(
    uint16_t                           packetId,
    std::string_view                   payload,
    ports::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>            serializationMode
) const try {
    if (!spec.sourceUniqueId && !spec.sourceUuid) return std::nullopt;
    auto const targetUuid  = std::bit_cast<mce::UUID>(spec.targetUuid);
    auto       matchesUuid = [&](auto const& item) {
        return spec.sourceUuid && std::bit_cast<UuidBytes>(*item.mUUID) == *spec.sourceUuid;
    };
    if (packetId == core::protocol::PacketIds::PlayerSkin) {
        if (!spec.sourceUuid) return std::nullopt;
        auto packet = readPacket<PlayerSkinPacket>(MinecraftPacketIds::PlayerSkin, payload, serializationMode);
        if (!packet || !matchesUuid(*packet)) return std::nullopt;
        packet->mUUID = targetUuid;
        return writePacket(*packet);
    }
    if (packetId != core::protocol::PacketIds::PlayerList) return std::nullopt;
    auto packet = readPacket<PlayerListPacket>(MinecraftPacketIds::PlayerList, payload, serializationMode);
    if (!packet) return std::nullopt;
    bool matched = false;
    visitPlayerList(
        *packet,
        [&](auto& item) {
            if ((!spec.sourceUniqueId || item.mId->rawID != *spec.sourceUniqueId) && !matchesUuid(item)) return;
            item.mUUID = targetUuid;
            item.mId   = ActorUniqueID{spec.targetUniqueId};
            item.mXUID->clear();
            item.mPlatformOnlineId->clear();
            matched = true;
        },
        [&](auto& item) {
            if (!matchesUuid(item)) return;
            item.mUUID = targetUuid;
            matched    = true;
        }
    );
    if (!matched) return std::nullopt;
    return writePacket(*packet);
} catch (...) {
    return std::nullopt;
}

std::optional<std::string> WindowsNativePacketCodec::setPlayerSkinTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const try {
    auto packet = readPacket<PlayerSkinPacket>(MinecraftPacketIds::PlayerSkin, payload, serializationMode);
    if (!packet || !packet->mSkin->mSkinImpl) return std::nullopt;
    auto&      flag   = packet->mSkin->mSkinImpl->mObject.mIsTrustedSkin;
    auto const target = trusted ? TrustedSkinFlag::True : TrustedSkinFlag::False;
    if (flag == target) return std::nullopt;
    flag = target;
    return writePacket(*packet);
} catch (...) {
    return std::nullopt;
}

std::string WindowsNativePacketCodec::encodeMovePlayer(ports::MovePlayerSpec const& spec) const {
    auto packet = makePacket<MovePlayerPacket>(MinecraftPacketIds::MovePlayer);
    if (!packet) return {};
    packet->mPlayerID     = ActorRuntimeID{spec.runtimeId};
    packet->mPos          = Vec3{spec.x, spec.y, spec.z};
    packet->mRot          = Vec2{spec.pitch, spec.yaw};
    packet->mYHeadRot     = spec.headYaw;
    packet->mOnGround     = spec.onGround;
    packet->mTick->mValue = spec.tick;
    setTeleport(*packet, spec.teleport);
    return writePacket(*packet);
}

std::string WindowsNativePacketCodec::encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const& spec) const {
    auto packet = makePacket<MoveActorAbsolutePacket>(MinecraftPacketIds::MoveAbsoluteActor);
    if (!packet) return {};
    auto& move         = *packet->mMoveData;
    move.mRuntimeId    = ActorRuntimeID{spec.runtimeId};
    move.mHeader->mRaw = static_cast<uchar>((spec.onGround ? 1 : 0) | (spec.teleport ? 2 : 0));
    move.mPos          = Vec3{spec.x, spec.y, spec.z};
    move.mRotX         = rotationByte(spec.pitch);
    move.mRotY         = rotationByte(spec.yaw);
    move.mRotYHead     = rotationByte(spec.headYaw);
    move.mRotYBody     = move.mRotY;
    return writePacket(*packet);
}

bool WindowsNativePacketCodec::parseSubChunkPacketEntries(
    std::string_view                       payload,
    std::vector<ports::SubChunkEntryData>& out
) const {
    auto packet = readPacket<SubChunkPacket>(MinecraftPacketIds::SubChunkPacket, payload);
    if (!packet) return false;
    auto const dimension = game::compat::dimensionIdValue(*packet->mDimensionType);
    out.reserve(out.size() + packet->mSubChunkData->size());
    for (auto const& entry : *packet->mSubChunkData) {
        auto const& offset = *entry.mSubChunkPosOffset;
        auto        data   = readEntry(entry, packet->mCacheEnabled);
        data.coord         = absoluteCoord(dimension, *packet->mCenterPos, {offset.mX, offset.mY, offset.mZ});
        out.push_back(std::move(data));
    }
    return true;
}

std::optional<ports::DecodedSubChunkRequest>
WindowsNativePacketCodec::decodeSubChunkRequestPacket(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<SubChunkRequestPacket>(MinecraftPacketIds::SubChunkRequestPacket, payload);
        if (!packet) return std::nullopt;
        ports::DecodedSubChunkRequest request;
        request.dimension = game::compat::dimensionIdValue(*packet->mDimensionType);
        request.centerX   = packet->mCenterPos->x;
        request.centerY   = packet->mCenterPos->y;
        request.centerZ   = packet->mCenterPos->z;
        request.offsets.reserve(packet->mSubChunkPosOffsets->size());
        for (auto const& offset : *packet->mSubChunkPosOffsets) {
            request.offsets.push_back({offset.mX, offset.mY, offset.mZ});
        }
        return request;
    } catch (...) {
        return std::nullopt;
    }
}

std::string WindowsNativePacketCodec::encodeSubChunkResponsePacket(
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
    SubChunkPos const center{centerX, centerY, centerZ};
    auto              packet = makeSubChunks(dimension, center, offsets.size());
    if (!packet) return {};
    ports::SubChunkEntryData allAir;
    allAir.result       = static_cast<uint8_t>(SubChunkResult::SuccessAllAir);
    std::size_t matched = 0;
    for (auto const& offset : offsets) {
        auto const it = index.find(absoluteCoord(dimension, center, offset));
        if (it == index.end()) {
            appendEntry(*packet, offset, allAir);
        } else {
            appendEntry(*packet, offset, it->second);
            ++matched;
        }
    }
    auto payload = writePacket(*packet);
    if (outMatchedCount) *outMatchedCount = matched;
    if (outAllAirCount) *outAllAirCount = offsets.size() - matched;
    return payload;
}

ports::EncodedPersistentChunkPackets
WindowsNativePacketCodec::encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const {
    auto level = makePacket<LevelChunkPacket>(MinecraftPacketIds::FullChunkData);
    if (!level) return {};
    level->mPos            = ChunkPos{col.chunkX, col.chunkZ};
    level->mDimensionId    = game::compat::makeDimensionType(col.dimensionId);
    level->mSubChunksCount = 0;
    [](auto& p) {
        if constexpr (requires { p.mClientNeedsToRequestSubchunks; }) p.mClientNeedsToRequestSubchunks = true;
    }(*level);
    level->mClientRequestSubChunkLimit = -1;
    level->mCacheEnabled               = false;
    level->mCacheMetadata->clear();
    level->mSerializedChunk = col.biomesAndBorders;
    ports::EncodedPersistentChunkPackets packets;
    packets.levelChunkPayload = writePacket(*level);
    if (col.subChunks.empty()) return packets;

    SubChunkPos const center{col.chunkX, col.minimumSubChunkY, col.chunkZ};
    auto              sub = makeSubChunks(col.dimensionId, center, col.subChunks.size());
    if (!sub) return {};
    for (auto const& source : col.subChunks) {
        ports::SubChunkEntryData data;
        data.result = static_cast<uint8_t>(source.allAir ? SubChunkResult::SuccessAllAir : SubChunkResult::Success);
        if (!source.allAir || !source.serializedSubChunk.empty()) data.serializedSubChunk = source.serializedSubChunk;
        data.heightMapType = static_cast<uint8_t>(source.heightMapType);
        if (data.heightMapType == static_cast<uint8_t>(MapType::HasData)) {
            if (source.heightMapBytes.size() != sizeof(FlatMap)) return {};
            std::memcpy(data.heightMapData.emplace().data(), source.heightMapBytes.data(), sizeof(FlatMap));
        }
        appendEntry(*sub, {source.offsetX, source.offsetY, source.offsetZ}, data);
    }
    packets.subChunkPayload = writePacket(*sub);
    return packets;
}

std::optional<int32_t>
WindowsNativePacketCodec::extractPacketDimension(uint16_t packetId, std::string_view payload) const noexcept {
    try {
        if (packetId == static_cast<uint16_t>(MinecraftPacketIds::FullChunkData)) {
            auto packet = readPacket<LevelChunkPacket>(MinecraftPacketIds::FullChunkData, payload);
            if (packet) return game::compat::dimensionIdValue(*packet->mDimensionId);
        } else if (packetId == static_cast<uint16_t>(MinecraftPacketIds::SubChunkPacket)) {
            auto packet = readPacket<SubChunkPacket>(MinecraftPacketIds::SubChunkPacket, payload);
            if (packet) return game::compat::dimensionIdValue(*packet->mDimensionType);
        } else if (packetId == static_cast<uint16_t>(MinecraftPacketIds::ChangeDimension)) {
            auto packet = readPacket<ChangeDimensionPacket>(MinecraftPacketIds::ChangeDimension, payload);
            if (packet) return game::compat::dimensionIdValue(*packet->mDimensionId);
        }
        return std::nullopt;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::SetTimePacketView>
WindowsNativePacketCodec::parseSetTime(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<SetTimePacket>(MinecraftPacketIds::SetTime, payload);
        if (!packet) return std::nullopt;
        return ports::SetTimePacketView{packet->mTime};
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::LevelEventPacketView>
WindowsNativePacketCodec::parseLevelEvent(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<LevelEventPacket>(MinecraftPacketIds::LevelEvent, payload);
        if (!packet) return std::nullopt;
        auto const& pos = *packet->mPos;
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) return std::nullopt;
        return ports::LevelEventPacketView{packet->mEventId, pos.x, pos.y, pos.z, packet->mData};
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::GameRulesChangedPacketView>
WindowsNativePacketCodec::parseGameRulesChanged(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<GameRulesChangedPacket>(MinecraftPacketIds::GameRulesChanged, payload);
        if (!packet) return std::nullopt;
        auto const&                       rules = *packet->mRuleData->mRules;
        ports::GameRulesChangedPacketView view;
        view.rules.reserve(rules.size());
        for (auto const& rule : rules) {
            auto& entry    = view.rules.emplace_back();
            entry.name     = *rule.mName;
            entry.editable = rule.mCanBeModifiedByPlayer;
            entry.type     = static_cast<ports::GameRuleType>(rule.mType);
            switch (entry.type) {
            case ports::GameRuleType::Invalid: break;
            case ports::GameRuleType::Bool: entry.boolValue = std::get<bool>(*rule.mValue); break;
            case ports::GameRuleType::Int: entry.intBits = std::bit_cast<uint32_t>(std::get<int>(*rule.mValue)); break;
            case ports::GameRuleType::Float:
                entry.floatValue = std::get<float>(*rule.mValue);
                if (!std::isfinite(entry.floatValue)) return std::nullopt;
                break;
            default: return std::nullopt;
            }
        }
        return view;
    } catch (...) {
        return std::nullopt;
    }
}

std::string WindowsNativePacketCodec::encodeGameRulesChanged(std::span<ports::GameRuleEntry const> rules) const {
    auto packet = makePacket<GameRulesChangedPacket>(MinecraftPacketIds::GameRulesChanged);
    if (!packet) return {};
    auto& nativeRules = *packet->mRuleData->mRules;
    nativeRules.clear();
    nativeRules.reserve(rules.size());
    for (auto const& entry : rules) {
        if (entry.type > ports::GameRuleType::Float) continue;
        auto& rule = nativeRules.emplace_back(entry.name, entry.editable);
        rule.mType = static_cast<GameRule::Type>(entry.type);
        switch (entry.type) {
        case ports::GameRuleType::Invalid: *rule.mValue = ::cereal::NullType{}; break;
        case ports::GameRuleType::Bool: *rule.mValue = entry.boolValue; break;
        case ports::GameRuleType::Int: *rule.mValue = std::bit_cast<int>(entry.intBits); break;
        case ports::GameRuleType::Float: *rule.mValue = entry.floatValue; break;
        }
    }
    return writePacket(*packet);
}

std::optional<ports::AddActorHeader>
WindowsNativePacketCodec::parseAddActorHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<AddActorPacket>(MinecraftPacketIds::AddActor, payload);
        if (!packet) return std::nullopt;
        auto const& pos = *packet->mPos;
        auto const& rot = *packet->mRot;
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || !std::isfinite(rot.x)
            || !std::isfinite(rot.y) || !std::isfinite(packet->mYHeadRotation) || !std::isfinite(packet->mYBodyRotation)) {
            return std::nullopt;
        }
        return ports::AddActorHeader{
            packet->mEntityId->rawID,
            packet->mRuntimeId->rawID,
            actorTypeName(packet.get()),
            pos.x,
            pos.y,
            pos.z,
            rot.x,
            rot.y,
            packet->mYHeadRotation,
            packet->mYBodyRotation
        };
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<int64_t> WindowsNativePacketCodec::parseRemoveActorUniqueId(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<RemoveActorPacket>(MinecraftPacketIds::RemoveActor, payload);
        if (!packet) return std::nullopt;
        return packet->mEntityId->rawID;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::SetDisplayObjectiveHeader>
WindowsNativePacketCodec::parseSetDisplayObjectiveHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<SetDisplayObjectivePacket>(MinecraftPacketIds::SetDisplayObjective, payload);
        if (!packet) return std::nullopt;
        return ports::SetDisplayObjectiveHeader{*packet->mDisplaySlotName, *packet->mObjectiveName};
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<std::string> WindowsNativePacketCodec::parseRemoveObjectiveName(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<RemoveObjectivePacket>(MinecraftPacketIds::RemoveObjective, payload);
        if (!packet) return std::nullopt;
        return *packet->mObjectiveName;
    } catch (...) {
        return std::nullopt;
    }
}

std::string WindowsNativePacketCodec::encodeRemoveObjective(std::string_view objectiveName) const {
    auto packet = makePacket<RemoveObjectivePacket>(MinecraftPacketIds::RemoveObjective);
    if (!packet) return {};
    *packet->mObjectiveName = objectiveName;
    return writePacket(*packet);
}

std::optional<ports::ContainerOpenHeader>
WindowsNativePacketCodec::parseContainerOpenHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<ContainerOpenPacket>(MinecraftPacketIds::ContainerOpen, payload);
        if (!packet) return std::nullopt;
        return ports::ContainerOpenHeader{
            static_cast<int8_t>(packet->mContainerId),
            static_cast<int8_t>(packet->mType),
            packet->mPos->x,
            packet->mPos->y,
            packet->mPos->z,
            packet->mEntityUniqueID->rawID
        };
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::ContainerCloseHeader>
WindowsNativePacketCodec::parseContainerCloseHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<ContainerClosePacket>(MinecraftPacketIds::ContainerClose, payload);
        if (!packet) return std::nullopt;
        return ports::ContainerCloseHeader{
            static_cast<int8_t>(packet->mContainerId),
            static_cast<int8_t>(packet->mContainerType),
            packet->mServerInitiatedClose
        };
    } catch (...) {
        return std::nullopt;
    }
}

std::string WindowsNativePacketCodec::encodeContainerClose(
    int8_t containerId,
    int8_t containerType,
    bool   serverInitiatedClose
) const {
    auto packet = makePacket<ContainerClosePacket>(MinecraftPacketIds::ContainerClose);
    if (!packet) return {};
    packet->mContainerId          = static_cast<ContainerID>(containerId);
    packet->mContainerType        = static_cast<SharedTypes::Legacy::ContainerType>(containerType);
    packet->mServerInitiatedClose = serverInitiatedClose;
    return writePacket(*packet);
}

std::optional<ports::UpdateTradeHeader>
WindowsNativePacketCodec::parseUpdateTradeHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<UpdateTradePacket>(MinecraftPacketIds::UpdateTrade, payload);
        if (!packet) return std::nullopt;
        return ports::UpdateTradeHeader{
            static_cast<int8_t>(packet->mContainerId),
            static_cast<int8_t>(packet->mType),
            packet->mSize,
            packet->mTraderTier,
            packet->mEntityUniqueID->rawID,
            packet->mLastTradingPlayer->rawID
        };
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::UpdateEquipHeader>
WindowsNativePacketCodec::parseUpdateEquipHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<UpdateEquipPacket>(MinecraftPacketIds::UpdateEquip, payload);
        if (!packet) return std::nullopt;
        return ports::UpdateEquipHeader{
            static_cast<int8_t>(packet->mContainerId),
            static_cast<int8_t>(packet->mType),
            packet->mSize,
            packet->mEntityUniqueID->rawID
        };
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<ports::ChangeDimensionTarget>
WindowsNativePacketCodec::parseChangeDimension(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<ChangeDimensionPacket>(MinecraftPacketIds::ChangeDimension, payload);
        if (!packet) return std::nullopt;
        auto const& pos    = *packet->mPos;
        bool const  finite = std::isfinite(pos.x) && std::isfinite(pos.y) && std::isfinite(pos.z);
        return ports::ChangeDimensionTarget{
            game::compat::dimensionIdValue(*packet->mDimensionId),
            finite ? pos.x : 0.0f,
            finite ? pos.y : 0.0f,
            finite ? pos.z : 0.0f,
            finite
        };
    } catch (...) {
        return std::nullopt;
    }
}

} // namespace playback::platform::windows

#endif
