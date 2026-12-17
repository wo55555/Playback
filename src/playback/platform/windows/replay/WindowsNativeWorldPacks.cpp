#include "playback/platform/windows/replay/WindowsNativeWorldLaunch.h"

#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/PackCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/io/ReplayResourcePacks.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/PortLogger.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/deps/core/resource/PackIdVersion.h"
#include "mc/deps/core/string/HashedString.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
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
#include "mc/world/item/registry/ItemRegistryManager.h"
#include "mc/world/item/registry/ItemRegistryRef.h"
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
#include "mc/world/level/block/definition/ServerBlockProperty.h"
#endif

#include <format>
#include <memory>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace playback::platform::windows::replay {
namespace {

bool serverResourcePacksDisabled() {
    return ports::platformHost().withConfigLock([](auto const& cfg) { return cfg.replay.disableServerResourcePacks; });
}

core::format::SerializedPacket const*
lastPacket(WindowsNativeWorldLaunch::ConfigurationPackets packets, MinecraftPacketIds id) {
    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (it->packetId == static_cast<uint16_t>(id)) return &*it;
    }
    return nullptr;
}

IResourcePackRepository* replayPackRepository() noexcept {
    try {
        auto client = game::clientInstance();
        return client ? std::addressof(client->getResourcePackRepository()) : nullptr;
    } catch (...) {
        return nullptr;
    }
}

[[nodiscard]] bool unmountReplayResourcePacks(bool& cached, std::optional<std::filesystem::path>& mounted) {
    if (!cached && !mounted) return true;

    auto* repository = replayPackRepository();
    if (!repository) {
        ports::portLogger().error("Cannot release replay resource packs: client or repository unavailable");
        return false;
    }
    try {
        // The SDK returns void. Only a normal return confirms the cache sources were detached.
        repository->removePacksLoadedFromCache();
    } catch (std::exception const& exception) {
        ports::portLogger().error("Unable to remove replay resource packs from the repository: {}", exception.what());
        return false;
    } catch (...) {
        ports::portLogger().error("Unable to remove replay resource packs from the repository");
        return false;
    }

    cached = false;
    if (mounted) {
        io::packs::removeMountedPacks(*mounted);
        mounted.reset();
    }
    return true;
}

} // namespace

bool WindowsNativeWorldLaunch::areResourcePacksReady() const noexcept { return replayPackRepository() != nullptr; }

ports::ServerResourcePackStatus WindowsNativeWorldLaunch::replayResourcePackStatus() const noexcept {
    return serverResourcePackStatus();
}

bool WindowsNativeWorldLaunch::mountReplayResourcePacks(
    std::filesystem::path const& replayFile,
    ConfigurationPackets         packets,
    std::string*                 error
) {
    if (error) error->clear();
    releaseReplayResourcePacks();
    if (mReplayCachedResourcePacksLoaded || mMountedReplayPacks) {
        if (error) *error = "Unable to release the previous replay resource packs";
        return false;
    }
    mReplayFilePath                        = replayFile;
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;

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

    try {
        std::shared_ptr<ResourcePacksInfoPacket> info;
        if (auto const* serialized = lastPacket(packets, MinecraftPacketIds::ResourcePacksInfo)) {
            info = std::static_pointer_cast<ResourcePacksInfoPacket>(decodePacket(*serialized));
            if (!game::compat::resourcePacksOf(*info).empty()) mReplayHasServerResourcePacks = true;
        }
        std::shared_ptr<ResourcePackStackPacket> stack;
        if (auto const* serialized = lastPacket(packets, MinecraftPacketIds::ResourcePackStack)) {
            stack = std::static_pointer_cast<ResourcePackStackPacket>(decodePacket(*serialized));
            if (!stack->mTexturePackIdsAndVersions->empty()) mReplayHasServerResourcePacks = true;
        }

        if (serverResourcePacksDisabled()) {
            return disableReplayResourcePacks(error);
        }

        auto* repository = replayPackRepository();
        if (!repository) {
            if (error) *error = "Replay resource-pack repository is unavailable";
            mServerResourcePackStatus.store(ports::ServerResourcePackStatus::Unavailable, std::memory_order_release);
            return false;
        }
        if (!mReplayHasServerResourcePacks && core::io::packs::inspectReplayEmbeddedPacks(replayFile)) {
            throw std::runtime_error("Embedded replay resource packs have no recorded pack identities");
        }
        // A recording without packs may omit the entire handshake, but never just one half.
        if (!info && !stack) return true;
        if (!info || !stack) throw std::runtime_error("Incomplete recorded resource-pack handshake");

        if (mReplayHasServerResourcePacks) {
            auto keys                        = game::compat::collectPacksInfoKeys(*info);
            mReplayCachedResourcePacksLoaded = true;
            repository->addCachedResourcePacks(&keys);
            try {
                mMountedReplayPacks = io::packs::mountReplayPacks(*repository, *info, mReplayFilePath);
            } catch (std::exception const& exception) {
                ports::logWarn("Unable to mount embedded resource packs; checking local cache: {}", exception.what());
            }
            // A mount path only tracks extraction ownership. Both sources must satisfy the full stack.
            if (!io::packs::areReplayPacksReady(*repository, *info, stack.get())) {
                throw std::runtime_error("Required replay resource packs are missing from the repository");
            }
        }
        mReplayResourcePacksInfo.store(std::move(info), std::memory_order_release);
        mReplayResourcePackStack.store(std::move(stack), std::memory_order_release);
        if (mReplayHasServerResourcePacks) {
            mServerResourcePackStatus.store(ports::ServerResourcePackStatus::Loaded, std::memory_order_release);
        }
        return true;
    } catch (std::exception const& exception) {
        if (error) *error = exception.what();
    } catch (...) {
        if (error) *error = "Unable to mount replay resource packs";
    }
    releaseReplayResourcePacks();
    mServerResourcePackStatus.store(ports::ServerResourcePackStatus::Failed, std::memory_order_release);
    return false;
}

bool WindowsNativeWorldLaunch::disableReplayResourcePacks(std::string* error) {
    using ports::ServerResourcePackStatus;
    if (error) error->clear();
    auto const previous = serverResourcePackStatus();
    bool const disabled = serverResourcePacksDisabled();
    releaseReplayResourcePacks();
    if (mReplayCachedResourcePacksLoaded || mMountedReplayPacks) {
        if (error) *error = "Unable to disable replay resource packs while they are still mounted";
        return false;
    }
    mLoadedWithServerResourcePacksDisabled = true;
    // The backend also takes this path when the repository probe fails, and on rollback after a failed mount.
    if (!disabled) {
        if (!areResourcePacksReady()) {
            mServerResourcePackStatus.store(ServerResourcePackStatus::Unavailable, std::memory_order_release);
            if (error) *error = "Replay resource-pack repository is unavailable";
            return false;
        }
        if (previous == ServerResourcePackStatus::Failed || previous == ServerResourcePackStatus::Unavailable) {
            mServerResourcePackStatus.store(previous, std::memory_order_release);
            return true;
        }
    }
    if (mReplayHasServerResourcePacks || disabled) {
        mServerResourcePackStatus.store(ServerResourcePackStatus::Skipped, std::memory_order_release);
    }
    return true;
}

std::shared_ptr<ResourcePacksInfoPacket const> WindowsNativeWorldLaunch::getReplayResourcePacksInfo() const {
    return mReplayResourcePacksInfo.load(std::memory_order_acquire);
}

std::shared_ptr<ResourcePackStackPacket const> WindowsNativeWorldLaunch::getReplayResourcePackStack() const {
    return mReplayResourcePackStack.load(std::memory_order_acquire);
}

ports::ServerResourcePackStatus WindowsNativeWorldLaunch::serverResourcePackStatus() const noexcept {
    return mServerResourcePackStatus.load(std::memory_order_acquire);
}

void WindowsNativeWorldLaunch::releaseReplayResourcePacks() {
    if (!unmountReplayResourcePacks(mReplayCachedResourcePacksLoaded, mMountedReplayPacks)) {
        mServerResourcePackStatus.store(ports::ServerResourcePackStatus::Failed, std::memory_order_release);
        return;
    }
    mReplayResourcePacksInfo.store(nullptr, std::memory_order_release);
    mReplayResourcePackStack.store(nullptr, std::memory_order_release);
    mServerResourcePackStatus.store(ports::ServerResourcePackStatus::None, std::memory_order_release);
}

bool WindowsNativeWorldLaunch::prepareStartGame(ConfigurationPackets packets, std::string* error) {
    if (error) error->clear();
    std::lock_guard lock(mRecordedBlockRegistryMutex);
    mReplayStartGame.reset();
    mRecordedBlockRegistryApplied = false;

    auto const* serialized = lastPacket(packets, MinecraftPacketIds::StartGame);
    if (!serialized) {
        ports::portLogger().debug("Replay contains no recorded StartGame packet; custom blocks stay unregistered");
        return true;
    }

    try {
        if (serialized->payload.empty()) throw std::runtime_error("Recorded StartGame packet is empty");
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::StartGame);
        if (!packet) throw std::runtime_error("Unable to create a recorded StartGame packet");

        ReadOnlyBinaryStream stream(serialized->payload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) {
            throw std::runtime_error("Unable to decode the recorded StartGame packet");
        }

        auto startGame = std::static_pointer_cast<StartGamePacket>(std::move(packet));
        std::unordered_set<std::string_view> names;
        for (auto const& property : *startGame->mBlockProperties) {
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
            auto const& name = *property.mName;
#else
            auto const& name = property.first;
#endif
            if (name.empty() || name.find('\0') != std::string::npos || !names.emplace(name).second) {
                throw std::runtime_error("Recorded StartGame packet contains an invalid or duplicate block name");
            }
        }
        ports::portLogger().debug("Replay carries {} recorded block properties", startGame->mBlockProperties->size());
        mReplayStartGame = std::move(startGame);
        return true;
    } catch (std::exception const& exception) {
        if (error) *error = exception.what();
        ports::portLogger().error("Unable to prepare the recorded StartGame packet: {}", exception.what());
    } catch (...) {
        if (error) *error = "Unable to prepare the recorded StartGame packet";
        ports::portLogger().error("Unable to prepare the recorded StartGame packet");
    }
    return false;
}

bool WindowsNativeWorldLaunch::prepareRecordedItemRegistry(ConfigurationPackets packets, std::string* error) {
    if (error) error->clear();
    std::lock_guard lock(mReplayItemRegistryMutex);
    mReplayItemRegistryPayload.clear();
    mRecordedItemRegistryApplied.store(false, std::memory_order_release);
    if (auto const* serialized = lastPacket(packets, MinecraftPacketIds::ItemRegistryPacket)) {
        mReplayItemRegistryPayload = serialized->payload;
    } else {
        ports::portLogger().warn("Replay has no item registry; custom items in this recording stay unresolved");
    }
    return true;
}

bool WindowsNativeWorldLaunch::hasRecordedItemRegistry() const noexcept {
    std::lock_guard lock(mReplayItemRegistryMutex);
    return !mReplayItemRegistryPayload.empty();
}

std::shared_ptr<ItemRegistryPacket const> WindowsNativeWorldLaunch::takeRecordedItemRegistry() {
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

    // ItemRegistryPacket::read asserts without a live thread-local registry. Keep the bytes for a later
    // join packet if neither the dispatcher nor the client has installed a registry yet.
    try {
        if (ItemRegistryManager::getItemRegistry().mWeakRegistry.expired()) {
            auto client = game::clientInstance();
            if (!client) {
                restore();
                ports::portLogger().error(
                    "Unable to decode the recorded item registry because the client is unavailable"
                );
                return nullptr;
            }
            auto registry = client->getItemRegistry();
            if (registry.mWeakRegistry.expired()) {
                restore();
                ports::portLogger().error(
                    "Unable to decode the recorded item registry because the client item registry is not ready"
                );
                return nullptr;
            }
            ItemRegistryManager::ScopedItemRegistry scope(registry.mWeakRegistry);
            return decode();
        }
        return decode();
    } catch (std::exception const& exception) {
        ports::portLogger().error("Unable to prepare the recorded item registry: {}", exception.what());
    } catch (...) {
        ports::portLogger().error("Unable to prepare the recorded item registry");
    }
    return nullptr;
}

void WindowsNativeWorldLaunch::logRecordedItemRegistryApplied(ItemRegistryPacket const& packet) const {
    auto client = game::clientInstance();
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
    ports::portLogger()
        .info("Registered recorded item ids items={} custom={} resolved={}", packet.mItems->size(), custom, resolved);
}

} // namespace playback::platform::windows::replay
