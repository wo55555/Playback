#include "WorldInternal.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "mc/client/model/GeometryGroup.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/nbt/IntTag.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "mc/resources/MinEngineVersion.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/world/item/registry/ItemRegistryManager.h"
#include "mc/world/item/registry/ItemRegistryRef.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/components/BlockComponentDescription.h"
#include "mc/world/level/block/definition/BlockComponentGroupDescription.h"
#include "mc/world/level/block/definition/BlockDefinition.h"
#include "mc/world/level/block/definition/BlockDefinitionGroup.h"
#include "mc/world/level/block/definition/BlockDescription.h"
#include "mc/world/level/block/registry/BlockTypeRegistry.h"
#include <nlohmann/json.hpp>
#include <unordered_set>
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/CompoundTagVariant.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/ClientboundMapItemDataPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/ContainerID.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/PlayerSkinService.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/core/replay/ReplayScreenEffectPolicy.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/world/actor/player/Player.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/world/actor/Actor.h"
#include <bit>
#include "mc/platform/UUID.h"

namespace playback::game::world {
using namespace native;
using namespace internal;

namespace internal {
Packet encode(::Packet const& packet) {
    BinaryStream stream;
    packet.write(stream);
    return {static_cast<uint16_t>(packet.getId()), std::move(stream.mBuffer)};
}

std::shared_ptr<::Packet> decode(MinecraftPacketIds id, std::string_view bytes) {
    auto                 p = MinecraftPackets::createPacket(id);
    ReadOnlyBinaryStream in(bytes, false);
    if (!p || p->getId() != id || !p->read(in) || !in.ensureReadCompleted()) return {};
    return p;
}

std::shared_ptr<ReplayPackPackets const> activeReplayPackPackets(Context& c) {
    return c.replayLaunch.packPackets.load(std::memory_order_acquire);
}

bool hasRecordedItemRegistry(Context& c) {
    auto& launch = c.replayLaunch;
    std::lock_guard lock(launch.mutex);
    return launch.active && launch.recordedItemRegistry;
}

std::optional<PendingItemRegistry> claimPendingItemRegistry(Context& c) {
    auto& launch = c.replayLaunch;
    std::lock_guard lock(launch.mutex);
    if (!launch.active || launch.itemRegistryBytes.empty()) return std::nullopt;
    return PendingItemRegistry{launch.generation, std::exchange(launch.itemRegistryBytes, {})};
}

void restorePendingItemRegistry(Context& c, PendingItemRegistry pending) {
    auto& launch = c.replayLaunch;
    std::lock_guard lock(launch.mutex);
    if (launch.active && launch.generation == pending.generation && launch.itemRegistryBytes.empty())
        launch.itemRegistryBytes = std::move(pending.bytes);
}

std::shared_ptr<::ItemRegistryPacket> decodePendingItemRegistry(PendingItemRegistry const& pending) try {
    if (pending.bytes.empty()) return {};
    auto read = [&] {
        return std::static_pointer_cast<::ItemRegistryPacket>(
            decode(MinecraftPacketIds::ItemRegistryPacket, pending.bytes)
        );
    };
    if (!ItemRegistryManager::getItemRegistry().mWeakRegistry.expired()) return read();
    auto client = clientInstance();
    if (!client) return {};
    auto registry = client->getItemRegistry();
    if (registry.mWeakRegistry.expired()) return {};
    ItemRegistryManager::ScopedItemRegistry scope(registry.mWeakRegistry);
    return read();
} catch (...) {
    return {};
}

namespace {
auto blockPropertyName(auto const& prop) -> std::string const& {
    if constexpr (requires { prop.mName; prop.mTag; }) {
        return prop.mName.get();
    } else {
        return prop.first;
    }
}

auto blockPropertyTag(auto const& prop) -> CompoundTag const& {
    if constexpr (requires { prop.mName; prop.mTag; }) {
        return prop.mTag.get();
    } else {
        return prop.second;
    }
}

void preloadRecordedBlockGeometry(auto const& properties) {
    auto client = clientInstance();
    if (!client) return;
    auto geometry = client->getGeometryGroup();
    std::unordered_set<std::string> paths;
    auto collect = [&](auto const& self, CompoundTagVariant const& value) -> void {
        if (auto const* text = std::get_if<StringTag>(&value.mTagStorage)) {
            auto const& name = static_cast<std::string const&>(*text);
            auto const marker = name.find(".block.");
            if (!name.starts_with("geometry.") || marker == std::string::npos || marker <= 9) return;
            auto path = "models/blocks/" + name.substr(9, marker - 9) + '/' + name.substr(marker + 7);
            std::replace(path.begin(), path.end(), '.', '_');
            paths.insert(path + ".geometry.json");
        } else if (auto const* compound = std::get_if<CompoundTag>(&value.mTagStorage)) {
            for (auto const& [key, nested] : *compound) self(self, nested);
        }
    };
    for (auto const& prop : properties) {
        for (auto const& [key, value] : blockPropertyTag(prop)) collect(collect, value);
    }
    auto const version = MinEngineVersion::fromString("0.0.0");
    auto& resources = client->getResourcePackManager();
    for (auto const& path : paths) {
        std::string content;
        if (resources.load(ResourceLocation{Core::PathView{path}}, content))
            geometry->loadModelPackFromStringSync(path, content, version);
    }
}

std::unordered_map<std::string, std::string> legacyBlockTextures() {
    std::unordered_map<std::string, std::string> result;
    auto client = clientInstance();
    if (!client) return result;
    compat::forEachBlocksJsonResource(*client, [&](std::string const& content) {
        auto root = nlohmann::ordered_json::parse(content, nullptr, false);
        if (!root.is_object()) return;
        for (auto const& [name, value] : root.items()) {
            auto const texture = value.find("textures");
            if (texture == value.end()) continue;
            std::string alias;
            if (texture->is_string()) {
                alias = texture->get<std::string>();
            } else if (texture->is_object()) {
                for (auto face : {"north", "up", "south", "east", "west", "down"}) {
                    auto candidate = texture->find(face);
                    if (candidate != texture->end() && candidate->is_string()) {
                        alias = candidate->get<std::string>();
                        break;
                    }
                }
            }
            if (!alias.empty()) result.emplace(name, std::move(alias));
        }
    });
    return result;
}

enum class BlockPhase { Pending, Applying, Applied, Failed };
struct BlockRegistration {
    uint64_t context{}, generation{};
    std::string levelId;
    BlockPhase phase{BlockPhase::Pending};
};
// Serialize the two registration entry points. A native callback may reenter on this thread.
std::recursive_mutex gRegistryMutex;
BlockRegistration gBlocks;

Status registerBlocks(Level& level, StartGamePacket const& start, bool& mutated) try {
    auto const& properties = *start.mBlockProperties;
    if (properties.empty()) return okStatus();
    level.initializeBlockDefinitionGroup();
    auto* definitions = level.getBlockDefinitions();
    if (!definitions) return unavailable(__func__);
    auto& registry = BlockTypeRegistry::get();
    std::optional<unsigned int> updaterVersion;
    auto const findUpdaterVersion = [&](BlockType const& type) {
        if (updaterVersion) return false;
        for (auto const& permutation : *type.mBlockPermutations) {
            if (!permutation) continue;
            auto const& id = permutation->mSerializationId;
            if (!id->contains("version", ::Tag::Type::Int)) continue;
            updaterVersion = static_cast<unsigned int>(id->at("version").get<IntTag>().data);
            return false;
        }
        return true;
    };
    [&]<class RegistryT = BlockTypeRegistry>(RegistryT& reg) {
        if constexpr (requires { reg.forEachBlockType(findUpdaterVersion); }) {
            reg.forEachBlockType(findUpdaterVersion);
        } else {
            for (auto const& entry : *reg.mBlockLookupMap) {
                if (entry.second && !findUpdaterVersion(*entry.second)) break;
            }
        }
    }(registry);
    if (!updaterVersion) return unavailable(__func__);

    preloadRecordedBlockGeometry(properties);
    definitions->digestServerBlockProperties(properties);
    std::vector<std::string> names;
    std::vector<BlockDefinition const*> added;
    for (auto const& prop : properties) {
        auto const& name = blockPropertyName(prop);
        names.push_back(name);
        if (registry.lookupByName(HashedString{name}, false)) continue;
        auto const* definition = definitions->tryGetBlockDefinition(name);
        if (!definition) return error(ErrorCode::Failed, __func__, "Missing recorded block definition: " + name);
        // The native call can fail after modifying the registry. Never retry past this point.
        mutated = true;
        auto type = definitions->registerDataDrivenBlock(definition->mDescription);
        if (!type) return error(ErrorCode::Failed, __func__, "Could not register recorded block: " + name);
        type->createBlockPermutations(*updaterVersion);
        definitions->initBlockTypeFromDefinition(*type, *definition);
        added.push_back(definition);
    }

    auto const textures = legacyBlockTextures();
    std::vector<compat::BlockVisualInjectItem> visuals;
    for (auto const& name : names) {
        auto const* definition = definitions->tryGetBlockDefinition(name);
        auto type = registry.lookupByName(HashedString{name}, false);
        if (!definition || !type) return error(ErrorCode::Failed, __func__, "Missing registered block: " + name);
        auto const legacy = textures.find(name);
        visuals.push_back({
            const_cast<BlockType*>(&*type),
            definition->mBaseComponents->getComponentDescription("minecraft:material_instances"),
            definition->mBaseComponents->getComponentDescription("minecraft:geometry"),
            legacy == textures.end() ? nullptr : &legacy->second
        });
    }
    mutated = true;
    (void)compat::injectBlockVisualComponents(visuals);
    for (auto const* definition : added) definitions->initializeBlockFromDefinition(*definition, level);
    compat::setupDirectAccessBlocksIfSupported(registry);
    registry.finalizeBlockComponentStorage();
    compat::rebuildBlockPaletteFromDefinitions(level, registry, names);
    return okStatus();
} catch (std::exception const& e) {
    return error(ErrorCode::Failed, __func__, e.what());
} catch (...) {
    return failed(__func__);
}
} // namespace

void beginRecordedCustomBlocks(Context& c) {
    std::lock_guard registryLock(gRegistryMutex);
    auto& launch = c.replayLaunch;
    std::lock_guard lock(launch.mutex);
    if (!launch.active || !launch.startGame || launch.customBlocksApplied) return;
    if (gBlocks.context == c.generation && gBlocks.generation == launch.generation) return;
    gBlocks = {c.generation, launch.generation, c.launch.levelId};
}

Status applyRecordedCustomBlocks(Context& c, Level& level) {
    std::lock_guard registryLock(gRegistryMutex);
    if (gBlocks.context != c.generation || gBlocks.phase != BlockPhase::Pending
        || gBlocks.levelId != level.getLevelId()) return okStatus();
    auto& launch = c.replayLaunch;
    auto const generation = gBlocks.generation;
    std::shared_ptr<StartGamePacket const> start;
    {
        std::lock_guard lock(launch.mutex);
        if (!launch.active || launch.generation != generation || !launch.startGame || launch.customBlocksApplied)
            return okStatus();
        start = launch.startGame;
        gBlocks.phase = BlockPhase::Applying;
    }
    bool mutated = false;
    auto status = registerBlocks(level, *start, mutated);
    if (gBlocks.context != c.generation || gBlocks.generation != generation) return stale(__func__);
    if (auto* e = errorOf(status)) {
        gBlocks.phase = mutated ? BlockPhase::Failed : BlockPhase::Pending;
        return error(e->code, __func__, std::string(mutated ? "Failed after mutation; retry disabled: "
                                                           : "Pending; may retry before rendering: ") + e->reason);
    }
    gBlocks.phase = BlockPhase::Applied;
    std::lock_guard lock(launch.mutex);
    if (!launch.active || launch.generation != generation) return stale(__func__);
    launch.customBlocksApplied = true;
    return okStatus();
}

Status dispatch(Context& c, std::shared_ptr<::Packet> packet) {
    if (!packet) return invalid(__func__);
    auto* handler = c.networkHandler;
    if (!handler || !packet->mHandler) return unavailable(__func__);
    Synthetic scope(packet.get());
    packet->mHandler->handle(handler->mServerGuid.get(), *handler, packet);
    return okStatus();
}
} // namespace internal

namespace {
using game::compat::makeDimensionType;

std::atomic<int32_t> replayDefaultGameType{0};

GameType replayGameType(LayeredAbilities const& abilities) {
    if (abilities.getBool(AbilitiesIndex::NoClip)) return GameType::Spectator;
    if (abilities.getBool(AbilitiesIndex::Instabuild)) return GameType::Creative;
    if (abilities.getBool(AbilitiesIndex::Build) || abilities.getBool(AbilitiesIndex::Mine)) return GameType::Survival;
    for (auto const& layer : *abilities.mLayers) {
        for (auto const& ability : *layer.mAbilities) {
            if (ability.mType == Ability::Type::Bool && ability.mValue->mBoolVal) return GameType::Adventure;
        }
    }
    return static_cast<GameType>(core::protocol::resolvePlayerGameType(5, replayDefaultGameType.load()));
}

template <class PlayerPacket>
void sanitizeReplayPlayer(PlayerPacket& player) {
    if (player.mPlayerGameType != GameType::Default && player.mPlayerGameType != GameType::Undefined) return;
    if constexpr (requires { player.mAbilities; }) {
        player.mPlayerGameType = replayGameType(*player.mAbilities);
    } else {
        LayeredAbilities abilities;
        player.mAbilitiesData->fillIn(abilities);
        player.mPlayerGameType = replayGameType(abilities);
    }
}

template <class RemotePlayer>
void repairReplayNametag(RemotePlayer& player, std::string_view name) {
    using Action = core::replay::ReplayNametagRepairAction;
    auto const uid = player.getOrCreateUniqueID().rawID;
    switch (core::replay::planReplayNametagRepair(player.getNameTag(), name, uid)) {
    case Action::ApplyResolvedName:
        player.setNameTag(core::protocol::resolveSpawnPlayerName(name, uid));
        break;
    case Action::ReplaceFallbackWithValidName:
        player.setNameTag(std::string(name));
        break;
    case Action::KeepLive: break;
    }
    static_assert(static_cast<uint32_t>(ActorFlags::CanShowName) == core::protocol::kActorFlagCanShowNametag);
    static_assert(static_cast<uint32_t>(ActorFlags::AlwaysShowName) == core::protocol::kActorFlagAlwaysShowNametag);
    static_assert(static_cast<uint32_t>(ActorFlags::Invisible) == core::protocol::kActorFlagInvisible);
    static_assert(static_cast<uint32_t>(ActorFlags::Gliding) == core::protocol::kActorFlagGliding);
    static_assert(static_cast<uint32_t>(ActorFlags::HiddenWhenInvisible) == core::protocol::kActorFlagHiddenWhenInvisible);
    compat::setActorStatusFlag(player, ActorFlags::CanShowName, true);
    compat::setActorStatusFlag(player, ActorFlags::AlwaysShowName, true);
}

using SkinCache = core::protocol::ReplaySkinCache<std::shared_ptr<SerializedSkinRef>>;
using MapTracker = core::replay::HeldMapBackfillTracker;

core::protocol::PlayerUuid skinKey(mce::UUID const& uuid) {
    return std::bit_cast<core::protocol::PlayerUuid>(uuid);
}

std::string nameKey(mce::UUID const& uuid) {
    auto const bytes = skinKey(uuid);
    return {reinterpret_cast<char const*>(bytes.data()), bytes.size()};
}

struct ReplayPlayerCache {
    SkinCache                                    skins;
    std::unordered_map<std::string, std::string> names;
    std::unordered_map<uint64_t, MapTracker>     heldMaps;

    std::string lookupName(mce::UUID const& uuid) const {
        auto const it = names.find(nameKey(uuid));
        return it == names.end() ? std::string{} : it->second;
    }

    void rememberName(mce::UUID const& uuid, std::string const& name) {
        auto key = nameKey(uuid);
        if (names.size() >= skins.capacity() && !names.contains(key)) names.erase(names.begin());
        names.insert_or_assign(std::move(key), name);
    }
};

// Only the game thread accesses skins and names. Detach on reset so a dispatch in progress cannot
// publish its batch into the next world, and never hold a lock across native callbacks.
std::mutex                 skinCacheMutex;
WorldGuard                 skinCacheGuard;
// Release native references at session boundaries, never during process teardown.
auto& playerCache = *new std::shared_ptr<ReplayPlayerCache>();

void resetPlayerCacheLocked() {
    if (playerCache) {
        for (auto& [_, tracker] : playerCache->heldMaps) tracker.reset();
        playerCache.reset();
    }
}

std::shared_ptr<ReplayPlayerCache> replayPlayers(WorldGuard guard) {
    std::lock_guard lock(skinCacheMutex);
    if (!playerCache || skinCacheGuard != guard) {
        resetPlayerCacheLocked();
        playerCache    = std::make_shared<ReplayPlayerCache>();
        skinCacheGuard = guard;
    }
    return playerCache;
}

LocalPlayer* replayLocalAfterDispatch(WorldGuard guard, std::shared_ptr<ReplayPlayerCache> const& cache) {
    auto* player = local();
    std::lock_guard lock(skinCacheMutex);
    return skinCacheGuard == guard && playerCache == cache ? player : nullptr;
}

void stageReplaySkin(SkinCache& cache, SkinCache::Batch& batch, mce::UUID const& uuid, SerializedSkinRef const& skin) {
    // The native reference supports copy assignment but has no exported copy constructor.
    auto saved = std::make_shared<SerializedSkinRef>();
    *saved     = skin;
    cache.stageAdd(batch, skinKey(uuid), std::move(saved));
}

bool hasUsableReplaySkin(SerializedSkinRef const& skin, bool isLivePersona = false) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    return core::replay::shouldTrustReplaySkin(
        core::protocol::isValidSkinRgbaDimensions(image.mWidth, image.mHeight, image.mImageBytes.size()), isLivePersona
    );
}

void trustReplaySkin(SerializedSkinRef& skin) {
    if (!skin.mSkinImpl) return;
    skin.mSkinImpl->mObject.mIsPrimaryUser = false;
    skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
}

void applyReplaySkin(Player& player, SerializedSkinRef const& skin, bool isLivePersona = false) {
    if (!hasUsableReplaySkin(skin, isLivePersona)) return;
    player.updateSkin(skin, static_cast<int>(player.getClientSubId()));
    player.mFirstPersonAnimationComponent.reset();
}

void applyListedSkin(Level& level, Player& player, mce::UUID const& uuid, SkinCache const& cache) {
    // A resolved Persona can contain appearance data absent from the list's fallback image.
    bool const livePersona = player.mSkin && hasUsableReplaySkin(*player.mSkin)
                          && player.mSkin->mSkinImpl->mObject.mIsPersona;
    auto const& entries = level.getPlayerList();
    auto const  entry   = entries.find(uuid);
    if (entry != entries.end() && hasUsableReplaySkin(*entry->second.mSkin)) {
        applyReplaySkin(player, *entry->second.mSkin, livePersona);
    } else if (auto const* cached = cache.find(skinKey(uuid))) {
        applyReplaySkin(player, **cached, livePersona);
    }
}

struct PlayerListBatch {
    SkinCache::Batch skins;
    std::vector<mce::UUID> added;
    // Empty values represent removals. Keep packet order for mixed variant entries.
    std::vector<std::pair<mce::UUID, std::string>> names;
};

template <class List>
PlayerListBatch sanitizeReplayList(List& list, SkinCache& cache) {
    PlayerListBatch batch;
    auto remove = [&](mce::UUID const& uuid) {
        cache.stageRemove(batch.skins, skinKey(uuid));
        batch.names.emplace_back(uuid, std::string{});
    };
    auto prepare = [&](auto& entry) {
        batch.added.push_back(*entry.mUUID);
        if (core::protocol::isValidPlayerNametag(*entry.mName)) batch.names.emplace_back(*entry.mUUID, *entry.mName);
        auto& skin = *entry.mSkin;
        if (!hasUsableReplaySkin(skin)) {
            if (auto const* cached = cache.resolveFallback(skinKey(*entry.mUUID), batch.skins)) {
                skin = **cached;
            } else {
                skin = compat::createTrustedDefaultSkin();
                if (!hasUsableReplaySkin(skin)) return;
            }
        }
        trustReplaySkin(skin);
        stageReplaySkin(cache, batch.skins, *entry.mUUID, skin);
    };
    if constexpr (requires { list.mAction; }) {
        for (auto& entry : *list.mEntries) {
            if (list.mAction == PlayerListPacketType::Add) prepare(entry);
            else if (list.mAction == PlayerListPacketType::Remove) remove(*entry.mUUID);
        }
    } else {
        for (auto& entry : *list.mEntries) {
            std::visit([&](auto& value) {
                if (value.mAction == PlayerListPacketType::Remove) {
                    remove(*value.mUUID);
                } else if constexpr (requires { value.mSkin; }) {
                    if (value.mAction == PlayerListPacketType::Add) prepare(value);
                }
            }, entry);
        }
    }
    return batch;
}

template <class Saved>
bool needsMapPixels(Saved& saved) {
    if constexpr (requires { saved.getPixels(); }) return saved.getPixels().size() == 0;
    else return saved.mPixels->empty();
}

template <class Map>
void restoreReplayMap(Level& level, Map& map, bool afterDispatch) {
    if (map.mMapPixels->empty()) return;
    auto restore = [&](ActorUniqueID const& id) {
        auto* saved = level.getMapSavedData(id);
        if (!saved) {
            saved = &level.createMapSavedData(
                id, map.mMapOrigin, makeDimensionType(static_cast<int>(map.mDimension)), static_cast<int>(map.mScale)
            );
        }
        if (afterDispatch && needsMapPixels(*saved)) map.applyToMap(*saved, false);
    };
    if constexpr (requires { map.mMapIds; }) {
        for (auto const& id : *map.mMapIds) restore(id);
    } else {
        restore(*map.mMapId);
        for (auto const& id : *map.mCreationMapIds) restore(id);
    }
}

MapTracker::MapId heldMapId(ItemStack const& item) {
    if (item.isNull() || !item.mUserData || !item.mUserData->contains("map_uuid")) return std::nullopt;
    auto const& tag = item.mUserData->at("map_uuid");
    if (!tag.hold(::Tag::Int64)) return std::nullopt;
    return tag.get<::Int64Tag>().data;
}

template <class Saved>
std::shared_ptr<::Packet> fullMapPacket(Saved& saved) {
    if constexpr (requires { saved.getFullDataPacket(); }) return saved.getFullDataPacket();
    else return {};
}

void evictHeldMaps(WorldGuard g, std::shared_ptr<ReplayPlayerCache> const& cache, uint64_t runtimeId) {
    std::lock_guard lock(skinCacheMutex);
    if (skinCacheGuard == g && playerCache == cache) cache->heldMaps.erase(runtimeId);
}

void backfillHeldMaps(Context& c, WorldGuard g, std::shared_ptr<ReplayPlayerCache> const& cache, Player& player) {
    auto const runtimeId = player.getRuntimeID().rawID;
    auto const mainHand  = heldMapId(player.getCarriedItem());
    auto const offHand   = heldMapId(player.getOffhandSlot());
    MapTracker::Hands requests;
    {
        std::lock_guard lock(skinCacheMutex);
        if (skinCacheGuard != g || playerCache != cache) return;
        auto& maps = cache->heldMaps;
        if (!core::replay::shouldTrackHeldMapActor(maps.size(), maps.contains(runtimeId), mainHand || offHand)) {
            maps.erase(runtimeId);
            return;
        }
        requests = maps[runtimeId].update(mainHand, offHand);
    }
    for (auto id : requests) {
        if (!id) continue;
        if (check(c, g, __func__).code != ErrorCode::None) return;
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return;
        auto* saved = self->getLevel().getMapSavedData(ActorUniqueID{*id});
        // A later MapData packet will populate a missing map through restoreReplayMap.
        if (!saved || needsMapPixels(*saved)) continue;
        auto full = fullMapPacket(*saved);
        if (!full || full->getId() != MinecraftPacketIds::MapData) continue;
        if (!isOk(dispatch(c, full))) continue;
        if (check(c, g, __func__).code != ErrorCode::None) return;
        self = replayLocalAfterDispatch(g, cache);
        if (!self) return;
        restoreReplayMap(self->getLevel(), static_cast<ClientboundMapItemDataPacket&>(*full), true);
    }
}
} // namespace

namespace {
namespace packet {
void setReplayDefaultGameType(Context&, int32_t gameType) noexcept {
    // WorldDriver calls this on archive open, StartGame, lifecycle reset and session release.
    std::lock_guard lock(skinCacheMutex);
    resetPlayerCacheLocked();
    replayDefaultGameType.store(gameType);
}

Status applyPacket(Context& c, WorldGuard g, uint16_t id, std::string_view payload) try {
    WORLD_GUARD();
    using Route = core::replay::ReplayPacketRoute;
    auto const route = core::replay::classifyReplayPacketRoute(id);
    if (route == Route::RejectInvalid) return invalid(__func__);
    auto const type = static_cast<MinecraftPacketIds>(id);
    auto packet = decode(type, payload);
    if (!packet) return invalid(__func__);
    switch (route) {
    case Route::EquipmentAndMap: {
        auto const cache = replayPlayers(g);
        std::optional<ActorRuntimeID> target;
        if (type == MinecraftPacketIds::PlayerEquipment) {
            auto const& equipment = static_cast<MobEquipmentPacket const&>(*packet);
            target = *equipment.mRuntimeId;
            int const         slot      = equipment.mSelectedSlot;
            ContainerID const container = equipment.mContainerId;
            if (core::replay::shouldObserveReplayHotbarSlot(id, static_cast<uint8_t>(container), slot))
                core::replay::PacketStreamer::observeEntityHotbarSlot(target->rawID, static_cast<uint8_t>(slot));
        }
        auto const status = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        auto* actor = target ? self->getLevel().getRuntimeEntity(*target, false) : self;
        if (actor && actor->isPlayer()) backfillHeldMaps(c, g, cache, static_cast<Player&>(*actor));
        return status;
    }
    case Route::AddPlayer: {
        auto& addPlayer = static_cast<AddPlayerPacket&>(*packet);
        sanitizeReplayPlayer(addPlayer);
        auto const runtimeId = *addPlayer.mRuntimeId;
        auto const uuid      = *addPlayer.mUuid;
        auto const cache     = replayPlayers(g);
        auto const name      = core::protocol::isValidPlayerNametag(*addPlayer.mName) ? *addPlayer.mName
                                                                                     : cache->lookupName(uuid);
        auto const status    = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        if (core::replay::shouldEvictHeldMapOnPacket(id)) evictHeldMaps(g, cache, runtimeId.rawID);
        if (core::protocol::isValidPlayerNametag(name)) cache->rememberName(uuid, name);
        auto& level = self->getLevel();
        if (auto* actor = level.getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
            auto& player = static_cast<Player&>(*actor);
            if (player.getUuid() == uuid) {
                if (&player != self) repairReplayNametag(player, name);
                applyListedSkin(level, player, uuid, cache->skins);
                backfillHeldMaps(c, g, cache, player);
            }
        }
        return status;
    }
    case Route::SetActorData: {
        ActorRuntimeID const runtimeId = static_cast<SetActorDataPacket const&>(*packet).mId;
        auto const cache  = replayPlayers(g);
        auto const status = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        if (auto* actor = self->getLevel().getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
            auto& player = static_cast<Player&>(*actor);
            if (&player != self) repairReplayNametag(player, cache->lookupName(player.getUuid()));
        }
        return status;
    }
    case Route::PlayerList: {
        auto const cache  = replayPlayers(g);
        auto       batch  = sanitizeReplayList(static_cast<PlayerListPacket&>(*packet), cache->skins);
        auto const status = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        cache->skins.commitBatch(std::move(batch.skins));
        for (auto const& [uuid, name] : batch.names) {
            if (name.empty()) cache->names.erase(nameKey(uuid));
            else cache->rememberName(uuid, name);
        }
        auto& level = self->getLevel();
        for (auto const& uuid : batch.added) {
            if (auto* player = level.getPlayer(uuid)) {
                if (player != self) repairReplayNametag(*player, cache->lookupName(uuid));
                applyListedSkin(level, *player, uuid, cache->skins);
            }
        }
        return status;
    }
    case Route::PlayerSkin: {
        auto& update = static_cast<PlayerSkinPacket&>(*packet);
        auto& skin   = *update.mSkin;
        if (!hasUsableReplaySkin(skin)) return okStatus();
        trustReplaySkin(skin);
        SkinCache::Batch batch;
        auto const cache = replayPlayers(g);
        stageReplaySkin(cache->skins, batch, *update.mUUID, skin);
        auto const status = dispatch(c, packet);
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        cache->skins.commitBatch(std::move(batch));
        if (auto* player = self->getLevel().getPlayer(*update.mUUID)) applyReplaySkin(*player, skin);
        return status;
    }
    case Route::MapData: {
        auto& map = static_cast<ClientboundMapItemDataPacket&>(*packet);
        auto& level = local()->getLevel();
        restoreReplayMap(level, map, false);
        auto status = dispatch(c, packet);
        if (isOk(status)) restoreReplayMap(level, map, true);
        return status;
    }
    case Route::Standard: {
        if (!core::replay::shouldEvictHeldMapOnPacket(id)) break;
        // RemoveActor carries a unique ID; resolve the runtime key before native dispatch removes the actor.
        auto const uid = core::protocol::parseRemoveActorUniqueId(payload);
        if (!uid) break;
        auto* actor = local()->getLevel().fetchEntity(ActorUniqueID{*uid}, false);
        if (!actor) break;
        auto const runtimeId = actor->getRuntimeID().rawID;
        auto const cache     = replayPlayers(g);
        auto const status    = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        evictHeldMaps(g, cache, runtimeId);
        return status;
    }
    default: return invalid(__func__);
    }
    return dispatch(c, std::move(packet));
} catch (...) {
    return failed(__func__);
}

} // namespace packet
} // namespace
#undef WORLD_GUARD
} // namespace playback::game::world

namespace playback::platform::windows::drivers {
class WindowsWorldPacketDriver final : public game::IWorldPacketCap {
    game::Context& mContext;

public:
    explicit WindowsWorldPacketDriver(game::Context& c) : mContext(c) {}

    void setReplayDefaultGameType(std::int32_t gameType) noexcept override {
        game::world::packet::setReplayDefaultGameType(mContext, gameType);
    }
    game::Status applyPacket(game::WorldGuard guard, std::uint16_t id, std::string_view payload) override {
        return game::world::packet::applyPacket(mContext, guard, id, payload);
    }
};

std::unique_ptr<game::IWorldPacketCap> makeWorldPacketDriver(game::Context& c) {
    return std::make_unique<WindowsWorldPacketDriver>(c);
}
} // namespace playback::platform::windows::drivers
