#if defined(_WIN32)

#include "playback/platform/windows/WindowsNativePacketCodec.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/platform/windows/game/compat/DimensionCompat.h"

#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ActorEventPacket.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/AnimateEntityPacket.h"
#include "mc/network/packet/AnimatePacket.h"
#include "mc/network/packet/BossEventPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ContainerClosePacket.h"
#include "mc/network/packet/ContainerOpenPacket.h"
#include "mc/network/packet/EmoteListPacket.h"
#include "mc/network/packet/EmotePacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEffectPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/MotionPredictionHintsPacket.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/network/packet/MovePlayerPacket.h"
#include "mc/network/packet/MovementEffectPacket.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerLocationPacket.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/PlayerUpdateEntityOverridesPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/RespawnPacket.h"
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
#include "mc/network/packet/SetScorePacketPayload.h"
#else
#include "mc/network/packet/ScorePacketInfo.h"
#endif
#include "mc/network/packet/ScoreboardIdentityPacketInfo.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetActorMotionPacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetScorePacket.h"
#include "mc/network/packet/SetScoreboardIdentityPacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/SpawnParticleEffectPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/SubChunkRequestPacket.h"
#include "mc/network/packet/TakeItemActorPacket.h"
#include "mc/network/packet/UpdateAbilitiesPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdateEquipPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/network/packet/UpdateTradePacket.h"
#include "mc/world/actor/ActorLink.h"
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

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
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

static_assert(static_cast<uint8_t>(SubChunkResult::Success) == 1u);
static_assert(static_cast<uint8_t>(SubChunkResult::SuccessAllAir) == 6u);
static_assert(static_cast<uint8_t>(SubChunkResult::Success) == ports::kSubChunkResultSuccess);
static_assert(static_cast<uint8_t>(SubChunkResult::SuccessAllAir) == ports::kSubChunkResultSuccessAllAir);

bool isValidSerializationMode(std::optional<uint32_t> mode) noexcept { return !mode.has_value() || *mode <= 2u; }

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
bool visitPlayerList(List& list, Add add, Remove remove) {
    if constexpr (requires { list.mAction; }) {
        if (list.mAction != PlayerListPacketType::Add && list.mAction != PlayerListPacketType::Remove) {
            return false;
        }
        for (auto& entry : *list.mEntries) {
            if (list.mAction == PlayerListPacketType::Add) add(entry);
            else remove(entry);
        }
        return true;
    } else {
        for (auto& entry : *list.mEntries) {
            if (entry.valueless_by_exception()) return false;
            std::visit(
                [&](auto& item) {
                    if constexpr (requires { item.mId; }) add(item);
                    else remove(item);
                },
                entry
            );
        }
        return true;
    }
}

using RemapSpec = ports::LocalPlayerRemapSpec;
namespace ids   = core::protocol::PacketIds;

bool remapUnique(ActorUniqueID& id, RemapSpec const& spec) {
    return core::recording::remapUniqueIdIfMatches(id.rawID, spec);
}

bool remapRuntime(ActorRuntimeID& id, RemapSpec const& spec) {
    return core::recording::remapRuntimeIdIfMatches(id.rawID, spec);
}

bool remapUuid(mce::UUID& uuid, RemapSpec const& spec) {
    auto bytes = std::bit_cast<UuidBytes>(uuid);
    if (!core::recording::remapUuidIfMatches(bytes, spec)) return false;
    uuid = std::bit_cast<mce::UUID>(bytes);
    return true;
}

bool remapLink(ActorLink& link, RemapSpec const& spec) {
    bool matched  = remapUnique(link.A, spec);
    matched      |= remapUnique(link.B, spec);
    return matched;
}

template <class T>
bool remapLinks(T& pkt, RemapSpec const& spec) {
    bool matched = false;
    for (auto& link : *pkt.mLinks) matched |= remapLink(link, spec);
    return matched;
}

template <class T>
bool remapAddPlayer(T& pkt, RemapSpec const& spec) {
    bool const linksMatched = remapLinks(pkt, spec);
    auto&      uniqueId     = [&]() -> ActorUniqueID& {
        if constexpr (requires { pkt.mEntityId; }) return *pkt.mEntityId;
        else return *pkt.mAbilitiesData->mTargetPlayer;
    }();
    auto const uuid = std::bit_cast<UuidBytes>(*pkt.mUuid);
    if (!core::recording::matchesLocalPlayerIdentity(uniqueId.rawID, pkt.mRuntimeId->rawID, uuid, spec)) {
        return linksMatched;
    }
    uniqueId.rawID        = spec.targetUniqueId;
    pkt.mRuntimeId->rawID = spec.targetRuntimeId;
    pkt.mUuid             = std::bit_cast<mce::UUID>(spec.targetUuid);
    core::recording::scrubPrivacyString(*pkt.mPlatformOnlineId);
    core::recording::scrubPrivacyString(*pkt.mDeviceId);
    return true;
}

bool remapStartGame(StartGamePacket& pkt, RemapSpec const& spec) {
    bool matched  = remapUnique(pkt.mEntityId, spec);
    matched      |= remapRuntime(pkt.mRuntimeId, spec);
    return matched;
}

ports::LocalPlayerRemapStatus remapPlayerList(PlayerListPacket& pkt, RemapSpec const& spec) {
    bool       matched        = false;
    bool       sawRemoveEntry = false;
    bool const visited        = visitPlayerList(
        pkt,
        [&](auto& item) {
            auto const uuid = std::bit_cast<UuidBytes>(*item.mUUID);
            if (!core::recording::matchesLocalPlayerIdentity(item.mId->rawID, std::nullopt, uuid, spec)) return;
            item.mId->rawID = spec.targetUniqueId;
            item.mUUID      = std::bit_cast<mce::UUID>(spec.targetUuid);
            core::recording::scrubPrivacyString(*item.mXUID);
            core::recording::scrubPrivacyString(*item.mPlatformOnlineId);
            matched = true;
        },
        [&](auto& item) {
            sawRemoveEntry  = true;
            matched        |= remapUuid(*item.mUUID, spec);
        }
    );
    if (!visited) return ports::LocalPlayerRemapStatus::Failed;
    if (sawRemoveEntry && !spec.sourceUuid.has_value()) {
        return ports::LocalPlayerRemapStatus::SourceUnresolved;
    }
    return matched ? ports::LocalPlayerRemapStatus::Remapped : ports::LocalPlayerRemapStatus::NotMatched;
}

bool remapUpdateTrade(UpdateTradePacket& pkt, RemapSpec const& spec) {
    bool matched  = remapUnique(pkt.mEntityUniqueID, spec);
    matched      |= remapUnique(pkt.mLastTradingPlayer, spec);
    return matched;
}

bool remapScores(SetScorePacket& pkt, RemapSpec const& spec) {
    bool matched = false;
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
    for (auto& info : *pkt.mScoreInfo) {
        if (auto* player = std::get_if<ChangePlayerScore>(&info)) {
            matched |= core::recording::remapUniqueIdIfMatches(player->mPlayerId->mActorUniqueId, spec);
        } else if (auto* entity = std::get_if<ChangeEntityScore>(&info)) {
            matched |= remapUnique(entity->mEntityId, spec);
        }
    }
#else
    if (pkt.mType != ScorePacketType::Change) return false;
    for (auto& info : *pkt.mScoreInfo) {
        if (info.mIdentityType == IdentityDefinition::Type::Player) {
            matched |= core::recording::remapUniqueIdIfMatches(info.mPlayerId->mActorUniqueId, spec);
        } else if (info.mIdentityType == IdentityDefinition::Type::Entity) {
            matched |= remapUnique(info.mEntityId, spec);
        }
    }
#endif
    return matched;
}

template <class T>
bool remapScoreboardIdentity(T& pkt, RemapSpec const& spec) {
    if (pkt.mType != ScoreboardIdentityPacketType::Update) return false;
    bool matched = false;
    for (auto& entry : *pkt.mIdentityInfo) {
        if constexpr (requires { entry.mPlayerId->mActorUniqueId; }) {
            matched |= core::recording::remapUniqueIdIfMatches(entry.mPlayerId->mActorUniqueId, spec);
        } else {
            auto& playerId = *entry.mPlayerId;
            if (playerId) matched |= core::recording::remapUniqueIdIfMatches(*playerId, spec);
        }
    }
    return matched;
}

bool remapTakeItem(TakeItemActorPacket& pkt, RemapSpec const& spec) {
    bool matched  = remapRuntime(pkt.mItemId, spec);
    matched      |= remapRuntime(pkt.mActorId, spec);
    return matched;
}

bool remapAnimation(AnimateEntityPacket& pkt, RemapSpec const& spec) {
    bool matched = false;
    for (auto& id : *pkt.mRuntimeIds) matched |= remapRuntime(id, spec);
    return matched;
}

bool remapEmote(EmotePacket& pkt, RemapSpec const& spec) {
    if (!remapRuntime(pkt.mRuntimeId, spec)) return false;
    core::recording::scrubPrivacyString(*pkt.mXuid);
    core::recording::scrubPrivacyString(*pkt.mPlatformId);
    return true;
}

template <class T>
bool remapRuntimeField(T& pkt, RemapSpec const& spec) {
    return remapRuntime(pkt.mRuntimeId, spec);
}

template <class T, auto Field>
bool remapUniqueField(T& pkt, RemapSpec const& spec) {
    return remapUnique(pkt.*Field, spec);
}

bool remapActorData(SetActorDataPacket& pkt, RemapSpec const& spec) { return remapRuntime(pkt.mId, spec); }
bool remapActorLink(SetActorLinkPacket& pkt, RemapSpec const& spec) { return remapLink(*pkt.mLink, spec); }
bool remapSkin(PlayerSkinPacket& pkt, RemapSpec const& spec) { return remapUuid(*pkt.mUUID, spec); }
bool remapAbilities(UpdateAbilitiesPacket& pkt, RemapSpec const& spec) {
    return remapUnique(*pkt.mData->mTargetPlayer, spec);
}

using RemapHandler =
    ports::LocalPlayerRemapResult (*)(MinecraftPacketIds, std::string_view, RemapSpec const&, std::optional<uint32_t>);

template <class T, auto Remap = remapRuntimeField<T>>
ports::LocalPlayerRemapResult remapPacket(
    MinecraftPacketIds      id,
    std::string_view        payload,
    RemapSpec const&        spec,
    std::optional<uint32_t> serializationMode
) {
    auto packet = readPacket<T>(id, payload, serializationMode);
    if (!packet) return {ports::LocalPlayerRemapStatus::Failed, {}};
    if constexpr (std::is_same_v<decltype(Remap(*packet, spec)), ports::LocalPlayerRemapStatus>) {
        auto const status = Remap(*packet, spec);
        if (status != ports::LocalPlayerRemapStatus::Remapped) return {status, {}};
    } else {
        if (!Remap(*packet, spec)) return {ports::LocalPlayerRemapStatus::NotMatched, {}};
    }
    auto written = writePacket(*packet);
    if (written.empty()) return {ports::LocalPlayerRemapStatus::Failed, {}};
    return {ports::LocalPlayerRemapStatus::Remapped, std::move(written)};
}

template <class T, auto Field>
constexpr RemapHandler uniquePacket = remapPacket<T, remapUniqueField<T, Field>>;

struct RemapEntry {
    uint16_t     packetId;
    RemapHandler fn;
};

constexpr RemapEntry kRemapHandlers[] = {
    {ids::StartGame, remapPacket<StartGamePacket, remapStartGame>},
    {ids::AddPlayer, remapPacket<AddPlayerPacket, remapAddPlayer<AddPlayerPacket>>},
    {ids::AddActor, remapPacket<AddActorPacket, remapLinks<AddActorPacket>>},
    {ids::RemoveActor, uniquePacket<RemoveActorPacket, &RemoveActorPacket::mEntityId>},
    {ids::TakeItemActor, remapPacket<TakeItemActorPacket, remapTakeItem>},
    {ids::ActorEvent, remapPacket<ActorEventPacket>},
    {ids::MobEffect, remapPacket<MobEffectPacket>},
    {ids::UpdateAttributes, remapPacket<UpdateAttributesPacket>},
    {ids::PlayerEquipment, remapPacket<MobEquipmentPacket>},
    {ids::MobArmorEquipment, remapPacket<MobArmorEquipmentPacket>},
    {ids::PlayerAction, remapPacket<PlayerActionPacket>},
    {ids::SetActorData, remapPacket<SetActorDataPacket, remapActorData>},
    {ids::SetActorMotion, remapPacket<SetActorMotionPacket>},
    {ids::SetActorLink, remapPacket<SetActorLinkPacket, remapActorLink>},
    {ids::Animate, remapPacket<AnimatePacket>},
    {ids::Respawn, remapPacket<RespawnPacket>},
    {ids::PlayerList, remapPacket<PlayerListPacket, remapPlayerList>},
    {ids::BossEvent, uniquePacket<BossEventPacket, &BossEventPacket::mBossID>},
    {ids::UpdateTrade, remapPacket<UpdateTradePacket, remapUpdateTrade>},
    {ids::PlayerSkin, remapPacket<PlayerSkinPacket, remapSkin>},
    {ids::SetScore, remapPacket<SetScorePacket, remapScores>},
    {ids::SetScoreboardIdentity,
     remapPacket<SetScoreboardIdentityPacket, remapScoreboardIdentity<SetScoreboardIdentityPacket>>},
    {ids::SpawnParticleEffect, uniquePacket<SpawnParticleEffectPacket, &SpawnParticleEffectPacket::mActorId>},
    {ids::LevelSoundEvent, uniquePacket<LevelSoundEventPacket, &LevelSoundEventPacket::mActor>},
    {ids::Emote, remapPacket<EmotePacket, remapEmote>},
    {ids::UpdatePlayerGameType, uniquePacket<UpdatePlayerGameTypePacket, &UpdatePlayerGameTypePacket::mTargetPlayer>},
    {ids::EmoteList, remapPacket<EmoteListPacket>},
    {ids::MotionPredictionHints, remapPacket<MotionPredictionHintsPacket>},
    {ids::TriggerAnimation, remapPacket<AnimateEntityPacket, remapAnimation>},
    {ids::UpdateAbilitiesPacket, remapPacket<UpdateAbilitiesPacket, remapAbilities>},
    {ids::MovementEffect, remapPacket<MovementEffectPacket>},
    {ids::PlayerUpdateEntityOverridesPacket,
     uniquePacket<PlayerUpdateEntityOverridesPacket, &PlayerUpdateEntityOverridesPacket::mId>},
    {ids::PlayerLocation, uniquePacket<PlayerLocationPacket, &PlayerLocationPacket::mId>},
};

static_assert(std::size(kRemapHandlers) == core::recording::kLocalPlayerRemapPackets.size());
static_assert(
    [] {
        for (std::size_t i = 0; i < std::size(kRemapHandlers); ++i) {
            auto const& entry = kRemapHandlers[i];
            if (!entry.fn || entry.packetId != core::recording::kLocalPlayerRemapPackets[i].packetId) return false;
        }
        return true;
    }(),
    "Every local player remap policy must have a Windows handler in packet ID order"
);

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

bool trustNativeSkin(SerializedSkinRef& skinRef, bool trusted) {
    if (!skinRef.mSkinImpl) return false;
    auto&      skin   = skinRef.mSkinImpl->mObject;
    auto const target = trusted ? TrustedSkinFlag::True : TrustedSkinFlag::False;
    if (skin.mIsTrustedSkin == target && !(trusted && skin.mIsPrimaryUser)) return false;
    skin.mIsTrustedSkin = target;
    if (trusted) skin.mIsPrimaryUser = false;
    return true;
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

std::string WindowsNativePacketCodec::encodeMinimalAddPlayer(ports::MinimalAddPlayerSpec const& spec) const try {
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
} catch (...) {
    return {};
}

bool WindowsNativePacketCodec::parsePlayerListEntries(
    std::string_view                            payload,
    std::vector<ports::PlayerListEntrySummary>& out
) const noexcept {
    try {
        auto packet = readPacket<PlayerListPacket>(MinecraftPacketIds::PlayerList, payload);
        if (!packet) return false;
        std::vector<ports::PlayerListEntrySummary> entries;
        entries.reserve(packet->mEntries->size());
        bool const visited = visitPlayerList(
            *packet,
            [&](auto const& item) {
                entries.push_back({std::bit_cast<UuidBytes>(*item.mUUID), item.mId->rawID, *item.mName, false});
            },
            [&](auto const& item) { entries.push_back({std::bit_cast<UuidBytes>(*item.mUUID), 0, {}, true}); }
        );
        if (!visited) return false;
        out = std::move(entries);
        return true;
    } catch (...) {
        return false;
    }
}

ports::LocalPlayerRemapResult WindowsNativePacketCodec::remapLocalPlayerPacket(
    uint16_t                           packetId,
    std::string_view                   payload,
    ports::LocalPlayerRemapSpec const& spec,
    std::optional<uint32_t>            serializationMode
) const try {
    auto const precondition = core::recording::classifyLocalPlayerRemapPrecondition(packetId, spec);
    if (precondition != ports::LocalPlayerRemapStatus::NotMatched) {
        return {precondition, {}};
    }
    if (!isValidSerializationMode(serializationMode)) {
        return {ports::LocalPlayerRemapStatus::Unsupported, {}};
    }
    for (auto const& entry : kRemapHandlers) {
        if (entry.packetId == packetId) {
            return entry.fn(static_cast<MinecraftPacketIds>(packetId), payload, spec, serializationMode);
        }
    }
    return {ports::LocalPlayerRemapStatus::Failed, {}};
} catch (...) {
    return {ports::LocalPlayerRemapStatus::Failed, {}};
}

ports::PacketTransformResult WindowsNativePacketCodec::setPlayerSkinTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const try {
    if (!isValidSerializationMode(serializationMode)) {
        return {ports::PacketTransformStatus::Unsupported, {}};
    }
    auto packet = readPacket<PlayerSkinPacket>(MinecraftPacketIds::PlayerSkin, payload, serializationMode);
    if (!packet) return {ports::PacketTransformStatus::Invalid, {}};
    if (!trustNativeSkin(*packet->mSkin, trusted)) return {ports::PacketTransformStatus::Unchanged, {}};
    auto written = writePacket(*packet);
    if (written.empty()) return {ports::PacketTransformStatus::Invalid, {}};
    return {ports::PacketTransformStatus::Changed, std::move(written)};
} catch (...) {
    return {ports::PacketTransformStatus::Invalid, {}};
}

ports::PacketTransformResult WindowsNativePacketCodec::setPlayerListSkinsTrusted(
    std::string_view        payload,
    bool                    trusted,
    std::optional<uint32_t> serializationMode
) const try {
    if (!isValidSerializationMode(serializationMode)) {
        return {ports::PacketTransformStatus::Unsupported, {}};
    }
    auto packet = readPacket<PlayerListPacket>(MinecraftPacketIds::PlayerList, payload, serializationMode);
    if (!packet) return {ports::PacketTransformStatus::Invalid, {}};
    bool       changed = false;
    bool const visited =
        visitPlayerList(*packet, [&](auto& item) { changed |= trustNativeSkin(*item.mSkin, trusted); }, [](auto&) {});
    if (!visited) return {ports::PacketTransformStatus::Invalid, {}};
    if (!changed) return {ports::PacketTransformStatus::Unchanged, {}};
    auto written = writePacket(*packet);
    if (written.empty()) return {ports::PacketTransformStatus::Invalid, {}};
    return {ports::PacketTransformStatus::Changed, std::move(written)};
} catch (...) {
    return {ports::PacketTransformStatus::Invalid, {}};
}

std::string WindowsNativePacketCodec::encodeMovePlayer(ports::MovePlayerSpec const& spec) const try {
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
} catch (...) {
    return {};
}

std::string WindowsNativePacketCodec::encodeMoveAbsoluteActor(ports::MoveAbsoluteActorSpec const& spec) const try {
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
} catch (...) {
    return {};
}

std::optional<ports::LevelChunkHeader>
WindowsNativePacketCodec::parseLevelChunkHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<LevelChunkPacket>(MinecraftPacketIds::FullChunkData, payload);
        if (!packet) return std::nullopt;
        auto const& pos         = *packet->mPos;
        bool const  requestMode = [](auto const& pkt) {
            if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
                return static_cast<bool>(pkt.mClientNeedsToRequestSubchunks);
            } else {
                return pkt.mClientRequestSubChunkLimit->has_value();
            }
        }(*packet);
        return ports::LevelChunkHeader{
            game::compat::dimensionIdValue(*packet->mDimensionId),
            pos.x,
            pos.z,
            static_cast<bool>(packet->mCacheEnabled),
            requestMode
        };
    } catch (...) {
        return std::nullopt;
    }
}

bool WindowsNativePacketCodec::parseSubChunkPacket(std::string_view payload, ports::DecodedSubChunkPacket& out) const
    try {
    auto packet = readPacket<SubChunkPacket>(MinecraftPacketIds::SubChunkPacket, payload);
    if (!packet) return false;
    ports::DecodedSubChunkPacket decoded;
    decoded.dimension    = game::compat::dimensionIdValue(*packet->mDimensionType);
    decoded.centerX      = packet->mCenterPos->x;
    decoded.centerY      = packet->mCenterPos->y;
    decoded.centerZ      = packet->mCenterPos->z;
    decoded.cacheEnabled = static_cast<bool>(packet->mCacheEnabled);
    decoded.entries.reserve(packet->mSubChunkData->size());
    for (auto const& entry : *packet->mSubChunkData) {
        auto const& offset = *entry.mSubChunkPosOffset;
        auto        data   = readEntry(entry, decoded.cacheEnabled);
        data.coord         = absoluteCoord(decoded.dimension, *packet->mCenterPos, {offset.mX, offset.mY, offset.mZ});
        decoded.entries.push_back(std::move(data));
    }
    out = std::move(decoded);
    return true;
} catch (...) {
    return false;
}

std::string WindowsNativePacketCodec::encodeSubChunkPacket(
    int32_t                                   dimension,
    int32_t                                   centerX,
    int32_t                                   centerY,
    int32_t                                   centerZ,
    std::span<ports::SubChunkEntryData const> entries
) const try {
    SubChunkPos const center{centerX, centerY, centerZ};
    auto              packet = makeSubChunks(dimension, center, entries.size());
    if (!packet) return {};
    for (auto const& entry : entries) {
        int64_t const dx = int64_t{entry.coord.x} - int64_t{centerX};
        int64_t const dy = int64_t{entry.coord.y} - int64_t{centerY};
        int64_t const dz = int64_t{entry.coord.z} - int64_t{centerZ};
        if (dx < -128 || dx > 127 || dy < -128 || dy > 127 || dz < -128 || dz > 127) return {};
        appendEntry(*packet, {static_cast<int8_t>(dx), static_cast<int8_t>(dy), static_cast<int8_t>(dz)}, entry);
    }
    auto written = writePacket(*packet);
    if (written.empty()) return {};
    return written;
} catch (...) {
    return {};
}

bool WindowsNativePacketCodec::parseSubChunkPacketEntries(
    std::string_view                       payload,
    std::vector<ports::SubChunkEntryData>& out
) const try {
    ports::DecodedSubChunkPacket decoded;
    if (!parseSubChunkPacket(payload, decoded)) return false;
    out.insert(
        out.end(),
        std::make_move_iterator(decoded.entries.begin()),
        std::make_move_iterator(decoded.entries.end())
    );
    return true;
} catch (...) {
    return false;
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
) const try {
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
} catch (...) {
    return {};
}

ports::EncodedPersistentChunkPackets
WindowsNativePacketCodec::encodePersistentChunkPackets(core::format::PersistentChunkColumn const& col) const try {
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
} catch (...) {
    return {};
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
            case ports::GameRuleType::Invalid:
                break;
            case ports::GameRuleType::Bool:
                entry.boolValue = std::get<bool>(*rule.mValue);
                break;
            case ports::GameRuleType::Int:
                entry.intBits = std::bit_cast<uint32_t>(std::get<int>(*rule.mValue));
                break;
            case ports::GameRuleType::Float:
                entry.floatValue = std::get<float>(*rule.mValue);
                if (!std::isfinite(entry.floatValue)) return std::nullopt;
                break;
            default:
                return std::nullopt;
            }
        }
        return view;
    } catch (...) {
        return std::nullopt;
    }
}

std::string WindowsNativePacketCodec::encodeGameRulesChanged(std::span<ports::GameRuleEntry const> rules) const try {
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
        case ports::GameRuleType::Invalid:
            *rule.mValue = ::cereal::NullType{};
            break;
        case ports::GameRuleType::Bool:
            *rule.mValue = entry.boolValue;
            break;
        case ports::GameRuleType::Int:
            *rule.mValue = std::bit_cast<int>(entry.intBits);
            break;
        case ports::GameRuleType::Float:
            *rule.mValue = entry.floatValue;
            break;
        }
    }
    return writePacket(*packet);
} catch (...) {
    return {};
}

std::optional<ports::ActorSpawnIds>
WindowsNativePacketCodec::parseActorSpawnIds(std::string_view payload) const noexcept {
    return ports::IPacketCodec::parseActorSpawnIds(payload);
}

std::optional<ports::AddActorHeader>
WindowsNativePacketCodec::parseAddActorHeader(std::string_view payload) const noexcept {
    try {
        auto packet = readPacket<AddActorPacket>(MinecraftPacketIds::AddActor, payload);
        if (!packet) return std::nullopt;
        auto const& pos = *packet->mPos;
        auto const& rot = *packet->mRot;
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || !std::isfinite(rot.x)
            || !std::isfinite(rot.y) || !std::isfinite(packet->mYHeadRotation)
            || !std::isfinite(packet->mYBodyRotation)) {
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

std::string WindowsNativePacketCodec::encodeRemoveActor(int64_t uniqueId) const try {
    auto packet = makePacket<RemoveActorPacket>(MinecraftPacketIds::RemoveActor);
    if (!packet) return {};
    packet->mEntityId->rawID = uniqueId;
    return writePacket(*packet);
} catch (...) {
    return {};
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

std::string WindowsNativePacketCodec::encodeRemoveObjective(std::string_view objectiveName) const try {
    auto packet = makePacket<RemoveObjectivePacket>(MinecraftPacketIds::RemoveObjective);
    if (!packet) return {};
    *packet->mObjectiveName = objectiveName;
    return writePacket(*packet);
} catch (...) {
    return {};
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
) const try {
    auto packet = makePacket<ContainerClosePacket>(MinecraftPacketIds::ContainerClose);
    if (!packet) return {};
    packet->mContainerId          = static_cast<ContainerID>(containerId);
    packet->mContainerType        = static_cast<SharedTypes::Legacy::ContainerType>(containerType);
    packet->mServerInitiatedClose = serverInitiatedClose;
    return writePacket(*packet);
} catch (...) {
    return {};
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
