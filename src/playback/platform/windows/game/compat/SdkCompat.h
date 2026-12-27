#pragma once

#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/item/ItemStack.h"
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
#include "mc/world/level/block/definition/ServerBlockProperty.h"
#endif

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

class Actor;
class Attribute;
class AttributeInstance;
class BlockComponentDescription;
class BlockPalette;
class BlockType;
class BlockTypeRegistry;
class ClientInstance;
class GameRules;
class IPacketHandlerDispatcher;
class Level;
class NetworkItemStackDescriptor;
class Packet;
class ResourcePack;
class ResourcePackRepository;

namespace playback::game::compat {

// Current Minecraft game version string (e.g. "1.26.20").
[[nodiscard]] std::string currentGameVersionString();

// Direct client move-packet isolation hooks on SDKs that expose Packet::readNoHeader (26.10-26.50).
// On 26.60+, move-packet isolation happens inside the packet dispatcher hook.
[[nodiscard]] bool hookClientMoveIsolation(bool enable);
[[nodiscard]] bool shouldFilterMovePacketsInDispatcher() noexcept;

struct PacketReadHooksCallbacks {
    void (*wrapDispatcher)(IPacketHandlerDispatcher const* dispatcher);
    void (*onPacketRead)(Packet const* packet, char const* data, std::size_t size, bool ok);
};

// Installs or removes the packet read capture hook (Packet::readNoHeader on 26.10-26.50,
// MinecraftPackets::createPacket + Packet::read vtable wrapping on 26.60+).
[[nodiscard]] bool hookPacketReadCapture(bool enable, PacketReadHooksCallbacks const& callbacks);
[[nodiscard]] bool packetReadPatchesHealthy() noexcept;

// Cache resource pack removal helpers (ResourcePackRepository::_removePacksIf on 26.20-26.50,
// forEachPack + removePacksLoadedFromCache on 26.10 and 26.60+).
void inspectAndRemoveCachePacks(
    ResourcePackRepository&                         repo,
    std::function<bool(ResourcePack const&)> const& predicate
);
void finalizeCachePackRemoval(ResourcePackRepository& repo);

// Attribute instance validation and lookup across BaseAttributeMap::mInvalidInstance changes.
[[nodiscard]] bool                     isValidAttributeInstance(AttributeInstance const* ptr);
[[nodiscard]] AttributeInstance const* findActorAttributeInstance(Actor& actor, Attribute const& attribute);

// Trusted default serialized skin construction.
[[nodiscard]] SerializedSkinRef createTrustedDefaultSkin();

// Constructs an ItemStack from a NetworkItemStackDescriptor (ItemStack::fromDescriptor on 26.10-26.50,
// NetworkItemStackDescriptor::getItemStack symbol binding on 26.60).
[[nodiscard]] ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette);

// Resource pack blocks.json enumeration (PackManager::iteratePacks on 26.20+, Repository::forEachPack on 26.10).
void forEachBlocksJsonResource(ClientInstance& client, std::function<void(std::string const&)> const& onContent);

// Custom block registration & visual component injection helpers.
void setupDirectAccessBlocksIfSupported(BlockTypeRegistry& registry);
void rebuildBlockPaletteFromDefinitions(
    Level&                          level,
    BlockTypeRegistry&              registry,
    std::vector<std::string> const& blockNames
);

struct BlockVisualInjectCounts {
    std::size_t modern{};
    std::size_t legacy{};
};

struct BlockVisualInjectItem {
    BlockType*                       blockType{};
    BlockComponentDescription const* materialDescription{};
    BlockComponentDescription const* geometryDescription{};
    std::string const*               legacyTexture{};
};

[[nodiscard]] BlockVisualInjectCounts injectBlockVisualComponents(std::vector<BlockVisualInjectItem> const& items);

// Locks DoDaylightCycle and DoWeatherCycle to false on the replay world's GameRules.
void lockReplayWorldGameRules(GameRules& gameRules);

} // namespace playback::game::compat
