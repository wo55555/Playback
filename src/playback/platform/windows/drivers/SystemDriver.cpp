#include "playback/platform/windows/drivers/WorldInternal.h"
#include "playback/core/ui/SettingsSchema.h"
#include "playback/io/ReplayPackArchive.h"
#include "ll/api/Versions.h"
#include "ll/api/mod/NativeMod.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/resource/PackIdVersion.h"
#include "mc/deps/core/resource/PackOrigin.h"
#include "mc/deps/core/resource/PackType.h"
#include "mc/deps/core/sem_ver/SemVersion.h"
#include "mc/network/packet/PackInfoData.h"
#include "mc/platform/UUID.h"
#include "mc/resources/CompositePackSource.h"
#include "mc/resources/DirectoryPackSource.h"
#include "mc/resources/PackInstance.h"
#include "mc/resources/PackSourceFactory.h"
#include "mc/resources/RepositorySources.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/resources/ResourcePackRepository.h"
#include "mc/resources/ResourcePackStack.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/PackCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <shared_mutex>

namespace playback::game {
namespace fs = std::filesystem;
namespace {
class WindowsSystemDriver final : public game::ISystemCap {
    game::Context& mContext;

public:
    explicit WindowsSystemDriver(game::Context& context) : mContext(context) {}
    Result<StoragePaths> storagePaths() override;
    int64_t steadyNowNs() override;
    int64_t wallNowMs() override;
    void log(LogLevel, std::string_view) override;
    std::string gameVersion() override;
    int32_t protocolVersion() override;
    std::string platformName() override;
    std::string activeLocale() override;
    bool isTouchPrimary() override;
    Result<std::optional<std::string>> readPreference(PreferenceFile) override;
    Status writePreference(PreferenceFile, std::string_view) override;
    Result<std::vector<ResourcePackEntry>> activeResourcePacks() override;
    Result<ResourcePackMountReport> mountResourcePacks(std::span<ResourcePackEntry const>) override;
    Status unmountResourcePacks() override;
};

class WindowsPlatformHost final : public game::IPlatformHost {
    game::Context& mContext;
    WindowsSystemDriver mSystem;
    std::unique_ptr<game::IClientSessionCap> mClientSession;
    std::unique_ptr<game::IClientPacketCap> mClientPackets;
    std::unique_ptr<game::IWorldSessionCap> mWorldSession;
    std::unique_ptr<game::IWorldPacketCap> mWorldPackets;
    std::unique_ptr<game::IActorAccessCap> mActors;
    std::unique_ptr<game::ITerrainAccessCap> mTerrain;
    std::unique_ptr<game::IPersistentWorldCap> mPersistentWorld;
    std::unique_ptr<game::ICameraPresentationCap> mCamera;
    std::unique_ptr<game::IRenderCap> mRender;
    std::unique_ptr<game::IAudioCap> mAudio;

public:
    explicit WindowsPlatformHost(game::Context& context)
    : mContext(context),
      mSystem(mContext),
      mClientSession(platform::windows::drivers::makeClientSessionDriver(mContext)),
      mClientPackets(platform::windows::drivers::makeClientPacketDriver(mContext)),
      mWorldSession(platform::windows::drivers::makeWorldSessionDriver(mContext)),
      mWorldPackets(platform::windows::drivers::makeWorldPacketDriver(mContext)),
      mActors(platform::windows::drivers::makeWorldActorDriver(mContext)),
      mTerrain(platform::windows::drivers::makeWorldTerrainDriver(mContext)),
      mPersistentWorld(platform::windows::drivers::makeWorldPersistentDriver(mContext)),
      mCamera(platform::windows::drivers::makeViewDriver(mContext)),
      mRender(platform::windows::drivers::makeRenderDriver(mContext)),
      mAudio(platform::windows::drivers::makeAudioDriver(mContext)) {}

    Context& context() noexcept override { return mContext; }
    Context const& context() const noexcept override { return mContext; }
    ISystemCap& system() noexcept override { return mSystem; }
    IClientSessionCap& clientSession() noexcept override { return *mClientSession; }
    IWorldSessionCap& worldSession() noexcept override { return *mWorldSession; }
    IClientPacketCap& clientPackets() noexcept override { return *mClientPackets; }
    IWorldPacketCap& worldPackets() noexcept override { return *mWorldPackets; }
    IActorAccessCap& actors() noexcept override { return *mActors; }
    ITerrainAccessCap& terrain() noexcept override { return *mTerrain; }
    IPersistentWorldCap& persistentWorld() noexcept override { return *mPersistentWorld; }
    ICameraPresentationCap& camera() noexcept override { return *mCamera; }
    IRenderCap& render() noexcept override { return *mRender; }
    IAudioCap& audio() noexcept override { return *mAudio; }
};
} // namespace

IPlatformHost& host(Context& c) noexcept { return *c.platformHost; }
ISystemCap& systemCap(Context& c) noexcept { return host(c).system(); }
IClientSessionCap& clientSessionCap(Context& c) noexcept { return host(c).clientSession(); }
IWorldSessionCap& worldSessionCap(Context& c) noexcept { return host(c).worldSession(); }
IClientPacketCap& clientPacketCap(Context& c) noexcept { return host(c).clientPackets(); }
IWorldPacketCap& worldPacketCap(Context& c) noexcept { return host(c).worldPackets(); }
IActorAccessCap& actorAccessCap(Context& c) noexcept { return host(c).actors(); }
ITerrainAccessCap& terrainAccessCap(Context& c) noexcept { return host(c).terrain(); }
IPersistentWorldCap& persistentWorldCap(Context& c) noexcept { return host(c).persistentWorld(); }
ICameraPresentationCap& cameraPresentationCap(Context& c) noexcept { return host(c).camera(); }
IRenderCap& renderCap(Context& c) noexcept { return host(c).render(); }
IAudioCap& audioCap(Context& c) noexcept { return host(c).audio(); }

Context* createContext() {
    static std::atomic_uint64_t ids{};
    auto* c = new Context(++ids);
    try {
        c->platformHost = std::make_unique<WindowsPlatformHost>(*c);
    } catch (...) {
        delete c;
        throw;
    }
    return c;
}
Context& activeContext() {
    static auto* context = createContext();
    return *context;
}
void destroyContext(Context* c) {
    if (!c || !c->onOwner()) return;
    if (!isOk(client::uninstallEvents(*c)) || !isOk(render::releaseRenderResources(*c))
        || !isOk(audio::releaseAudioResources(*c)) || !isOk(system::unmountResourcePacks(*c)))
        return;
    if (c != &activeContext()) delete c;
}
namespace {
using namespace native;
std::string utf8(fs::path const& path) {
    auto s = path.u8string();
    return {reinterpret_cast<char const*>(s.data()), s.size()};
}
std::mutex        fileLocks[4];
auto&             mod() { return *ll::mod::NativeMod::current(); }
ResourcePackEntry entry(PackManifest const& m, uint32_t priority) {
    return {
        m.mIdentity->mId->asString(),
        m.mIdentity->mVersion->asString(),
        compat::resourceLocationFullPathUtf8(*m.mLocation),
        priority
    };
}

Result<StoragePaths> WindowsSystemDriver::storagePaths() try {
    auto& c = mContext;
    auto root = mod().getDataDir();
    if (root.empty()) return unavailable(__func__);
    std::lock_guard l(c.mutex);
    return StoragePaths{
        utf8(root),
        utf8(root / "replays"),
        utf8(root / "cache"),
        utf8(mod().getConfigDir()),
        utf8(c.worldsRoot),
        utf8(root / "exports")
    };
} catch (...) {
    return failed(__func__);
}
int64_t WindowsSystemDriver::steadyNowNs() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
int64_t WindowsSystemDriver::wallNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
void WindowsSystemDriver::log(LogLevel level, std::string_view text) {
    auto& logger = mod().getLogger();
    switch (level) {
    case LogLevel::Trace:
        logger.trace("{}", text);
        break;
    case LogLevel::Debug:
        logger.debug("{}", text);
        break;
    case LogLevel::Info:
        logger.info("{}", text);
        break;
    case LogLevel::Warn:
        logger.warn("{}", text);
        break;
    case LogLevel::Error:
        logger.error("{}", text);
        break;
    case LogLevel::Fatal:
        logger.fatal("{}", text);
        break;
    }
}
std::string WindowsSystemDriver::gameVersion() {
    static auto const version = compat::currentGameVersionString();
    return version;
}
int32_t WindowsSystemDriver::protocolVersion() { return static_cast<int32_t>(ll::getNetworkProtocolVersion()); }
std::string WindowsSystemDriver::platformName() { return "windows"; }
std::string WindowsSystemDriver::activeLocale() {
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH)) return core::ui::normalizeLocaleTag({});
    std::string locale;
    for (auto ch : name) {
        if (!ch) break;
        locale += char(ch);
    }
    return core::ui::normalizeLocaleTag(locale);
}
bool WindowsSystemDriver::isTouchPrimary() { return false; }
Result<std::optional<std::string>> WindowsSystemDriver::readPreference(PreferenceFile file) try {
    auto const i    = static_cast<size_t>(file);
    auto const name = core::ui::preferenceFileName(file);
    if (name.empty() || i >= std::size(fileLocks)) return invalid(__func__);
    std::lock_guard l(fileLocks[i]);
    auto            path = mod().getConfigDir() / name;
    if (core::ui::usesLegacyModRootFallback(file) && !fs::exists(path)) path = mod().getModDir() / name;
    if (!fs::exists(path)) return std::optional<std::string>{};
    std::ifstream in(path, std::ios::binary);
    if (!in) return failed(__func__);
    std::string data(fs::file_size(path), '\0');
    if (!in.read(data.data(), data.size())) return failed(__func__);
    return std::optional{std::move(data)};
} catch (...) {
    return failed(__func__);
}
Status WindowsSystemDriver::writePreference(PreferenceFile file, std::string_view text) try {
    auto const i    = static_cast<size_t>(file);
    auto const name = core::ui::preferenceFileName(file);
    if (name.empty() || i >= std::size(fileLocks)) return invalid(__func__);
    std::lock_guard l(fileLocks[i]);
    auto            path = mod().getConfigDir() / name;
    fs::create_directories(path.parent_path());
    auto temp  = path;
    temp      += L".tmp";
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out.write(text.data(), text.size());
    out.close();
    if (!out || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(temp);
        return failed(__func__);
    }
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Result<std::vector<ResourcePackEntry>> WindowsSystemDriver::activeResourcePacks() try {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto ci = clientInstance();
    if (!ci) return unavailable(__func__);
    std::vector<ResourcePackEntry> result;
    auto                           append = [&](PackManifest const& m) {
        if (m.mPackType == PackType::Resources) {
            auto e = entry(m, static_cast<uint32_t>(result.size()));
            if (!e.path.empty()) result.push_back(std::move(e));
        }
    };
    auto supported = [&](auto& manager) {
        if constexpr (requires { manager.mGlobalStack; }
                      && requires { manager.iteratePacks(std::function<void(PackInstance const&)>{}); }) {
            manager.iteratePacks([&](PackInstance const& p) { append(compat::manifestOf(*p.mPack)); });
            return true;
        } else if constexpr (requires { manager.mUnk828950; manager.mUnk661f94; }) {
            // 26.10.x headers leave ResourcePackManager fields untyped and omit iteratePacks/getStack
            // from bedrock_runtime_data; slots match 26.20's mFullStack and mFullStackAccess.
            static_assert(sizeof(manager.mUnk828950) == sizeof(std::unique_ptr<ResourcePackStack>));
            static_assert(sizeof(manager.mUnk661f94) == sizeof(std::shared_mutex));
            std::shared_lock lock(reinterpret_cast<std::shared_mutex&>(manager.mUnk661f94));
            auto const&      fullStack =
                reinterpret_cast<std::unique_ptr<ResourcePackStack> const&>(manager.mUnk828950);
            if (fullStack) {
                for (auto const& p : *fullStack->mStack) append(compat::manifestOf(*p.mPack));
            }
            return true;
        } else return false;
    }(ci->getResourcePackManager());
    if (!supported) return unavailable(__func__);
    return result;
} catch (...) {
    return failed(__func__);
}
Result<ResourcePackMountReport> WindowsSystemDriver::mountResourcePacks(std::span<ResourcePackEntry const> entries) try {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto ci = clientInstance();
    if (!ci) return unavailable(__func__);
    auto& repo  = static_cast<ResourcePackRepository&>(ci->getResourcePackRepository());
    auto& cache = repo.mSources->mCachePackSource;
    if (!cache) return unavailable(__func__);
    auto&                          sources = *cache->mPackSources;
    ResourcePackMountReport        report;
    std::vector<ResourcePackEntry> ordered(entries.begin(), entries.end());
    core::io::packs::stableOrderPacksByPriority(ordered, &ResourcePackEntry::priority);
    c.mounted.reserve(c.mounted.size() + ordered.size());
    for (auto& pack : ordered) try {
            auto path = fs::u8path(pack.path);
            if (pack.uuid.empty() || !fs::is_directory(path)) {
                report.failures.push_back(invalid(__func__));
                continue;
            }
            if (fs::exists(path / "manifest.json")) path = path.parent_path();
            auto* source =
                &repo.getPackSourceFactory()
                     .createDirectoryPackSource(::Core::Path{path}, PackType::Resources, PackOrigin::TempCache, false);
            if (std::ranges::find(sources, source) == sources.end()) {
                sources.push_back(source);
                c.mounted.push_back(source);
            }
            repo.refreshPacks();
            bool found = false;
            repo.forEachPack([&](ResourcePack const& p) {
                auto e = entry(compat::manifestOf(p), 0);
                if (core::io::packs::matchesPackIdentity(e.uuid, e.version, pack.uuid, pack.version)) found = true;
            });
            if (found) report.mountedIds.push_back(pack.uuid);
            else report.failures.push_back(error(ErrorCode::Failed, __func__, pack.uuid));
        } catch (...) {
            report.failures.push_back(error(ErrorCode::Failed, __func__, pack.uuid));
        }
    report.allMounted = report.failures.empty();
    refresh(c, false, false, true);
    return report;
} catch (...) {
    return failed(__func__);
}
// The factory owns the directory sources. Cache operations may replace the entire
// composite; restore our mounts ahead of download-cache sources until WorldSync releases them.
Status refreshMountedSources(Context& c, ResourcePackRepository& repo) {
    if (!c.mounted.empty()) {
        auto& cache = repo.mSources->mCachePackSource;
        if (!cache) return unavailable(__func__);
        auto& sources = *cache->mPackSources;
        std::erase_if(sources, [&](auto* p) { return std::ranges::find(c.mounted, p) != c.mounted.end(); });
        sources.insert(sources.begin(), c.mounted.begin(), c.mounted.end());
    }
    repo.refreshPacks();
    return okStatus();
}
} // namespace

namespace world::internal {
Status removeCachedResourcePacks(Context& c) try {
    if (!c.onOwner()) return native::wrongThread(__func__);
    {
        std::lock_guard lock(c.replayLaunch.mutex);
        if (c.replayLaunch.cachedPackKeys.empty()) return okStatus();
    }
    auto ci = clientInstance();
    if (!ci) return native::unavailable(__func__);
    auto& repository = ci->getResourcePackRepository();
    repository.removePacksLoadedFromCache();
    auto status = refreshMountedSources(c, static_cast<ResourcePackRepository&>(repository));
    if (!isOk(status)) return status;
    std::lock_guard lock(c.replayLaunch.mutex);
    c.replayLaunch.cachedPackKeys.clear();
    return okStatus();
} catch (...) {
    return native::failed(__func__);
}

Status loadCachedResourcePacks(Context& c, ::ResourcePacksInfoPacket const& info) try {
    using core::io::packs::classifyCachedPackLoad;
    using core::io::packs::PackCacheLoadOutcome;
    if (!c.onOwner()) return native::wrongThread(__func__);
    auto const& packs = compat::resourcePacksOf(info);
    if (classifyCachedPackLoad(packs.empty(), false, false, false) == PackCacheLoadOutcome::ClearOnly)
        return removeCachedResourcePacks(c);
    auto ci = clientInstance();
    if (!ci) return native::unavailable(__func__);
    auto& repository = ci->getResourcePackRepository();
    auto keys = compat::collectPacksInfoKeys(info);
    std::vector<std::string> identities;
    identities.reserve(packs.size());
    for (auto const& pack : packs) {
        auto const& id = *pack.mPackIdVersion;
        identities.push_back(core::io::packs::packKey(id.mId->asString(), id.mVersion->asString()));
    }
    auto previous = removeCachedResourcePacks(c);
    if (!isOk(previous)) return previous;
    {
        // Mark ownership before entering the SDK: a failed add can partially mutate the repository.
        std::lock_guard lock(c.replayLaunch.mutex);
        c.replayLaunch.cachedPackKeys = identities;
    }
    try {
        repository.addCachedResourcePacks(&keys);
        auto& repo  = static_cast<ResourcePackRepository&>(repository);
        auto status = refreshMountedSources(c, repo);
        // addCachedResourcePacks returns void. A clean miss is recoverable; SDK failures are not.
        bool found = false;
        if (isOk(status) && c.mounted.empty()) {
            repo.forEachPack([&](ResourcePack const& pack) {
                if (found) return;
                auto const& manifest = compat::manifestOf(pack);
                if (manifest.mPackType != PackType::Resources) return;
                auto const& id = *manifest.mIdentity;
                auto const key = core::io::packs::packKey(id.mId->asString(), id.mVersion->asString());
                found = std::ranges::find(identities, key) != identities.end();
            });
        }
        auto const outcome = classifyCachedPackLoad(false, isOk(status), !c.mounted.empty(), found);
        if (outcome == PackCacheLoadOutcome::Loaded) return status;
        if (outcome == PackCacheLoadOutcome::RecoverableMiss)
            status = native::error(ErrorCode::Rejected, "resourcePackCache", "No recorded packs in cache");
        auto rollback = removeCachedResourcePacks(c);
        return isOk(rollback) ? status : rollback;
    } catch (...) {
        auto rollback = removeCachedResourcePacks(c);
        if (!isOk(rollback)) return rollback;
        throw;
    }
} catch (...) {
    return native::failed(__func__);
}
} // namespace world::internal

namespace {
Status WindowsSystemDriver::unmountResourcePacks() try {
    auto& c = mContext;
    if (!c.onOwner()) return wrongThread(__func__);
    auto status = world::internal::removeCachedResourcePacks(c);
    if (!isOk(status)) return status;
    if (c.mounted.empty()) return okStatus();
    auto ci = clientInstance();
    if (!ci) return unavailable(__func__);
    auto& repo  = static_cast<ResourcePackRepository&>(ci->getResourcePackRepository());
    auto& cache = repo.mSources->mCachePackSource;
    if (!cache) return unavailable(__func__);
    auto& sources = *cache->mPackSources;
    std::erase_if(sources, [&](auto* p) {
        return std::ranges::find(c.mounted, p) != c.mounted.end();
    });
    repo.refreshPacks();
    c.mounted.clear();
    refresh(c, false, false, true);
    return okStatus();
} catch (...) {
    return failed(__func__);
}
} // namespace
} // namespace playback::game
