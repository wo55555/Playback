#include "playback/platform/windows/io/ReplayResourcePacks.h"

#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/PackCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/ports/PlatformHost.h"
#include "playback/utils/PathUtils.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/resource/PackIdVersion.h"
#include "mc/deps/core/resource/PackOrigin.h"
#include "mc/deps/core/resource/PackType.h"
#include "mc/deps/core/resource/ResourceLocation.h"
#include "mc/deps/core/sem_ver/SemVersion.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/PackInfoData.h"
#include "mc/network/packet/PacksInfoData.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/platform/UUID.h"
#include "mc/resources/CompositePackSource.h"
#include "mc/resources/DirectoryPackSource.h"
#include "mc/resources/PackSourceFactory.h"
#include "mc/resources/RepositorySources.h"
#include "mc/resources/ResourcePack.h"
#include "mc/resources/ResourcePackRepository.h"
#include "mc/world/level/PackInstanceId.h"

#include <chrono>
#include <cstdint>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace playback::io::packs {

namespace {

std::string packKey(PackIdVersion const& identity) {
    return core::io::packs::packKey(identity.mId->asString(), identity.mVersion->asString());
}

bool isCacheOrigin(PackOrigin origin) {
    return origin == PackOrigin::TempCache || origin == PackOrigin::PremiumTempCache;
}

std::shared_ptr<ResourcePacksInfoPacket>
decodeLatestPacksInfo(std::vector<core::format::SerializedPacket> const& packets) {
    for (auto it = packets.rbegin(); it != packets.rend(); ++it) {
        if (static_cast<int32_t>(it->packetId) != static_cast<int32_t>(MinecraftPacketIds::ResourcePacksInfo)) continue;
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ResourcePacksInfo);
        if (!packet) return nullptr;
        ReadOnlyBinaryStream stream(it->payload, false);
        if (!packet->read(stream) || !stream.ensureReadCompleted()) return nullptr;
        return std::static_pointer_cast<ResourcePacksInfoPacket>(packet);
    }
    return nullptr;
}

} // namespace

ServerPackSnapshot collectServerPacks(std::vector<core::format::SerializedPacket> const& configurationPackets) {
    ServerPackSnapshot result;
    auto               info   = decodeLatestPacksInfo(configurationPackets);
    auto               client = playback::game::clientInstance();
    if (!info || game::compat::resourcePacksOf(*info).empty() || !client) return result;

    std::unordered_set<std::string> announced;
    for (auto const& pack : game::compat::resourcePacksOf(*info)) announced.insert(packKey(*pack.mPackIdVersion));

    auto&                                             repository = client->getResourcePackRepository();
    std::unordered_map<std::string, ServerPackSource> loaded;
    repository.forEachPack([&](ResourcePack const& pack) {
        auto const& manifest = game::compat::manifestOf(pack);
        if (manifest.mPackType != PackType::Resources) return;
        auto key = packKey(*manifest.mIdentity);
        if (!announced.contains(key)) return;
        // A locally installed pack with the same identity only counts when the server copy is not loaded.
        if (auto it = loaded.find(key); it != loaded.end() && !isCacheOrigin(manifest.mPackOrigin)) return;
        loaded[key] = {
            manifest.mIdentity->mId->asString(),
            manifest.mIdentity->mVersion->asString(),
            core::io::packs::folderFor(key),
            core::io::packs::fromUtf8(game::compat::resourceLocationFullPathUtf8(*manifest.mLocation)),
            static_cast<int>(manifest.mPackOrigin)
        };
    });

    for (auto const& pack : game::compat::resourcePacksOf(*info)) {
        auto key = packKey(*pack.mPackIdVersion);
        if (auto it = loaded.find(key); it != loaded.end()) {
            result.announced.push_back(it->second);
        } else {
            result.announced.push_back(
                {pack.mPackIdVersion->mId->asString(),
                 pack.mPackIdVersion->mVersion->asString(),
                 core::io::packs::folderFor(key),
                 {}}
            );
        }
    }

    // addCachedResourcePacks only ever puts directory sources into the cache composite.
    auto& sources = static_cast<ResourcePackRepository&>(repository).mSources->mCachePackSource;
    if (sources) {
        for (auto* source : *sources->mPackSources) {
            if (source->getPackType() != PackType::Resources || !isCacheOrigin(source->getPackOrigin())) continue;
            result.cacheDirectories.push_back(
                core::io::packs::fromUtf8(static_cast<DirectoryPackSource*>(source)->mPath->get())
            );
        }
    }
    return result;
}

[[nodiscard]] bool areReplayPacksReady(
    IResourcePackRepository&       repository,
    ResourcePacksInfoPacket const& info,
    ResourcePackStackPacket const* stack
) noexcept {
    try {
        std::unordered_set<std::string> missing;
        for (auto const& pack : game::compat::resourcePacksOf(info)) missing.insert(packKey(*pack.mPackIdVersion));
        if (stack) {
            for (auto const& pack : *stack->mTexturePackIdsAndVersions) missing.insert(packKey(*pack.mPackId));
        }
        if (missing.empty()) return true;
        repository.forEachPack([&](ResourcePack const& pack) {
            auto const& manifest = game::compat::manifestOf(pack);
            if (manifest.mPackType == PackType::Resources) missing.erase(packKey(*manifest.mIdentity));
        });
        return missing.empty();
    } catch (...) {
        return false;
    }
}

std::optional<std::filesystem::path> mountReplayPacks(
    IResourcePackRepository&       repository,
    ResourcePacksInfoPacket const& info,
    std::filesystem::path const&   replayFile
) {
    auto verifiedLocalCache = [&]() -> std::optional<std::filesystem::path> {
        if (!areReplayPacksReady(repository, info, nullptr)) {
            throw std::runtime_error("Required replay resource packs are missing from the local repository");
        }
        return std::nullopt;
    };
    auto startedAt = std::chrono::steady_clock::now();
    auto inspected = core::io::packs::inspectReplayEmbeddedPacks(replayFile);
    if (!inspected) return verifiedLocalCache();

    auto& repo        = static_cast<ResourcePackRepository&>(repository);
    auto& cacheSource = repo.mSources->mCachePackSource;
    if (!cacheSource) throw std::runtime_error("The cache pack source is unavailable");
    auto& sources = *cacheSource->mPackSources;
    // addCachedResourcePacks has just rebuilt it from the four download cache directories.
    if (sources.size() != 4) {
        throw std::runtime_error(std::format("Unexpected cache pack source layout ({} sources)", sources.size()));
    }

    auto mounted =
        core::io::packs::materializeReplayPackMount(replayFile, *inspected, utils::PathUtils::getSharedTempDir());
    if (!mounted) return verifiedLocalCache();

    std::unordered_set<std::string> announced;
    for (auto const& pack : game::compat::resourcePacksOf(info)) announced.insert(packKey(*pack.mPackIdVersion));

    // Packs the replay does not carry still come from the local cache, copied so the two sources never overlap.
    std::vector<std::pair<std::string, std::filesystem::path>> notEmbedded;
    size_t                                                     removed = 0;
    game::compat::inspectAndRemoveCachePacks(repo, [&](ResourcePack const& pack) {
        auto const& manifest = game::compat::manifestOf(pack);
        if (!isCacheOrigin(manifest.mPackOrigin) || manifest.mPackType != PackType::Resources) return false;
        auto key = packKey(*manifest.mIdentity);
        if (!mounted->index.keys.contains(key) && announced.contains(key)) {
            notEmbedded.emplace_back(
                core::io::packs::folderFor(key),
                core::io::packs::fromUtf8(game::compat::resourceLocationFullPathUtf8(*manifest.mLocation))
            );
        }
        ++removed;
        return true;
    });

    std::vector<PackSource*> kept;
    for (auto* source : sources) {
        if (!isCacheOrigin(source->getPackOrigin()) || source->getPackType() != PackType::Resources) {
            kept.push_back(source);
        }
    }
    game::compat::finalizeCachePackRemoval(repo);

    size_t fromLocalCache = 0;
    for (auto const& [folder, directory] : notEmbedded) {
        if (core::io::packs::copyPackDirectory(directory, mounted->localCacheDir / folder)) ++fromLocalCache;
    }
    auto& factory = repository.getPackSourceFactory();
    kept.push_back(&factory.createDirectoryPackSource(
        Core::Path{mounted->embeddedDir},
        PackType::Resources,
        PackOrigin::TempCache,
        false
    ));
    if (fromLocalCache > 0) {
        kept.push_back(&factory.createDirectoryPackSource(
            Core::Path{mounted->localCacheDir},
            PackType::Resources,
            PackOrigin::TempCache,
            false
        ));
    }
    sources = std::move(kept);
    try {
        repo.refreshPacks();
        if (!areReplayPacksReady(repository, info, nullptr)) {
            throw std::runtime_error("Required replay resource packs are missing after repository refresh");
        }
    } catch (...) {
        // Drop the sources before releasing their files, then check the original download cache independently.
        repository.removePacksLoadedFromCache();
        removeMountedPacks(mounted->mountDir);
        auto keys = game::compat::collectPacksInfoKeys(info);
        repository.addCachedResourcePacks(&keys);
        if (!areReplayPacksReady(repository, info, nullptr)) throw;
        ports::logWarn("Replay pack mount failed; verified all required packs in the local repository");
        return std::nullopt;
    }

    ports::logInfo(
        "Mounted {} embedded resource packs ({} files{}, {} cached packs replaced, {} packs from the local cache) in "
        "{:.1f} ms",
        mounted->mountedFolders,
        mounted->files,
        mounted->fromCache ? ", reused" : "",
        removed,
        fromLocalCache,
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - startedAt).count()
    );
    return mounted->mountDir;
}

void removeMountedPacks(std::filesystem::path const& mountDir) {
    core::io::packs::releaseReplayPackMount(mountDir, utils::PathUtils::getSharedTempDir());
}

} // namespace playback::io::packs
