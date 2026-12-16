#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"

#include "playback/game/Services.h"
#include "playback/game/compat/PackCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/io/ReplayResourcePacks.h"
#include "playback/ports/PlatformHost.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/model/GeometryGroup.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/IntTag.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/PackInfoData.h"
#include "mc/network/packet/PacksInfoData.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/resources/IResourcePackRepository.h"
#include "mc/resources/MinEngineVersion.h"
#include "mc/resources/ResourcePack.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/world/item/registry/ItemRegistryManager.h"
#include "mc/world/item/registry/ItemRegistryRef.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/components/BlockComponentDescription.h"
#include "mc/world/level/block/definition/BlockComponentGroupDescription.h"
#include "mc/world/level/block/definition/BlockDefinition.h"
#include "mc/world/level/block/definition/BlockDefinitionGroup.h"
#include "mc/world/level/block/definition/BlockStateDefinition.h"
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
#include "mc/world/level/block/definition/ServerBlockProperty.h"
#endif
#include "mc/world/level/block/registry/BlockTypeRegistry.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace playback::platform::windows::replay {
using namespace detail;

bool WindowsReplayBackend::prepareReplayResourcePacks(std::vector<core::format::SerializedPacket> const& packets) {
    mReplayResourcePacksInfo.store(nullptr, std::memory_order_release);
    mReplayResourcePackStack.store(nullptr, std::memory_order_release);
    mReplayCachedResourcePacksLoaded       = false;
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;
    mServerResourcePackStatus.store(ports::ServerResourcePackStatus::None, std::memory_order_release);

    auto client = playback::game::clientInstance();
    if (!client) return false;

    auto findPacket = [&packets](MinecraftPacketIds packetId) -> core::format::SerializedPacket const* {
        for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
            if (it->packetId == static_cast<uint16_t>(packetId)) return &*it;
        }
        return nullptr;
    };
    auto decodePacket = [](core::format::SerializedPacket const& serialized) {
        auto packet = MinecraftPackets::createPacket(static_cast<MinecraftPacketIds>(serialized.packetId));
        if (!packet) throw std::runtime_error("Unable to create a recorded resource-pack packet");

        ReadOnlyBinaryStream stream(serialized.payload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error(
                std::format("Unable to decode recorded resource-pack packet {}", serialized.packetId)
            );
        }
        return packet;
    };

    auto const* serializedInfo  = findPacket(MinecraftPacketIds::ResourcePacksInfo);
    auto const* serializedStack = findPacket(MinecraftPacketIds::ResourcePackStack);

    bool                                     decodeFailed = false;
    std::shared_ptr<ResourcePacksInfoPacket> info;
    if (serializedInfo) {
        try {
            info = std::static_pointer_cast<ResourcePacksInfoPacket>(decodePacket(*serializedInfo));
            if (!game::compat::resourcePacksOf(*info).empty()) mReplayHasServerResourcePacks = true;
        } catch (std::exception const& exception) {
            if (!isCrossVersionMode()) throw;
            decodeFailed = true;
            getLogger().warn(
                "Dropping incompatible recorded ResourcePacksInfo packet in cross-version mode: {}",
                exception.what()
            );
            recordDroppedPacket();
        }
    }

    std::shared_ptr<ResourcePackStackPacket> stack;
    if (serializedStack) {
        try {
            stack = std::static_pointer_cast<ResourcePackStackPacket>(decodePacket(*serializedStack));
            if (!stack->mTexturePackIdsAndVersions->empty()) mReplayHasServerResourcePacks = true;
        } catch (std::exception const& exception) {
            if (!isCrossVersionMode()) throw;
            decodeFailed = true;
            getLogger().warn(
                "Dropping incompatible recorded ResourcePackStack packet in cross-version mode: {}",
                exception.what()
            );
            recordDroppedPacket();
        }
    }

    bool const disabled                    = ports::platformHost().config().replay.disableServerResourcePacks;
    mLoadedWithServerResourcePacksDisabled = disabled;
    if (disabled) {
        if (mReplayHasServerResourcePacks) {
            mServerResourcePackStatus.store(ports::ServerResourcePackStatus::Skipped, std::memory_order_release);
        }
        getLogger().debug(
            "Skipping recorded server resource packs (disabled by config, replayHasPacks={})",
            mReplayHasServerResourcePacks
        );
        return true;
    }

    bool  mountFailed = false;
    auto& repository  = client->getResourcePackRepository();
    if (info) {
        auto keys                        = game::compat::collectPacksInfoKeys(*info);
        mReplayCachedResourcePacksLoaded = true;
        repository.addCachedResourcePacks(&keys);
        // Packs embedded in the replay take over from the local download cache; old replays keep using the cache.
        try {
            mMountedReplayPacks = io::packs::mountReplayPacks(repository, *info, mReplayFilePath);
        } catch (std::exception const& exception) {
            mountFailed = true;
            getLogger().warn("Unable to mount embedded resource packs, using the local cache: {}", exception.what());
        }
    }

    if (!stack || !info) {
        if (mReplayHasServerResourcePacks || decodeFailed) {
            mServerResourcePackStatus.store(ports::ServerResourcePackStatus::Failed, std::memory_order_release);
        }
        return true;
    }
    mReplayResourcePacksInfo.store(std::move(info), std::memory_order_release);
    mReplayResourcePackStack.store(std::move(stack), std::memory_order_release);
    if (mReplayHasServerResourcePacks) {
        mServerResourcePackStatus.store(
            mountFailed ? ports::ServerResourcePackStatus::Failed : ports::ServerResourcePackStatus::Loaded,
            std::memory_order_release
        );
    }
    return true;
}

void WindowsReplayBackend::prepareRecordedBlockRegistry(std::vector<core::format::SerializedPacket> const& packets) {
    mReplayStartGame.reset();
    mRecordedBlockRegistryApplied = false;

    if (isCrossVersionMode()) {
        getLogger().debug("Skipping foreign recorded block registry in cross-version mode");
        return;
    }

    core::format::SerializedPacket const* serialized = nullptr;
    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (it->packetId == static_cast<uint16_t>(MinecraftPacketIds::StartGame)) {
            serialized = &*it;
            break;
        }
    }
    if (!serialized) {
        getLogger().debug("Replay contains no recorded StartGame packet; custom blocks stay unregistered");
        return;
    }

    try {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::StartGame);
        if (!packet) throw std::runtime_error("Unable to create a recorded StartGame packet");

        ReadOnlyBinaryStream stream(serialized->payload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error("Unable to decode the recorded StartGame packet");
        }

        auto startGame = std::static_pointer_cast<StartGamePacket>(packet);
        getLogger().debug("Replay carries {} recorded block properties", startGame->mBlockProperties->size());
        mReplayStartGame = std::move(startGame);
    } catch (std::exception const& exception) {
        getLogger().error("Unable to prepare the recorded block registry: {}", exception.what());
    } catch (...) {
        getLogger().error("Unable to prepare the recorded block registry");
    }
}

void WindowsReplayBackend::prepareRecordedItemRegistry(std::vector<core::format::SerializedPacket> const& packets) {
    std::lock_guard lock(mReplayItemRegistryMutex);
    mReplayItemRegistryPayload.clear();
    mRecordedItemRegistryApplied.store(false, std::memory_order_release);

    if (isCrossVersionMode()) {
        getLogger().debug("Skipping foreign recorded item registry in cross-version mode");
        return;
    }

    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (it->packetId != static_cast<uint16_t>(MinecraftPacketIds::ItemRegistryPacket)) continue;
        mReplayItemRegistryPayload = it->payload;
        return;
    }
    getLogger().warn("Replay has no item registry; custom items in this recording stay unresolved");
}

bool WindowsReplayBackend::hasRecordedItemRegistry() const {
    std::lock_guard lock(mReplayItemRegistryMutex);
    return !mReplayItemRegistryPayload.empty();
}

std::shared_ptr<ItemRegistryPacket const> WindowsReplayBackend::takeRecordedItemRegistry() {
    if (isCrossVersionMode()) {
        std::lock_guard lock(mReplayItemRegistryMutex);
        mReplayItemRegistryPayload.clear();
        getLogger().debug("Skipping foreign recorded item registry in cross-version mode");
        return nullptr;
    }
    std::string payload;
    {
        std::lock_guard lock(mReplayItemRegistryMutex);
        payload.swap(mReplayItemRegistryPayload);
    }
    if (payload.empty()) return nullptr;

    auto restore = [&] {
        std::lock_guard lock(mReplayItemRegistryMutex);
        if (mReplayItemRegistryPayload.empty()) mReplayItemRegistryPayload = std::move(payload);
    };
    auto decode = [&]() -> std::shared_ptr<ItemRegistryPacket const> {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ItemRegistryPacket);
        if (!packet) throw std::runtime_error("Unable to create a recorded item registry packet");

        ReadOnlyBinaryStream stream(payload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error("Unable to decode the recorded item registry");
        }
        mRecordedItemRegistryApplied.store(true, std::memory_order_release);
        return std::static_pointer_cast<ItemRegistryPacket const>(std::move(packet));
    };

    // ItemRegistryPacket::read locks the thread-local item registry and asserts when that lock fails. Replay start
    // is still the main menu, so the bytes stay stored until this hook. The join dispatcher has already installed
    // that registry; if it has not, keep the bytes for a later packet instead of crashing.
    try {
        if (ItemRegistryManager::getItemRegistry().mWeakRegistry.expired()) {
            auto client = playback::game::clientInstance();
            if (!client) {
                restore();
                getLogger().error("Unable to decode the recorded item registry because the client is unavailable");
                return nullptr;
            }
            auto registry = client->getItemRegistry();
            if (registry.mWeakRegistry.expired()) {
                restore();
                getLogger().error(
                    "Unable to decode the recorded item registry because the client item registry is not ready"
                );
                return nullptr;
            }
            ItemRegistryManager::ScopedItemRegistry scope(registry.mWeakRegistry);
            return decode();
        }
        return decode();
    } catch (std::exception const& exception) {
        getLogger().error("Unable to prepare the recorded item registry: {}", exception.what());
    } catch (...) {
        getLogger().error("Unable to prepare the recorded item registry");
    }
    return nullptr;
}

void WindowsReplayBackend::logRecordedItemRegistryApplied(ItemRegistryPacket const& packet) const {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto const registry = client->getItemRegistry();
    // lookupByName locks the ref and asserts when it is empty.
    if (registry.mWeakRegistry.expired()) return;

    int custom   = 0;
    int resolved = 0;
    for (auto const& item : *packet.mItems) {
        auto const& name = item.mName->getString();
        if (name.starts_with("minecraft:")) continue;
        ++custom;
        if (registry.lookupByName(HashedString{name})) ++resolved;
    }
    getLogger()
        .info("Registered recorded item ids items={} custom={} resolved={}", packet.mItems->size(), custom, resolved);
}

void WindowsReplayBackend::applyRecordedBlockRegistry() {
    // The check and the registration share a lock so the two hooks cannot both register.
    std::lock_guard lock(mRecordedBlockRegistryMutex);
    auto const      threadId = std::hash<std::thread::id>{}(std::this_thread::get_id());
    if (mRecordedBlockRegistryApplied) {
        getLogger().debug("Recorded block registry already applied (t{})", threadId);
        return;
    }
    auto startGame = mReplayStartGame;
    if (!startGame) return;
    getLogger().debug("Applying recorded block registry (t{})", threadId);
    mRecordedBlockRegistryApplied = true;

    auto& properties = *startGame->mBlockProperties;
    if (properties.empty()) {
        getLogger().debug("Recorded StartGame carries no block properties");
        return;
    }

    auto const propertyName = [](auto const& property) -> std::string const& {
        if constexpr (requires { property.mName; }) {
            return *property.mName;
        } else {
            return property.first;
        }
    };

    try {
        auto level = playback::game::serverLevel();
        if (!level) throw std::runtime_error("Level is unavailable");
        level->initializeBlockDefinitionGroup();

        auto* definitions = level->getBlockDefinitions();
        if (!definitions) throw std::runtime_error("Block definitions are unavailable");

        auto& registry = BlockTypeRegistry::get();

        // The registry exposes no updater version accessor, so read it back from a vanilla permutation.
        std::optional<uint> updaterVersion;
        for (auto const& [blockName, blockType] : *registry.mBlockLookupMap) {
            if (updaterVersion) break;
            if (!blockType) continue;
            for (auto const& permutation : *blockType->mBlockPermutations) {
                if (!permutation) continue;
                auto const& serializationId = permutation->mSerializationId;
                if (!serializationId->contains("version", Tag::Type::Int)) continue;
                updaterVersion = static_cast<uint>(serializationId->at("version").get<IntTag>().data);
                break;
            }
        }
        if (!updaterVersion) throw std::runtime_error("Unable to resolve the block updater version");

        auto const preloadedGeometry = preloadRecordedBlockGeometry(properties);
        definitions->digestServerBlockProperties(properties);

        auto findDefinition = [definitions](std::string const& name) -> BlockDefinition const* {
            auto const entry = definitions->mBlockDefinitions->find(name);
            return entry == definitions->mBlockDefinitions->end() ? nullptr : entry->second.get();
        };

        size_t                              registered = 0;
        std::vector<BlockDefinition const*> newlyRegisteredDefinitions;
        for (auto const& property : properties) {
            auto const& name = propertyName(property);
            // Blocks the client already has are kept; only the recording's custom blocks are registered here.
            if (registry.lookupByName(HashedString{name}, false)) continue;

            auto const* definition = findDefinition(name);
            if (!definition) continue;

            auto blockType = definitions->registerDataDrivenBlock(definition->mDescription);
            if (!blockType) continue;

            blockType->createBlockPermutations(*updaterVersion);
            definitions->initBlockTypeFromDefinition(*blockType, *definition);
            newlyRegisteredDefinitions.push_back(definition);
            ++registered;
        }

        auto const injectedVisuals = injectRecordedBlockMaterialComponents(properties);

        // Component descriptions require mAllowModifyingComponents == true, so initialize newly registered blocks
        // (and never already-finalized vanilla/prior blocks) before finalizeBlockComponentStorage() locks them.
        for (auto const* definition : newlyRegisteredDefinitions) {
            definitions->initializeBlockFromDefinition(*definition, *level);
        }

        game::compat::setupDirectAccessBlocksIfSupported(registry);
        registry.finalizeBlockComponentStorage();

        std::vector<std::string> propertyNames;
        propertyNames.reserve(properties.size());
        for (auto const& property : properties) {
            propertyNames.push_back(propertyName(property));
        }
        game::compat::rebuildBlockPaletteFromDefinitions(*level, registry, propertyNames);

        getLogger().debug(
            "Registered {} recorded custom block types (geometry={}, visuals={})",
            registered,
            preloadedGeometry,
            injectedVisuals
        );
    } catch (std::exception const& exception) {
        getLogger().error("Unable to register recorded custom blocks: {}", exception.what());
    } catch (...) {
        getLogger().error("Unable to register recorded custom blocks");
    }
}

size_t WindowsReplayBackend::preloadRecordedBlockGeometry(std::vector<RecordedBlockProperty> const& properties) {
    auto client = playback::game::clientInstance();
    if (!client) return 0;

    auto                            geometry         = client->getGeometryGroup();
    auto&                           resourceManager  = client->getResourcePackManager();
    auto const                      minEngineVersion = MinEngineVersion::fromString("0.0.0");
    std::unordered_set<std::string> geometryPaths;

    std::function<void(CompoundTagVariant const&)> collectGeometryNames;
    collectGeometryNames = [&](CompoundTagVariant const& value) {
        if (auto const* stringTag = std::get_if<StringTag>(&value.mTagStorage)) {
            auto const& geometryName = static_cast<std::string const&>(*stringTag);
            auto const  marker       = geometryName.find(".block.");
            if (!geometryName.starts_with("geometry.") || marker == std::string::npos) return;

            auto path  = std::string{"models/blocks/"};
            path      += geometryName.substr(9, marker - 9);
            path      += '/';
            path      += geometryName.substr(marker + 7);
            for (auto& character : path) {
                if (character == '.') character = '_';
            }
            path += ".geometry.json";
            geometryPaths.insert(std::move(path));
            return;
        }
        if (auto const* compound = std::get_if<CompoundTag>(&value.mTagStorage)) {
            for (auto const& [key, nested] : *compound) collectGeometryNames(nested);
        }
    };

    for (auto const& property : properties) {
        auto const& tag = [](auto const& prop) -> CompoundTag const& {
            if constexpr (requires { prop.mTag; }) {
                return *prop.mTag;
            } else {
                return prop.second;
            }
        }(property);
        for (auto const& [key, value] : tag) collectGeometryNames(value);
    }

    size_t loaded = 0;
    for (auto const& path : geometryPaths) {
        std::string content;
        if (!resourceManager.load(ResourceLocation{Core::PathView{path}}, content)) continue;
        geometry->loadModelPackFromStringSync(path, content, minEngineVersion);
        ++loaded;
    }
    return loaded;
}

size_t
WindowsReplayBackend::injectRecordedBlockMaterialComponents(std::vector<RecordedBlockProperty> const& properties) {
    auto level = playback::game::serverLevel();
    if (!level) return 0;

    auto* definitions = level->getBlockDefinitions();
    if (!definitions) return 0;

    auto& registry = BlockTypeRegistry::get();

    // Blocks without material_instances fall back to the legacy blocks.json texture aliases.
    std::unordered_map<std::string, std::string> legacyTextures;
    if (auto client = playback::game::clientInstance()) {
        auto collectLegacyTextures = [&](std::string const& content) {
            auto root = nlohmann::ordered_json::parse(content, nullptr, false);
            if (root.is_object()) {
                for (auto const& [blockName, value] : root.items()) {
                    if (!value.is_object()) continue;
                    auto const textures = value.find("textures");
                    if (textures == value.end()) continue;

                    std::string texture;
                    if (textures->is_string()) {
                        texture = textures->get<std::string>();
                    } else if (textures->is_object()) {
                        for (auto const& face : {"north", "up", "south", "east", "west", "down"}) {
                            auto const faceTexture = textures->find(face);
                            if (faceTexture != textures->end() && faceTexture->is_string()) {
                                texture = faceTexture->get<std::string>();
                                break;
                            }
                        }
                    }
                    if (!texture.empty()) legacyTextures.emplace(blockName, std::move(texture));
                }
            }
        };
        game::compat::forEachBlocksJsonResource(*client, collectLegacyTextures);
    }

    std::vector<game::compat::BlockVisualInjectItem> items;
    items.reserve(properties.size());
    for (auto const& property : properties) {
        auto const& name = [](auto const& prop) -> std::string const& {
            if constexpr (requires { prop.mName; }) {
                return *prop.mName;
            } else {
                return prop.first;
            }
        }(property);
        auto const  entry      = definitions->mBlockDefinitions->find(name);
        auto const* definition = entry == definitions->mBlockDefinitions->end() ? nullptr : entry->second.get();
        if (!definition) continue;

        auto const* materialDescription =
            definition->mBaseComponents->getComponentDescription("minecraft:material_instances");
        auto const* geometryDescription = definition->mBaseComponents->getComponentDescription("minecraft:geometry");

        auto blockType = registry.lookupByName(HashedString{name}, false);
        if (!blockType) continue;

        auto const legacy = legacyTextures.find(name);
        if (!materialDescription && legacy == legacyTextures.end()) continue;

        items.push_back(
            game::compat::BlockVisualInjectItem{
                &const_cast<BlockType&>(*blockType),
                materialDescription,
                geometryDescription,
                legacy != legacyTextures.end() ? &legacy->second : nullptr,
            }
        );
    }

    // Init layer only: the engine's rendering pass skips blocks whose Rendering layer is already marked.
    auto const counts = game::compat::injectBlockVisualComponents(items);
    getLogger().debug("Injected recorded block visuals: material={} legacy={}", counts.modern, counts.legacy);
    return counts.modern + counts.legacy;
}

void WindowsReplayBackend::releaseReplayResourcePacks() {
    mReplayResourcePacksInfo.store(nullptr, std::memory_order_release);
    mReplayResourcePackStack.store(nullptr, std::memory_order_release);
    mServerResourcePackStatus.store(ports::ServerResourcePackStatus::None, std::memory_order_release);
    if (!mReplayCachedResourcePacksLoaded) return;
    mReplayCachedResourcePacksLoaded = false;

    if (auto client = playback::game::clientInstance()) {
        try {
            client->getResourcePackRepository().removePacksLoadedFromCache();
        } catch (std::exception const& exception) {
            getLogger().error("Unable to release replay resource packs loaded from cache: {}", exception.what());
        } catch (...) {
            getLogger().error("Unable to release replay resource packs loaded from cache");
        }
    }
    // The cache sources pointing at the mount are gone now, so its files can be deleted.
    if (mMountedReplayPacks) {
        io::packs::removeMountedPacks(*mMountedReplayPacks);
        mMountedReplayPacks.reset();
    }
}

} // namespace playback::platform::windows::replay
