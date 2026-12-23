#include "playback/platform/windows/mc/Context.h"
#include "ll/api/Versions.h"
#include "ll/api/mod/NativeMod.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/resource/PackIdVersion.h"
#include "mc/deps/core/resource/PackOrigin.h"
#include "mc/deps/core/resource/PackType.h"
#include "mc/deps/core/sem_ver/SemVersion.h"
#include "mc/platform/UUID.h"
#include "mc/resources/CompositePackSource.h"
#include "mc/resources/DirectoryPackSource.h"
#include "mc/resources/PackInstance.h"
#include "mc/resources/PackSourceFactory.h"
#include "mc/resources/RepositorySources.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/resources/ResourcePackRepository.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/PackCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <fstream>

namespace playback::game {
namespace fs = std::filesystem;
Context* createContext() {
    static std::atomic_uint64_t ids{};
    return new Context(++ids);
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
namespace system {
using namespace native;
namespace {
std::string utf8(fs::path const& path) {
    auto s = path.u8string();
    return {reinterpret_cast<char const*>(s.data()), s.size()};
}
std::mutex            fileLocks[4];
constexpr char const* names[] = {"editor-layout.json", "recording-indicator.json", "replay.json", "config.json"};
auto&                 mod() { return *ll::mod::NativeMod::current(); }
ResourcePackEntry     entry(PackManifest const& m, uint32_t priority) {
    return {
        m.mIdentity->mId->asString(),
        m.mIdentity->mVersion->asString(),
        compat::resourceLocationFullPathUtf8(*m.mLocation),
        priority
    };
}
} // namespace
Result<StoragePaths> storagePaths(Context& c) try {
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
int64_t steadyNowNs(Context&) {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
int64_t wallNowMs(Context&) {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
void log(Context&, LogLevel level, std::string_view text) {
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
std::string gameVersion(Context&) {
    static auto const version = compat::currentGameVersionString();
    return version;
}
int32_t     protocolVersion(Context&) { return static_cast<int32_t>(ll::getNetworkProtocolVersion()); }
std::string platformName(Context&) { return "windows"; }
std::string activeLocale(Context&) {
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!GetUserDefaultLocaleName(name, LOCALE_NAME_MAX_LENGTH)) return "en_US";
    std::string locale;
    for (auto ch : name) {
        if (!ch) break;
        locale += ch == L'-' ? '_' : char(ch);
    }
    return locale;
}
bool                               isTouchPrimary(Context&) { return false; }
Result<std::optional<std::string>> readPreference(Context&, PreferenceFile file) try {
    auto i = static_cast<size_t>(file);
    if (i >= std::size(names)) return invalid(__func__);
    std::lock_guard l(fileLocks[i]);
    auto            path = mod().getConfigDir() / names[i];
    if (!fs::exists(path) && i == 0) path = mod().getModDir() / names[i];
    if (!fs::exists(path)) return std::optional<std::string>{};
    std::ifstream in(path, std::ios::binary);
    if (!in) return failed(__func__);
    std::string data(fs::file_size(path), '\0');
    if (!in.read(data.data(), data.size())) return failed(__func__);
    return std::optional{std::move(data)};
} catch (...) {
    return failed(__func__);
}
Status writePreference(Context&, PreferenceFile file, std::string_view text) try {
    auto i = static_cast<size_t>(file);
    if (i >= std::size(names)) return invalid(__func__);
    std::lock_guard l(fileLocks[i]);
    auto            path = mod().getConfigDir() / names[i];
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
Result<std::vector<ResourcePackEntry>> activeResourcePacks(Context& c) try {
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
        if constexpr (requires { manager.iteratePacks(std::function<void(PackInstance const&)>{}); }) {
            manager.iteratePacks([&](PackInstance const& p) { append(p.getManifest()); });
            return true;
        } else return false;
    }(ci->getResourcePackManager());
    if (!supported) return unavailable(__func__);
    return result;
} catch (...) {
    return failed(__func__);
}
Result<ResourcePackMountReport> mountResourcePacks(Context& c, std::span<ResourcePackEntry const> entries) try {
    if (!c.onOwner()) return wrongThread(__func__);
    auto ci = clientInstance();
    if (!ci) return unavailable(__func__);
    auto& repo  = static_cast<ResourcePackRepository&>(ci->getResourcePackRepository());
    auto& cache = repo.mSources->mCachePackSource;
    if (!cache) return unavailable(__func__);
    auto&                          sources = *cache->mPackSources;
    ResourcePackMountReport        report;
    std::vector<ResourcePackEntry> ordered(entries.begin(), entries.end());
    std::ranges::stable_sort(ordered, {}, &ResourcePackEntry::priority);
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
                if (e.uuid == pack.uuid && e.version == pack.version) found = true;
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
Status unmountResourcePacks(Context& c) try {
    if (!c.onOwner()) return wrongThread(__func__);
    if (c.mounted.empty()) return okStatus();
    auto ci = clientInstance();
    if (!ci) return unavailable(__func__);
    auto& repo  = static_cast<ResourcePackRepository&>(ci->getResourcePackRepository());
    auto& cache = repo.mSources->mCachePackSource;
    if (!cache) return unavailable(__func__);
    auto& sources = *cache->mPackSources;
    std::erase_if(sources, [&](auto* p) {
        return std::ranges::find(c.mounted, static_cast<void const*>(p)) != c.mounted.end();
    });
    repo.refreshPacks();
    c.mounted.clear();
    refresh(c, false, false, true);
    return okStatus();
} catch (...) {
    return failed(__func__);
}
} // namespace system
} // namespace playback::game
