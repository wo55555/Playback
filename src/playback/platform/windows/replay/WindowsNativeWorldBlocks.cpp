#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"

#include "playback/core/format/PlaybackMeta.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/ports/PortLogger.h"
#include "playback/ports/ZipArchive.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/model/GeometryGroup.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/nbt/IntTag.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/resources/MinEngineVersion.h"
#include "mc/resources/ResourcePackManager.h"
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

#include <cstddef>
#include <functional>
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

bool WindowsNativeWorldLaunch::prepareRecordedBlockRegistry(ConfigurationPackets packets, std::string* error) {
    if (error) error->clear();
    std::lock_guard lock(mRecordedBlockRegistryMutex);

    // The new archive is still staged here; the published session may describe the previous replay.
    if (!mReplayFilePath.empty()) {
        constexpr std::size_t maxMetadataBytes = 4u * 1024u * 1024u;
        try {
            auto const metadata = ports::zipArchive().readEntry(mReplayFilePath, "metadata.json", maxMetadataBytes);
            if (!metadata
                || core::format::PlaybackMeta::fromJson(*metadata).compatibilityWithRuntime()
                       != core::format::ReplayCompatibilityMode::SameProtocol) {
                mReplayStartGame.reset();
                mRecordedBlockRegistryApplied = false;
                ports::portLogger().debug("Skipping recorded block registry for unknown or foreign protocol");
                return true;
            }
        } catch (std::exception const& exception) {
            mReplayStartGame.reset();
            mRecordedBlockRegistryApplied = false;
            ports::portLogger().warn("Skipping recorded block registry: {}", exception.what());
            return true;
        }
    }

    // prepareStartGame resets the applied flag when it publishes a new packet. Never rearm a consumed packet.
    return mReplayStartGame || prepareStartGame(packets, error);
}

void WindowsNativeWorldLaunch::applyRecordedBlockRegistry() {
    // The two loading hooks must share the lock through registration and palette rebuild.
    std::lock_guard lock(mRecordedBlockRegistryMutex);
    auto const      threadId = std::hash<std::thread::id>{}(std::this_thread::get_id());
    if (mRecordedBlockRegistryApplied) {
        ports::portLogger().debug("Recorded block registry already applied (t{})", threadId);
        return;
    }
    auto startGame = mReplayStartGame;
    if (!startGame) return;
    mRecordedBlockRegistryApplied = true;
    ports::portLogger().debug("Applying recorded block registry (t{})", threadId);

    auto const& properties = *startGame->mBlockProperties;
    if (properties.empty()) {
        ports::portLogger().debug("Recorded StartGame carries no block properties");
        return;
    }

    try {
        auto level = game::serverLevel();
        if (!level) throw std::runtime_error("Level is unavailable");
        level->initializeBlockDefinitionGroup();

        auto* definitions = level->getBlockDefinitions();
        if (!definitions) throw std::runtime_error("Block definitions are unavailable");
        auto& registry = BlockTypeRegistry::get();

        // The registry exposes no updater version accessor, so read it back from a vanilla permutation.
        std::optional<unsigned int> updaterVersion;
        for (auto const& [blockName, blockType] : *registry.mBlockLookupMap) {
            if (updaterVersion) break;
            if (!blockType) continue;
            for (auto const& permutation : *blockType->mBlockPermutations) {
                if (!permutation) continue;
                auto const& serializationId = permutation->mSerializationId;
                if (!serializationId->contains("version", Tag::Type::Int)) continue;
                updaterVersion = static_cast<unsigned int>(serializationId->at("version").get<IntTag>().data);
                break;
            }
        }
        if (!updaterVersion) throw std::runtime_error("Unable to resolve the block updater version");

        auto const preloadedGeometry = preloadRecordedBlockGeometry(properties);
        definitions->digestServerBlockProperties(properties);

        std::vector<std::string>            propertyNames;
        std::vector<BlockDefinition const*> newlyRegisteredDefinitions;
        propertyNames.reserve(properties.size());
        for (auto const& property : properties) {
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
            auto const& name = *property.mName;
#else
            auto const& name = property.first;
#endif
            propertyNames.push_back(name);
            if (registry.lookupByName(HashedString{name}, false)) continue;

            auto const  entry      = definitions->mBlockDefinitions->find(name);
            auto const* definition = entry == definitions->mBlockDefinitions->end() ? nullptr : entry->second.get();
            if (!definition) continue;

            auto blockType = definitions->registerDataDrivenBlock(definition->mDescription);
            if (!blockType) continue;
            blockType->createBlockPermutations(*updaterVersion);
            definitions->initBlockTypeFromDefinition(*blockType, *definition);
            newlyRegisteredDefinitions.push_back(definition);
        }

        auto const injectedVisuals = injectRecordedBlockMaterialComponents(properties);
        // Only new blocks still allow component modification, and only until storage is finalized.
        for (auto const* definition : newlyRegisteredDefinitions) {
            definitions->initializeBlockFromDefinition(*definition, *level);
        }
        game::compat::setupDirectAccessBlocksIfSupported(registry);
        registry.finalizeBlockComponentStorage();
        game::compat::rebuildBlockPaletteFromDefinitions(*level, registry, propertyNames);

        ports::portLogger().debug(
            "Registered {} recorded custom block types (geometry={}, visuals={})",
            newlyRegisteredDefinitions.size(),
            preloadedGeometry,
            injectedVisuals
        );
    } catch (std::exception const& exception) {
        ports::portLogger().error("Unable to register recorded custom blocks: {}", exception.what());
    } catch (...) {
        ports::portLogger().error("Unable to register recorded custom blocks");
    }
}

std::size_t
WindowsNativeWorldLaunch::preloadRecordedBlockGeometry(std::vector<RecordedBlockProperty> const& properties) {
    auto client = game::clientInstance();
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
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
        auto const& tag = *property.mTag;
#else
        auto const& tag = property.second;
#endif
        for (auto const& [key, value] : tag) collectGeometryNames(value);
    }

    std::size_t loaded = 0;
    for (auto const& path : geometryPaths) {
        std::string content;
        if (!resourceManager.load(ResourceLocation{Core::PathView{path}}, content)) continue;
        geometry->loadModelPackFromStringSync(path, content, minEngineVersion);
        ++loaded;
    }
    return loaded;
}

std::size_t
WindowsNativeWorldLaunch::injectRecordedBlockMaterialComponents(std::vector<RecordedBlockProperty> const& properties) {
    auto level = game::serverLevel();
    if (!level) return 0;

    auto* definitions = level->getBlockDefinitions();
    if (!definitions) return 0;
    auto& registry = BlockTypeRegistry::get();

    // Blocks without material_instances fall back to the legacy blocks.json texture aliases.
    std::unordered_map<std::string, std::string> legacyTextures;
    if (auto client = game::clientInstance()) {
        game::compat::forEachBlocksJsonResource(*client, [&](std::string const& content) {
            auto root = nlohmann::ordered_json::parse(content, nullptr, false);
            if (!root.is_object()) return;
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
        });
    }

    std::vector<game::compat::BlockVisualInjectItem> items;
    items.reserve(properties.size());
    for (auto const& property : properties) {
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
        auto const& name = *property.mName;
#else
        auto const& name = property.first;
#endif
        auto const  entry      = definitions->mBlockDefinitions->find(name);
        auto const* definition = entry == definitions->mBlockDefinitions->end() ? nullptr : entry->second.get();
        if (!definition) continue;

        auto const* materialDescription =
            definition->mBaseComponents->getComponentDescription("minecraft:material_instances");
        auto const* geometryDescription = definition->mBaseComponents->getComponentDescription("minecraft:geometry");
        auto        blockType           = registry.lookupByName(HashedString{name}, false);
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

    auto const counts = game::compat::injectBlockVisualComponents(items);
    ports::portLogger().debug("Injected recorded block visuals: material={} legacy={}", counts.modern, counts.legacy);
    return counts.modern + counts.legacy;
}

} // namespace playback::platform::windows::replay
