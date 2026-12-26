#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/mc/RuntimeInternal.h"
#include "playback/profiles/TargetProfile.h"
#include "playback/io/ReplayPackArchive.h"
#include "playback/utils/PathUtf8.h"
#include <algorithm>
#include <android/log.h>
#include <chrono>
#include <dlfcn.h>
#include <fstream>
#include <sys/system_properties.h>

namespace playback::game {
namespace {
class AndroidSystemDriver final : public game::ISystemCap {
    game::Context& mContext;

public:
    explicit AndroidSystemDriver(Context& c) noexcept : mContext(c) {}
    Result<StoragePaths> storagePaths() override;
    std::int64_t steadyNowNs() override;
    std::int64_t wallNowMs() override;
    void log(LogLevel, std::string_view) override;
    std::string gameVersion() override;
    std::int32_t protocolVersion() override;
    std::string platformName() override;
    std::string activeLocale() override;
    bool isTouchPrimary() override;
    Result<std::optional<std::string>> readPreference(PreferenceFile) override;
    Status writePreference(PreferenceFile, std::string_view) override;
    Result<std::vector<ResourcePackEntry>> activeResourcePacks() override;
    Result<ResourcePackMountReport> mountResourcePacks(std::span<ResourcePackEntry const>) override;
    Status unmountResourcePacks() override;
};

class AndroidPlatformHost final : public game::IPlatformHost {
    game::Context& mContext;
    AndroidSystemDriver mSystem{mContext};
    std::unique_ptr<game::IClientSessionCap> mClientSession{platform::android::drivers::makeClientSessionDriver(mContext)};
    std::unique_ptr<game::IClientPacketCap> mClientPackets{platform::android::drivers::makeClientPacketDriver(mContext)};
    std::unique_ptr<game::IWorldSessionCap> mWorldSession{platform::android::drivers::makeWorldSessionDriver(mContext)};
    std::unique_ptr<game::IWorldPacketCap> mWorldPackets{platform::android::drivers::makeWorldPacketDriver(mContext)};
    std::unique_ptr<game::IActorAccessCap> mActors{platform::android::drivers::makeWorldActorDriver(mContext)};
    std::unique_ptr<game::ITerrainAccessCap> mTerrain{platform::android::drivers::makeWorldTerrainDriver(mContext)};
    std::unique_ptr<game::IPersistentWorldCap> mPersistentWorld{platform::android::drivers::makeWorldPersistentDriver(mContext)};
    std::unique_ptr<game::ICameraPresentationCap> mCamera{platform::android::drivers::makeViewDriver(mContext)};
    std::unique_ptr<game::IRenderCap> mRender{platform::android::drivers::makeRenderDriver(mContext)};
    std::unique_ptr<game::IAudioCap> mAudio{platform::android::drivers::makeAudioDriver(mContext)};

public:
    explicit AndroidPlatformHost(Context& c) : mContext(c) {}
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

Context& activeContext() {
    static auto* context = createContext();
    return *context;
}
Context* createContext() {
    auto* c = new Context();
    std::unique_ptr<Context> pending(c);
    c->platformHost = std::make_unique<AndroidPlatformHost>(*c);
    pending.release();
    return c;
}
void     destroyContext(Context* c) {
    if (!c || CallbackLease::inside(c->fence.get())) return;
    if (!isOk(client::uninstallEvents(*c))) return;
    if (!isOk(render::releaseRenderResources(*c))) return;
    if (!isOk(audio::releaseAudioResources(*c))) return;
    restorePresentation(*c);
    (void)system::unmountResourcePacks(*c);
    if (c != &activeContext()) delete c;
}
namespace {
struct ModDirectoryState {
    std::mutex            mutex;
    std::filesystem::path path;
};
ModDirectoryState& modDirectoryState() {
    static auto* state = new ModDirectoryState;
    return *state;
}
} // namespace
void setModDirectory(std::filesystem::path path) {
    auto& state = modDirectoryState();
    std::lock_guard lock(state.mutex);
    state.path = std::move(path);
}
std::filesystem::path modDirectory() {
    {
        auto& state = modDirectoryState();
        std::lock_guard lock(state.mutex);
        if (!state.path.empty()) return state.path;
    }
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(&modDirectory), &info) || !info.dli_fname) return {};
    auto path = std::filesystem::path(info.dli_fname).parent_path();
    for (auto dir = path; !dir.empty() && dir != dir.root_path(); dir = dir.parent_path()) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(dir / "manifest.json", ec)) return dir;
    }
    return path;
}
namespace {
Result<StoragePaths> AndroidSystemDriver::storagePaths() {
    auto root = modDirectory();
    if (root.empty()) return unavailable("storagePaths", "Mod root unknown");
    auto data = root / "data";
    return StoragePaths{
        data.string(),
        (data / "replays").string(),
        (data / "cache").string(),
        (root / "config").string(),
        runtime().worldsRootPath().string(),
        (data / "exports").string()
    };
}
int64_t AndroidSystemDriver::steadyNowNs() {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
int64_t AndroidSystemDriver::wallNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
void AndroidSystemDriver::log(LogLevel level, std::string_view message) {
    constexpr int priorities[]{
        ANDROID_LOG_VERBOSE,
        ANDROID_LOG_DEBUG,
        ANDROID_LOG_INFO,
        ANDROID_LOG_WARN,
        ANDROID_LOG_ERROR,
        ANDROID_LOG_FATAL
    };
    auto const            prio          = priorities[std::min<unsigned>(static_cast<unsigned>(level), 5)];
    constexpr std::size_t maxChunkBytes = 3500;
    std::string           chunk;
    do {
        auto const newline = message.find('\n');
        auto       line    = message.substr(0, newline);
        while (line.size() > maxChunkBytes) {
            auto count = maxChunkBytes;
            // Keep UTF-8 continuation bytes with their leading byte.
            while (count && (line[count] & 0xC0) == 0x80) --count;
            if (!count) count = maxChunkBytes;
            chunk.assign(line.substr(0, count));
            __android_log_write(prio, "Playback", chunk.c_str());
            line.remove_prefix(count);
        }
        chunk.assign(line);
        __android_log_write(prio, "Playback", chunk.c_str());
        if (newline == std::string_view::npos) break;
        message.remove_prefix(newline + 1);
    } while (!message.empty());
}
std::string AndroidSystemDriver::gameVersion() {
    auto version = runtime().currentMajorLine();
    return version.empty() ? Version : version;
}
int32_t AndroidSystemDriver::protocolVersion() {
    return profiles::resolveNetworkProtocolVersionForGameVersion(
        gameVersion(), profiles::activeTargetProfile().networkProtocolVersion
    );
}
std::string AndroidSystemDriver::platformName() { return "android"; }
std::string AndroidSystemDriver::activeLocale() {
    char locale[PROP_VALUE_MAX]{};
    if (!__system_property_get("persist.sys.locale", locale)) __system_property_get("ro.product.locale", locale);
    std::string result = *locale ? locale : "en_US";
    std::replace(result.begin(), result.end(), '-', '_');
    return result;
}
bool AndroidSystemDriver::isTouchPrimary() { return true; }
static std::filesystem::path preference(PreferenceFile file) {
    constexpr char const* files[]{"editor-layout.json", "recording-indicator.json", "replay.json", "config.json"};
    auto                  index = static_cast<size_t>(file);
    auto                  root  = modDirectory();
    if (index >= std::size(files) || root.empty()) return {};
    return root / "config" / files[index];
}
Result<std::optional<std::string>> AndroidSystemDriver::readPreference(PreferenceFile file) {
    auto& c = mContext;
    std::lock_guard lock(c.preferences);
    auto            path = preference(file);
    if (path.empty()) return unavailable("readPreference");
    std::error_code ec;
    bool            exists = std::filesystem::exists(path, ec);
    if (!ec && !exists && file == PreferenceFile::EditorLayout) {
        path   = modDirectory() / "editor-layout.json";
        exists = std::filesystem::exists(path, ec);
    }
    if (!exists && !ec) return std::optional<std::string>{};
    std::ifstream input(path, std::ios::binary);
    if (!input) return failure(ErrorCode::Failed, "readPreference", "Cannot open preference");
    std::string data(std::istreambuf_iterator<char>{input}, {});
    if (input.bad()) return failure(ErrorCode::Failed, "readPreference", "Read failed");
    return std::optional{std::move(data)};
}
Status AndroidSystemDriver::writePreference(PreferenceFile file, std::string_view value) {
    auto& c = mContext;
    std::lock_guard lock(c.preferences);
    auto            path = preference(file);
    if (path.empty()) return unavailable("writePreference");
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return failure(ErrorCode::Failed, "writePreference", ec.message());
    auto tmp  = path;
    tmp      += ".tmp." + std::to_string(c.generation);
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out.write(value.data(), value.size());
    out.close();
    if (out) std::filesystem::rename(tmp, path, ec);
    if (out && !ec) return okStatus();
    std::filesystem::remove(tmp, ec);
    return failure(ErrorCode::Failed, "writePreference", "Atomic replacement failed");
}
Result<std::vector<ResourcePackEntry>> AndroidSystemDriver::activeResourcePacks() {
    auto& c = mContext;
    using namespace platform::android::detail;
    using Entries = std::vector<ResourcePackEntry>;
    return onGameThread<Entries>(c, "activeResourcePacks", {}, [](Runtime& rt) -> Result<Entries> {
        auto repo = rt.getResourcePackRepositoryOnGameThread();
        auto const& a = rt.anchors();
        if (!repo || a.rprCurrentWorldPathOff < 0) return unavailable("activeResourcePacks");
        auto path = viewMcLibcxxString(static_cast<char const*>(repo) + a.rprCurrentWorldPathOff);
        Entries out;
        if (path.empty()) return out;
        auto dir = core::util::utf8ToPath(path) / "resource_packs";
        std::error_code ec;
        std::filesystem::directory_iterator it(dir, ec), end;
        if (ec == std::errc::no_such_file_or_directory) return out;
        for (; !ec && it != end; it.increment(ec)) {
            auto key = core::io::packs::manifestKey(it->path());
            ReplayPackIdentity id{};
            if (!key || !parseReplayPackKey(*key, id) || !repositoryMatchesReplayPacks(repo, a, {id}, true)) continue;
            out.push_back({key->substr(0, 36), key->substr(37), core::util::pathToUtf8(it->path()),
                           static_cast<uint32_t>(out.size())});
        }
        if (ec) return failure(ErrorCode::Failed, "activeResourcePacks", ec.message());
        return out;
    });
}
Result<ResourcePackMountReport> AndroidSystemDriver::mountResourcePacks(std::span<ResourcePackEntry const> entries) {
    auto& c = mContext;
    return onGameThread<ResourcePackMountReport>(
        c,
        "mountResourcePacks",
        {},
        [&](Runtime& rt) -> Result<ResourcePackMountReport> {
            if (!rt.areResourcePacksReady()) return unavailable("mountResourcePacks");
            ResourcePackMountReport report;
            if (entries.empty()) {
                report.allMounted = true;
                return report;
            }
            auto embedded = core::util::utf8ToPath(entries.front().path).parent_path();
            auto root = embedded.parent_path();
            if (embedded.filename() != "embedded" || root.parent_path() != modDirectory() / "data/cache/replay_packs")
                return failure(ErrorCode::InvalidArgument, "mountResourcePacks", "Unexpected staging directory");
            for (auto const& entry : entries) {
                auto path = core::util::utf8ToPath(entry.path);
                if (path.parent_path() != embedded || core::io::packs::manifestKey(path) != core::io::packs::packKey(entry.uuid, entry.version))
                    return failure(ErrorCode::InvalidArgument, "mountResourcePacks", "Pack identity mismatch");
            }
            if (!rt.mountReplayResourcePacks(root)) return failure(ErrorCode::Failed, "mountResourcePacks", "Repository rejected staged packs");
            for (auto const& entry : entries) report.mountedIds.push_back(entry.uuid);
            report.allMounted = true;
            return report;
        }
    );
}
Status AndroidSystemDriver::unmountResourcePacks() {
    if (!runtime().unmountReplayResourcePacks()) return unavailable("unmountResourcePacks");
    return okStatus();
}
} // namespace
} // namespace playback::game
