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
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/PlayerSkinService.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/RecordedHudDiversionPolicy.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/mc/WindowsFollowedHudMirror.h"
#include "playback/utils/Log.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/dimension/Dimension.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <exception>
#include <iterator>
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
            if (auto path = core::replay::replayBlockGeometryPath(static_cast<std::string const&>(*text))) {
                paths.insert(std::move(*path));
            }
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
                if (auto selected = core::replay::selectReplayBlockTexture(
                        [&](std::string_view face) -> std::optional<std::string> {
                            auto const candidate = texture->find(std::string(face));
                            if (candidate == texture->end() || !candidate->is_string()) return std::nullopt;
                            return candidate->get<std::string>();
                        }
                    )) {
                    alias = std::move(*selected);
                }
            }
            if (!alias.empty()) result.emplace(name, std::move(alias));
        }
    });
    return result;
}

// Serialize the two registration entry points. A native callback may reenter on this thread.
std::recursive_mutex gRegistryMutex;
core::replay::ReplayBlockRegistration gBlocks;

Status registerBlocks(Context& c, Level& level, StartGamePacket const& start, bool& mutated) try {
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
    auto const findDefinition = [](auto& group, std::string const& name) -> BlockDefinition const* {
        if constexpr (requires { group.tryGetBlockDefinition(name); }) {
            return group.tryGetBlockDefinition(name);
        } else {
            auto const& map = *group.mBlockDefinitions;
            auto const  it  = map.find(name);
            return it == map.end() ? nullptr : it->second.get();
        }
    };
    std::vector<std::string> names;
    std::vector<BlockDefinition const*> added;
    for (auto const& prop : properties) {
        auto const& name = blockPropertyName(prop);
        names.push_back(name);
        if (registry.lookupByName(HashedString{name}, false)) continue;
        auto const* definition = findDefinition(*definitions, name);
        if (!definition) {
            log::warn(c, "Skipping missing recorded block definition: {}", name);
            continue;
        }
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
        auto const* definition = findDefinition(*definitions, name);
        auto type = registry.lookupByName(HashedString{name}, false);
        if (!definition || !type) {
            log::warn(c, "Skipping missing registered block during visual injection: {}", name);
            continue;
        }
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
    (void)core::replay::beginReplayBlockRegistration(
        gBlocks,
        {
            .context    = c.generation,
            .generation = launch.generation,
            .active     = launch.active,
            .hasStart   = static_cast<bool>(launch.startGame),
            .applied    = launch.customBlocksApplied,
        },
        c.launch.levelId
    );
}

Status applyRecordedCustomBlocks(Context& c, Level& level) {
    std::lock_guard registryLock(gRegistryMutex);
    if (gBlocks.context != c.generation || gBlocks.phase != core::replay::ReplayBlockPhase::Pending) {
        return okStatus();
    }
    auto const levelId = level.getLevelId();
    if (gBlocks.levelId != levelId) return okStatus();
    auto& launch = c.replayLaunch;
    auto const generation = gBlocks.generation;
    std::shared_ptr<StartGamePacket const> start;
    {
        std::lock_guard lock(launch.mutex);
        if (!core::replay::tryApplyReplayBlocks(
                gBlocks,
                {
                    .context    = c.generation,
                    .generation = launch.generation,
                    .active     = launch.active,
                    .hasStart   = static_cast<bool>(launch.startGame),
                    .applied    = launch.customBlocksApplied,
                },
                levelId
            )) {
            return okStatus();
        }
        start = launch.startGame;
    }
    bool mutated = false;
    auto status = registerBlocks(c, level, *start, mutated);
    auto const* e = errorOf(status);
    if (!core::replay::finishReplayBlockRegistration(gBlocks, c.generation, generation, e == nullptr, mutated)) {
        return stale(__func__);
    }
    if (e) {
        return error(e->code, __func__, std::string(mutated ? "Failed after mutation; retry disabled: "
                                                           : "Pending; may retry before rendering: ") + e->reason);
    }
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
    static_assert(static_cast<int32_t>(GameType::Survival) == 0);
    static_assert(static_cast<int32_t>(GameType::Creative) == 1);
    static_assert(static_cast<int32_t>(GameType::Adventure) == 2);
    static_assert(static_cast<int32_t>(GameType::Default) == 5);
    static_assert(static_cast<int32_t>(GameType::Spectator) == 6);
    core::replay::ReplayAbilityFacts facts{
        .noClip     = abilities.getBool(AbilitiesIndex::NoClip),
        .instabuild = abilities.getBool(AbilitiesIndex::Instabuild),
        .build      = abilities.getBool(AbilitiesIndex::Build),
        .mine       = abilities.getBool(AbilitiesIndex::Mine),
    };
    if (!facts.noClip && !facts.instabuild && !facts.build && !facts.mine) {
        for (auto const& layer : *abilities.mLayers) {
            for (auto const& ability : *layer.mAbilities) {
                if (ability.mType == Ability::Type::Bool && ability.mValue->mBoolVal) {
                    facts.anyEnabledBool = true;
                    break;
                }
            }
            if (facts.anyEnabledBool) break;
        }
    }
    return static_cast<GameType>(
        core::replay::resolveReplayAbilityGameType(facts, replayDefaultGameType.load())
    );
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

bool stageReplaySkin(SkinCache& cache, SkinCache::Batch& batch, mce::UUID const& uuid, SerializedSkinRef const& skin) {
    // The native reference supports copy assignment but has no exported copy constructor.
    auto saved = std::make_shared<SerializedSkinRef>();
    *saved     = skin;
    return cache.stageAdd(batch, skinKey(uuid), std::move(saved));
}

bool hasUsableReplaySkin(SerializedSkinRef const& skin, bool isLivePersona = false) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    return core::replay::shouldTrustReplaySkin(
        core::protocol::isValidSkinRgbaDimensions(image.mWidth, image.mHeight, image.mImageBytes.size()), isLivePersona
    );
}

bool isLivePersonaPlayer(Player const& player) {
    return player.mSkin && hasUsableReplaySkin(*player.mSkin) && player.mSkin->mSkinImpl->mObject.mIsPersona;
}

void trustReplaySkin(SerializedSkinRef& skin) {
    if (!skin.mSkinImpl) return;
    skin.mSkinImpl->mObject.mIsPrimaryUser = false;
    skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
}

void applyReplaySkin(Player& player, bool isSelf, SerializedSkinRef const& skin, bool isLivePersona) {
    bool const usable = hasUsableReplaySkin(skin);
    if (!core::replay::shouldApplyReplaySkin(usable, isSelf, isLivePersona)) return;
    player.updateSkin(skin, static_cast<int>(player.getClientSubId()));
    player.mFirstPersonAnimationComponent.reset();
}

void applyListedSkin(Level& level, Player& player, bool isSelf, mce::UUID const& uuid, SkinCache const& cache) {
    if (isSelf) return;
    // A resolved Persona can contain appearance data absent from the list's fallback image.
    bool const  livePersona = isLivePersonaPlayer(player);
    auto const& entries     = level.getPlayerList();
    auto const  entry       = entries.find(uuid);
    bool const  listed      = entry != entries.end() && hasUsableReplaySkin(*entry->second.mSkin);
    auto const* cached      = listed ? nullptr : cache.find(skinKey(uuid));
    switch (core::replay::selectReplaySkinSource(listed, cached != nullptr, false, livePersona)) {
    case core::replay::ReplaySkinSource::Listed:
        applyReplaySkin(player, isSelf, *entry->second.mSkin, livePersona);
        break;
    case core::replay::ReplaySkinSource::Cached:
        applyReplaySkin(player, isSelf, **cached, livePersona);
        break;
    case core::replay::ReplaySkinSource::TrustedDefault:
    case core::replay::ReplaySkinSource::Skip:
        break;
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
        auto& entryUuid = *entry.mUUID;
        if (core::protocol::isZeroPlayerUuid(skinKey(entryUuid))) return;
        auto&       skin   = *entry.mSkin;
        bool const  listed = hasUsableReplaySkin(skin);
        auto const* cached = listed ? nullptr : cache.resolveFallback(skinKey(entryUuid), batch.skins);
        SerializedSkinRef resolved;
        bool              overwriteEntry = false;
        switch (core::replay::selectReplaySkinSource(listed, cached != nullptr, true, false)) {
        case core::replay::ReplaySkinSource::Listed:
            resolved = skin;
            break;
        case core::replay::ReplaySkinSource::Cached:
            resolved       = **cached;
            overwriteEntry = true;
            break;
        case core::replay::ReplaySkinSource::TrustedDefault:
            resolved = compat::createTrustedDefaultSkin();
            if (!hasUsableReplaySkin(resolved)) return;
            overwriteEntry = true;
            break;
        case core::replay::ReplaySkinSource::Skip:
            return;
        }
        trustReplaySkin(resolved);
        if (!stageReplaySkin(cache, batch.skins, entryUuid, resolved)) return;
        if (overwriteEntry) skin = resolved;
        else trustReplaySkin(skin);
        if (core::protocol::isValidPlayerNametag(*entry.mName)) batch.names.emplace_back(entryUuid, *entry.mName);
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

// While another player's HUD is shown, the recorded local player's inventory packets describe the observer.
// Keeping only hotbar/armor/offhand/selected updates in the mirror's saved slots lets restore put the
// recorder's items back without dropping non-hotbar slots, other containers, or map backfill.
bool readVarUInt32(std::string_view& bytes, uint32_t& out) noexcept {
    out            = 0;
    unsigned shift = 0;
    for (int i = 0; i < 5; ++i) {
        if (bytes.empty()) return false;
        auto const byte = static_cast<uint8_t>(bytes.front());
        bytes.remove_prefix(1);
        if (i == 4 && (byte & 0xF0u) != 0) return false;
        out |= static_cast<uint32_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) return true;
        shift += 7;
    }
    return false;
}

core::replay::HudDiversionOutcome divertRecordedHudPacket(
    ::Packet& packet, std::string_view payload, Player& observer, platform::windows::replay::FollowedHudMirror& mirror
) {
    using core::replay::HudDiversionKind;
    using core::replay::HudDiversionOutcome;
    auto& palette = observer.getLevel().getBlockPalette();
    auto  toItem  = [&](NetworkItemStackDescriptor const& descriptor) {
        return game::compat::itemFromDescriptor(descriptor, palette);
    };
    auto divertSlot = [&](core::replay::HudSlotMirrorState& slotState,
                          ItemStack&                        savedStack,
                          ItemStack&                        writtenStack,
                          ItemStack const&                  live,
                          ItemStack                         item,
                          core::replay::HudItemFingerprint  fp) -> bool {
        if (!slotState.dirty) {
            auto const liveFp = native::hudItemFingerprint(live);
            if (!core::replay::recordDivertedBaseline(slotState, liveFp, std::move(fp))) return false;
            if (liveFp.isKnown()) writtenStack = live;
        } else {
            if (!core::replay::recordDivertedBaseline(slotState, {}, std::move(fp))) return false;
        }
        savedStack = std::move(item);
        return true;
    };
    constexpr std::array<SharedTypes::Legacy::ArmorSlot, core::replay::kArmorSlotCount> kArmorSlots{
        SharedTypes::Legacy::ArmorSlot::Head,
        SharedTypes::Legacy::ArmorSlot::Torso,
        SharedTypes::Legacy::ArmorSlot::Legs,
        SharedTypes::Legacy::ArmorSlot::Feet,
    };

    switch (packet.getId()) {
    case MinecraftPacketIds::InventorySlot: {
        auto const&    slotPacket  = static_cast<InventorySlotPacket const&>(packet);
        uint32_t const containerId = static_cast<uint8_t>(slotPacket.mInventoryId);
        uint32_t const slot        = static_cast<uint32_t>(slotPacket.mSlot);
        switch (core::replay::classifyInventorySlotDiversion(containerId, slot)) {
        case HudDiversionKind::None:
            return HudDiversionOutcome::FallThrough;
        case HudDiversionKind::Hotbar: {
            auto item = toItem(*slotPacket.mItem);
            auto fp   = native::hudItemFingerprint(item);
            if (!fp.isKnown()) return HudDiversionOutcome::Failed;
            auto const index = static_cast<size_t>(slot);
            if (!divertSlot(
                    mirror.state.hotbar[index],
                    mirror.savedHotbar[index],
                    mirror.writtenHotbar[index],
                    observer.getInventory().getItem(static_cast<int>(slot)),
                    std::move(item),
                    std::move(fp)
                )) {
                return HudDiversionOutcome::Failed;
            }
            mirror.state.hotbarMirrored = true;
            ++mirror.state.diverted;
            return HudDiversionOutcome::Diverted;
        }
        case HudDiversionKind::Armor: {
            auto item = toItem(*slotPacket.mItem);
            auto fp   = native::hudItemFingerprint(item);
            if (!fp.isKnown()) return HudDiversionOutcome::Failed;
            auto const index = static_cast<size_t>(slot);
            std::array<ItemStack, core::replay::kArmorSlotCount>                       liveArmor{};
            std::array<core::replay::HudItemFingerprint, core::replay::kArmorSlotCount> liveArmorFps{};
            if (!mirror.state.hasCompleteArmorBaseline()) {
                for (size_t i = 0; i < kArmorSlots.size(); ++i) {
                    liveArmor[i]    = observer.getArmor(kArmorSlots[i]);
                    liveArmorFps[i] = native::hudItemFingerprint(liveArmor[i]);
                }
                if (!core::replay::canCaptureBaselineArray(
                        mirror.state.armor, liveArmorFps, static_cast<int>(slot), fp.isKnown()
                    )) {
                    return HudDiversionOutcome::Failed;
                }
                for (size_t i = 0; i < kArmorSlots.size(); ++i) {
                    if (i != index && !core::replay::hasRestorableBaseline(mirror.state.armor[i])) {
                        mirror.savedArmor[i]              = liveArmor[i];
                        mirror.state.armor[i].baseline    = liveArmorFps[i];
                        mirror.state.armor[i].hasBaseline = true;
                    }
                }
            } else {
                liveArmor[index] = observer.getArmor(kArmorSlots[index]);
            }
            if (!divertSlot(
                    mirror.state.armor[index],
                    mirror.savedArmor[index],
                    mirror.writtenArmor[index],
                    liveArmor[index],
                    std::move(item),
                    std::move(fp)
                )) {
                return HudDiversionOutcome::Failed;
            }
            ++mirror.state.diverted;
            return HudDiversionOutcome::Diverted;
        }
        case HudDiversionKind::Offhand: {
            auto item = toItem(*slotPacket.mItem);
            auto fp   = native::hudItemFingerprint(item);
            if (!fp.isKnown()) return HudDiversionOutcome::Failed;
            if (!divertSlot(
                    mirror.state.offhand,
                    mirror.savedOffhand,
                    mirror.writtenOffhand,
                    observer.getOffhandSlot(),
                    std::move(item),
                    std::move(fp)
                )) {
                return HudDiversionOutcome::Failed;
            }
            ++mirror.state.diverted;
            return HudDiversionOutcome::Diverted;
        }
        }
        return HudDiversionOutcome::FallThrough;
    }
    case MinecraftPacketIds::InventoryContent: {
        auto&          content     = static_cast<InventoryContentPacket&>(packet);
        auto&          slots       = *content.mSlots;
        uint32_t const containerId = static_cast<uint8_t>(content.mInventoryId);
        if (!core::replay::isHudDivertedContainer(containerId)) {
            return HudDiversionOutcome::FallThrough;
        }
        if (slots.size() > core::replay::kHudMaxInventoryContentCount) {
            return HudDiversionOutcome::Failed;
        }
        auto const plan = core::replay::planInventoryContentDiversion(
            containerId, static_cast<uint32_t>(slots.size())
        );
        if (plan.outcome != HudDiversionOutcome::Diverted) return plan.outcome;

        // Decode and validate the full diverted slice before mutating mirror state or packet slots.
        std::vector<ItemStack>                       decodedItems;
        std::vector<core::replay::HudItemFingerprint> decodedFps;
        decodedItems.reserve(plan.divertedCount);
        decodedFps.reserve(plan.divertedCount);
        for (uint32_t slot = 0; slot < plan.divertedCount; ++slot) {
            auto item = toItem(slots[static_cast<size_t>(slot)]);
            auto fp   = native::hudItemFingerprint(item);
            if (!fp.isKnown()) return HudDiversionOutcome::Failed;
            decodedItems.push_back(std::move(item));
            decodedFps.push_back(std::move(fp));
        }

        if (plan.hasForwardedSlots()) {
            // Vector growth can reference the unexported 26.10 copy constructor even after reserve().
            // Stage without relocation, then construct the packet vector in one allocation.
            std::deque<NetworkItemStackDescriptor> preserved;
            auto& inventory = observer.getInventory();
            for (uint32_t slot = 0; slot < plan.divertedCount; ++slot) {
                auto const index = static_cast<size_t>(slot);
                switch (plan.kind) {
                case HudDiversionKind::Hotbar: {
                    auto const& live = mirror.state.hotbar[index].dirty ? mirror.writtenHotbar[index]
                                                                        : inventory.getItem(static_cast<int>(slot));
                    preserved.emplace_back(live);
                    break;
                }
                case HudDiversionKind::Armor:
                    preserved.emplace_back(
                        mirror.state.armor[index].dirty ? mirror.writtenArmor[index]
                                                        : observer.getArmor(kArmorSlots[index])
                    );
                    break;
                case HudDiversionKind::Offhand:
                    preserved.emplace_back(
                        mirror.state.offhand.dirty ? mirror.writtenOffhand : observer.getOffhandSlot()
                    );
                    break;
                case HudDiversionKind::None:
                    return HudDiversionOutcome::Failed;
                }
            }
            for (size_t slot = static_cast<size_t>(plan.forwardedBegin); slot < slots.size(); ++slot) {
                preserved.emplace_back(std::move(slots[slot]));
            }
            std::vector<NetworkItemStackDescriptor> replacement(
                std::make_move_iterator(preserved.begin()), std::make_move_iterator(preserved.end())
            );
            slots.swap(replacement);
        }

        switch (plan.kind) {
        case HudDiversionKind::Hotbar: {
            auto& inventory = observer.getInventory();
            for (uint32_t slot = 0; slot < plan.divertedCount; ++slot) {
                auto const index = static_cast<size_t>(slot);
                (void)divertSlot(
                    mirror.state.hotbar[index],
                    mirror.savedHotbar[index],
                    mirror.writtenHotbar[index],
                    inventory.getItem(static_cast<int>(slot)),
                    std::move(decodedItems[index]),
                    std::move(decodedFps[index])
                );
            }
            mirror.state.hotbarMirrored = true;
            break;
        }
        case HudDiversionKind::Armor:
            for (uint32_t slot = 0; slot < plan.divertedCount; ++slot) {
                auto const index = static_cast<size_t>(slot);
                (void)divertSlot(
                    mirror.state.armor[index],
                    mirror.savedArmor[index],
                    mirror.writtenArmor[index],
                    observer.getArmor(kArmorSlots[index]),
                    std::move(decodedItems[index]),
                    std::move(decodedFps[index])
                );
            }
            break;
        case HudDiversionKind::Offhand:
            (void)divertSlot(
                mirror.state.offhand,
                mirror.savedOffhand,
                mirror.writtenOffhand,
                observer.getOffhandSlot(),
                std::move(decodedItems[0]),
                std::move(decodedFps[0])
            );
            break;
        case HudDiversionKind::None:
            return HudDiversionOutcome::Failed;
        }
        ++mirror.state.diverted;
        return plan.hasForwardedSlots() ? HudDiversionOutcome::FallThrough : HudDiversionOutcome::Diverted;
    }
    case MinecraftPacketIds::PlayerHotbar: {
        std::string_view in = payload;
        uint32_t         selectedSlot{};
        if (!readVarUInt32(in, selectedSlot) || in.size() < 2) {
            return HudDiversionOutcome::Failed;
        }
        auto const containerId      = static_cast<uint32_t>(static_cast<uint8_t>(in[0]));
        auto const shouldSelectFlag = static_cast<uint8_t>(in[1]);
        in.remove_prefix(2);
        auto const plan = core::replay::evaluatePlayerHotbarDiversion(
            containerId, shouldSelectFlag, static_cast<std::int64_t>(selectedSlot), in.empty()
        );
        if (plan.outcome != HudDiversionOutcome::Diverted) return plan.outcome;
        int const liveSelected = !mirror.state.selection.dirty ? observer.getSelectedItemSlot() : -1;
        if (!mirror.state.selection.recordDivertedBaseline(liveSelected, plan.clampedSelected)) {
            return HudDiversionOutcome::Failed;
        }
        mirror.state.hotbarMirrored = true;
        ++mirror.state.diverted;
        return HudDiversionOutcome::Diverted;
    }
    default:
        return HudDiversionOutcome::FallThrough;
    }
}

void backfillHeldMaps(Context& c, WorldGuard g, std::shared_ptr<ReplayPlayerCache> const& cache, Player& player) {
    auto const runtimeId = player.getRuntimeID().rawID;
    auto const mainHand  = heldMapId(player.getCarriedItem());
    auto const offHand   = heldMapId(player.getOffhandSlot());
    MapTracker::Hands requests;
    {
        std::lock_guard lock(skinCacheMutex);
        if (skinCacheGuard != g || playerCache != cache) return;
        requests = core::replay::updateReplayHeldMaps(cache->heldMaps, runtimeId, mainHand, offHand, false);
        if (!requests[0] && !requests[1]) return;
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
    using Step  = core::replay::ReplayDispatchStep;
    auto const route = core::replay::classifyReplayPacketRoute(id);
    if (route == Route::RejectInvalid) return invalid(__func__);
    auto const type = static_cast<MinecraftPacketIds>(id);
    auto packet = decode(type, payload);
    if (!packet) return invalid(__func__);
    bool const removeActor = route == Route::Standard && core::replay::shouldEvictHeldMapOnPacket(id);
    auto const steps = core::replay::replayDispatchOrder(route, removeActor);
    if (steps.empty()) return invalid(__func__);

    std::shared_ptr<ReplayPlayerCache> cache;
    std::optional<ActorRuntimeID>      equipmentTarget;
    std::optional<uint64_t>            removalRuntimeId;
    ActorRuntimeID                     runtimeId{};
    mce::UUID                          uuid{};
    std::string                        name;
    PlayerListBatch                    listBatch;
    SkinCache::Batch                   skinBatch;
    Level*                             mapLevel = nullptr;
    LocalPlayer*                       self     = nullptr;
    Status                             status   = okStatus();
    bool const keepPacketAfterDispatch = route == Route::PlayerSkin || route == Route::MapData;
    bool       divertedHudPacket       = false;

    if (route == Route::SetActorData) {
        runtimeId = static_cast<SetActorDataPacket const&>(*packet).mId;
        cache     = replayPlayers(g);
    }

    for (auto const step : steps) {
        switch (step) {
        case Step::ObserveHotbar:
            if (type == MinecraftPacketIds::InventorySlot || type == MinecraftPacketIds::InventoryContent
                || type == MinecraftPacketIds::PlayerHotbar) {
                if (auto mirror = activeNonRecorderHudMirror(c)) {
                    auto const outcome = divertRecordedHudPacket(*packet, payload, *local(), *mirror);
                    if (outcome == core::replay::HudDiversionOutcome::Failed) return invalid(__func__);
                    divertedHudPacket = (outcome == core::replay::HudDiversionOutcome::Diverted);
                }
            }
            cache = replayPlayers(g);
            if (type == MinecraftPacketIds::PlayerEquipment) {
                auto const& equipment = static_cast<MobEquipmentPacket const&>(*packet);
                equipmentTarget = *equipment.mRuntimeId;
                int const         slot      = equipment.mSelectedSlot;
                ContainerID const container = equipment.mContainerId;
                if (core::replay::shouldObserveReplayHotbarSlot(id, static_cast<uint8_t>(container), slot)) {
                    core::replay::PacketStreamer::observeEntityHotbarSlot(
                        equipmentTarget->rawID, static_cast<uint8_t>(slot)
                    );
                }
            }
            break;
        case Step::PreparePlayer: {
            auto& addPlayer = static_cast<AddPlayerPacket&>(*packet);
            sanitizeReplayPlayer(addPlayer);
            runtimeId = *addPlayer.mRuntimeId;
            uuid      = *addPlayer.mUuid;
            cache     = replayPlayers(g);
            name      = core::protocol::isValidPlayerNametag(*addPlayer.mName) ? *addPlayer.mName
                                                                               : cache->lookupName(uuid);
            break;
        }
        case Step::StageList:
            cache     = replayPlayers(g);
            listBatch = sanitizeReplayList(static_cast<PlayerListPacket&>(*packet), cache->skins);
            break;
        case Step::StageSkin: {
            auto& update = static_cast<PlayerSkinPacket&>(*packet);
            auto& skin   = *update.mSkin;
            if (!hasUsableReplaySkin(skin)) return okStatus();
            trustReplaySkin(skin);
            cache = replayPlayers(g);
            stageReplaySkin(cache->skins, skinBatch, *update.mUUID, skin);
            break;
        }
        case Step::ResolveRemoval: {
            // RemoveActor carries a unique ID; resolve the runtime key before native dispatch removes the actor.
            auto const uid = core::protocol::parseRemoveActorUniqueId(payload);
            if (!uid) return dispatch(c, std::move(packet));
            auto* actor = local()->getLevel().fetchEntity(ActorUniqueID{*uid}, false);
            if (!actor) return dispatch(c, std::move(packet));
            removalRuntimeId = actor->getRuntimeID().rawID;
            cache            = replayPlayers(g);
            break;
        }
        case Step::RestoreMapBefore:
            mapLevel = &local()->getLevel();
            restoreReplayMap(*mapLevel, static_cast<ClientboundMapItemDataPacket&>(*packet), false);
            break;
        case Step::Dispatch:
            if (divertedHudPacket) break;
            status = keepPacketAfterDispatch ? dispatch(c, packet) : dispatch(c, std::move(packet));
            if (!isOk(status)) return status;
            break;
        case Step::Revalidate:
            WORLD_GUARD();
            if (route != Route::Standard) {
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
            }
            break;
        case Step::EvictHeldMap:
            if (route == Route::AddPlayer) {
                if (core::replay::shouldEvictHeldMapOnPacket(id)) evictHeldMaps(g, cache, runtimeId.rawID);
            } else if (removalRuntimeId) {
                evictHeldMaps(g, cache, *removalRuntimeId);
            }
            break;
        case Step::CommitSkins:
            if (route == Route::PlayerList) {
                auto const keys = listBatch.skins.stagedAddKeys();
                listBatch.added.clear();
                listBatch.added.reserve(keys.size());
                for (auto const& key : keys) listBatch.added.push_back(std::bit_cast<mce::UUID>(key));
                cache->skins.commitBatch(std::move(listBatch.skins));
            } else {
                cache->skins.commitBatch(std::move(skinBatch));
            }
            break;
        case Step::CommitNames:
            if (route == Route::AddPlayer) {
                if (core::protocol::isValidPlayerNametag(name)) cache->rememberName(uuid, name);
            } else if (route == Route::PlayerList) {
                for (auto const& [entryUuid, entryName] : listBatch.names) {
                    if (entryName.empty()) cache->names.erase(nameKey(entryUuid));
                    else cache->rememberName(entryUuid, entryName);
                }
            }
            break;
        case Step::RepairNametag:
            if (route == Route::AddPlayer) {
                WORLD_GUARD();
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
                if (auto* actor = self->getLevel().getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
                    auto& player = static_cast<Player&>(*actor);
                    if (player.getUuid() == uuid && &player != self) repairReplayNametag(player, name);
                }
            } else if (route == Route::SetActorData) {
                WORLD_GUARD();
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
                if (auto* actor = self->getLevel().getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
                    auto& player = static_cast<Player&>(*actor);
                    if (&player != self) repairReplayNametag(player, cache->lookupName(player.getUuid()));
                }
            } else if (route == Route::PlayerList) {
                for (auto const& entryUuid : listBatch.added) {
                    WORLD_GUARD();
                    self = replayLocalAfterDispatch(g, cache);
                    if (!self) return stale(__func__);
                    if (auto* player = self->getLevel().getPlayer(entryUuid); player && player != self) {
                        repairReplayNametag(*player, cache->lookupName(entryUuid));
                    }
                }
            }
            break;
        case Step::ApplySkin:
            if (route == Route::AddPlayer) {
                WORLD_GUARD();
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
                auto& level = self->getLevel();
                if (auto* actor = level.getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
                    auto& player = static_cast<Player&>(*actor);
                    if (player.getUuid() == uuid && &player != self) {
                        applyListedSkin(level, player, &player == self, uuid, cache->skins);
                    }
                }
            } else if (route == Route::PlayerList) {
                for (auto const& entryUuid : listBatch.added) {
                    WORLD_GUARD();
                    self = replayLocalAfterDispatch(g, cache);
                    if (!self) return stale(__func__);
                    auto& level = self->getLevel();
                    if (auto* player = level.getPlayer(entryUuid); player && player != self) {
                        applyListedSkin(level, *player, player == self, entryUuid, cache->skins);
                    }
                }
            } else if (route == Route::PlayerSkin) {
                WORLD_GUARD();
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
                auto& update = static_cast<PlayerSkinPacket&>(*packet);
                if (auto* player = self->getLevel().getPlayer(*update.mUUID); player && player != self) {
                    applyReplaySkin(*player, player == self, *update.mSkin, isLivePersonaPlayer(*player));
                }
            }
            break;
        case Step::BackfillMaps:
            if (route == Route::EquipmentAndMap) {
                WORLD_GUARD();
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
                auto* actor = equipmentTarget ? self->getLevel().getRuntimeEntity(*equipmentTarget, false) : self;
                if (actor && actor->isPlayer()) backfillHeldMaps(c, g, cache, static_cast<Player&>(*actor));
            } else if (route == Route::AddPlayer) {
                WORLD_GUARD();
                self = replayLocalAfterDispatch(g, cache);
                if (!self) return stale(__func__);
                if (auto* actor = self->getLevel().getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
                    auto& player = static_cast<Player&>(*actor);
                    if (player.getUuid() == uuid) backfillHeldMaps(c, g, cache, player);
                }
            }
            break;
        case Step::RestoreMapAfter:
            restoreReplayMap(*mapLevel, static_cast<ClientboundMapItemDataPacket&>(*packet), true);
            break;
        }
    }
    return status;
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
