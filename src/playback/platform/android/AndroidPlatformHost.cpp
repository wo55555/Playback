#include "playback/platform/android/AndroidPlatformHost.h"

#include "playback/profiles/TargetProfile.h"

#if defined(PLAYBACK_ANDROID_PRELOADER)
#include "playback/core/util/PathUtf8.h"

#include <nlohmann/json.hpp>
#include <pl/Logger.hpp>
#else
#include "playback/Playback.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

#if defined(__ANDROID__) || defined(__unix__)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace playback::platform::android {

namespace {

#if defined(__ANDROID__) || defined(__unix__)
[[nodiscard]] int queryPageProtection(uintptr_t targetAddress) noexcept {
    std::ifstream maps("/proc/self/maps");
    if (!maps.is_open()) {
        return PROT_READ;
    }

    std::string line;
    while (std::getline(maps, line)) {
        auto const dashPos = line.find('-');
        if (dashPos == std::string::npos) continue;
        auto const spacePos = line.find(' ', dashPos + 1);
        if (spacePos == std::string::npos || spacePos + 4 > line.size()) continue;

        uintptr_t startAddr  = 0;
        uintptr_t endAddr    = 0;
        auto const [p1, ec1] = std::from_chars(line.data(), line.data() + dashPos, startAddr, 16);
        auto const [p2, ec2] = std::from_chars(line.data() + dashPos + 1, line.data() + spacePos, endAddr, 16);
        if (ec1 != std::errc{} || p1 != line.data() + dashPos || ec2 != std::errc{} || p2 != line.data() + spacePos) {
            continue;
        }
        if (targetAddress < startAddr || targetAddress >= endAddr) {
            continue;
        }

        std::string_view const perms(line.data() + spacePos + 1, 4);
        int                    prot = 0;
        if (perms[0] == 'r') prot |= PROT_READ;
        if (perms[1] == 'w') prot |= PROT_WRITE;
        if (perms[2] == 'x') prot |= PROT_EXEC;
        return prot;
    }

    return PROT_READ;
}
#endif

} // namespace

#if defined(PLAYBACK_ANDROID_PRELOADER)

AndroidPlatformHost::AndroidPlatformHost(std::filesystem::path modDir, pl::log::Logger* logger)
: mModDir(std::move(modDir)),
  mDataDir(mModDir / "data"),
  mConfigDir(mModDir / "config"),
  mLogger(logger) {
    ensureDirectories();
    if (!loadConfig()) {
        (void)saveConfig();
    }
}

void AndroidPlatformHost::ensureDirectories() const {
    std::error_code ec;
    std::filesystem::create_directories(mDataDir, ec);
    std::filesystem::create_directories(mDataDir / "replays", ec);
    std::filesystem::create_directories(mDataDir / "projects", ec);
    std::filesystem::create_directories(mDataDir / "exports", ec);
    std::filesystem::create_directories(mConfigDir, ec);
}

bool AndroidPlatformHost::loadConfig() {
    auto const    path = mConfigDir / "config.json";
    std::ifstream input(path);
    if (!input.is_open()) {
        return false;
    }

    auto root = nlohmann::json::parse(input, nullptr, false);
    if (!root.is_object()) {
        return false;
    }

    if (auto it = root.find("version"); it != root.end() && it->is_number_integer()) {
        mConfig.version = it->get<int>();
    }
    if (auto it = root.find("locale"); it != root.end() && it->is_string()) {
        auto locale = it->get<std::string>();
        if (!locale.empty()) {
            mConfig.locale = std::move(locale);
        }
    }
    if (auto cmdIt = root.find("command"); cmdIt != root.end() && cmdIt->is_object()) {
        if (auto recIt = cmdIt->find("record"); recIt != cmdIt->end() && recIt->is_object()) {
            if (auto en = recIt->find("enabled"); en != recIt->end() && en->is_boolean()) {
                mConfig.command.record.enabled = en->get<bool>();
            }
            if (auto name = recIt->find("command"); name != recIt->end() && name->is_string()) {
                mConfig.command.record.command = name->get<std::string>();
            }
        }
    }
    if (auto recIt = root.find("record"); recIt != root.end() && recIt->is_object()) {
        if (auto emb = recIt->find("embedServerPacks"); emb != recIt->end() && emb->is_boolean()) {
            mConfig.record.embedServerPacks = emb->get<bool>();
        }
        if (auto rate = recIt->find("localPlayerUpdatesPerSecond"); rate != recIt->end() && rate->is_number_integer()) {
            mConfig.record.localPlayerUpdatesPerSecond =
                configuration::clampLocalPlayerUpdatesPerSecond(rate->get<int>());
        }
        if (auto pos = recIt->find("indicatorPosition"); pos != recIt->end() && pos->is_string()) {
            mConfig.record.indicatorPosition =
                configuration::recordingIndicatorPositionFromName(pos->get<std::string>());
        }
    }
    if (auto repIt = root.find("replay"); repIt != root.end() && repIt->is_object()) {
        if (auto dis = repIt->find("disableServerResourcePacks"); dis != repIt->end() && dis->is_boolean()) {
            mConfig.replay.disableServerResourcePacks = dis->get<bool>();
        }
        if (auto ign = repIt->find("ignoredCustomPackets"); ign != repIt->end() && ign->is_array()) {
            mConfig.replay.ignoredCustomPackets.clear();
            for (auto const& entry : *ign) {
                if (entry.is_string()) {
                    mConfig.replay.ignoredCustomPackets.push_back(entry.get<std::string>());
                }
            }
        }
    }
    return true;
}

bool AndroidPlatformHost::saveConfig() const {
    std::error_code ec;
    std::filesystem::create_directories(mConfigDir, ec);

    nlohmann::ordered_json root;
    root["version"] = mConfig.version;
    root["locale"]  = mConfig.locale;
    root["command"] = {
        {"record",
         {
             {"enabled", mConfig.command.record.enabled},
             {"command", mConfig.command.record.command},
         }},
    };
    root["record"] = {
        {"embedServerPacks",            mConfig.record.embedServerPacks                              },
        {"localPlayerUpdatesPerSecond", mConfig.record.localPlayerUpdatesPerSecond                   },
        {"indicatorPosition",
         std::string(configuration::recordingIndicatorPositionName(mConfig.record.indicatorPosition))},
    };
    root["replay"] = {
        {"disableServerResourcePacks", mConfig.replay.disableServerResourcePacks},
        {"ignoredCustomPackets",       mConfig.replay.ignoredCustomPackets      },
    };

    auto const    path = mConfigDir / "config.json";
    std::ofstream output(path, std::ios::trunc);
    if (!output.is_open()) {
        return false;
    }
    output << root.dump(2) << '\n';
    output.flush();
    return static_cast<bool>(output);
}

std::filesystem::path AndroidPlatformHost::modDir() const { return mModDir; }

std::filesystem::path AndroidPlatformHost::dataDir() const { return mDataDir; }

std::filesystem::path AndroidPlatformHost::configDir() const { return mConfigDir; }

configuration::Config& AndroidPlatformHost::config() { return mConfig; }

void AndroidPlatformHost::log(ports::LogLevel level, std::string_view message) const {
    if (mLogger != nullptr) {
        switch (level) {
        case ports::LogLevel::Trace:
        case ports::LogLevel::Debug:
            mLogger->debug("{}", message);
            return;
        case ports::LogLevel::Info:
            mLogger->info("{}", message);
            return;
        case ports::LogLevel::Warn:
            mLogger->warn("{}", message);
            return;
        case ports::LogLevel::Error:
        case ports::LogLevel::Fatal:
            mLogger->error("{}", message);
            return;
        }
    }

#if defined(__ANDROID__)
    int priority = ANDROID_LOG_INFO;
    switch (level) {
    case ports::LogLevel::Trace:
    case ports::LogLevel::Debug:
        priority = ANDROID_LOG_DEBUG;
        break;
    case ports::LogLevel::Info:
        priority = ANDROID_LOG_INFO;
        break;
    case ports::LogLevel::Warn:
        priority = ANDROID_LOG_WARN;
        break;
    case ports::LogLevel::Error:
        priority = ANDROID_LOG_ERROR;
        break;
    case ports::LogLevel::Fatal:
        priority = ANDROID_LOG_FATAL;
        break;
    }
    int const len = message.size() > static_cast<size_t>(std::numeric_limits<int>::max())
                      ? std::numeric_limits<int>::max()
                      : static_cast<int>(message.size());
    __android_log_print(priority, "Playback", "%.*s", len, message.data() ? message.data() : "");
#endif
}

#else

AndroidPlatformHost::AndroidPlatformHost(Playback& owner) noexcept : mOwner(owner) {}

std::filesystem::path AndroidPlatformHost::modDir() const { return mOwner.getSelf().getModDir(); }

std::filesystem::path AndroidPlatformHost::dataDir() const { return mOwner.getSelf().getDataDir(); }

std::filesystem::path AndroidPlatformHost::configDir() const { return mOwner.getSelf().getConfigDir(); }

configuration::Config& AndroidPlatformHost::config() { return mOwner.getConfig(); }

void AndroidPlatformHost::log(ports::LogLevel level, std::string_view message) const {
    auto& logger = mOwner.getSelf().getLogger();
    switch (level) {
    case ports::LogLevel::Trace:
        logger.trace("{}", message);
        break;
    case ports::LogLevel::Debug:
        logger.debug("{}", message);
        break;
    case ports::LogLevel::Info:
        logger.info("{}", message);
        break;
    case ports::LogLevel::Warn:
        logger.warn("{}", message);
        break;
    case ports::LogLevel::Error:
        logger.error("{}", message);
        break;
    case ports::LogLevel::Fatal:
        logger.fatal("{}", message);
        break;
    }
}

#endif

ports::PlatformTraits AndroidPlatformHost::traits() const noexcept {
    return ports::PlatformTraits{
        .defaultInputMode        = ports::InputMode::Touch,
        .hasDesktopWindow        = false,
        .supportsExternalProcess = false,
        .caseSensitiveFs         = true,
        .supportsFilePicker      = false,
        .supportsRevealPath      = false,
        .supportsVideoEncoding   = false,
        .supportsExternalAudio   = false,
        .usesOverlayViewport     = true,
    };
}

bool AndroidPlatformHost::patchVtableSlot(void** slot, void* newFn, void** oldFnOut) {
#if defined(__ANDROID__) || defined(__unix__)
    if (!slot || !newFn) return false;
    auto const addr = reinterpret_cast<uintptr_t>(slot);
    if (addr % alignof(void*) != 0) return false;

    long const rawPageSize = ::sysconf(_SC_PAGESIZE);
    if (rawPageSize <= 0) return false;

    auto const pageSize  = static_cast<uintptr_t>(rawPageSize);
    auto const pageStart = addr & ~(pageSize - 1);
    auto const pageEnd   = (addr + sizeof(void*) + pageSize - 1) & ~(pageSize - 1);
    auto const length    = static_cast<size_t>(pageEnd - pageStart);

    static std::mutex mutex;
    std::lock_guard   lock(mutex);
    int const         previousProt = queryPageProtection(addr);
    if (::mprotect(reinterpret_cast<void*>(pageStart), length, PROT_READ | PROT_WRITE) != 0) {
        return false;
    }

    void* previous = __atomic_exchange_n(slot, newFn, __ATOMIC_ACQ_REL);
    if (oldFnOut) {
        *oldFnOut = previous;
    }

    if (previousProt != (PROT_READ | PROT_WRITE)) {
        (void)::mprotect(reinterpret_cast<void*>(pageStart), length, previousProt);
    }
    return true;
#else
    (void)slot;
    (void)newFn;
    (void)oldFnOut;
    return false;
#endif
}

void AndroidPlatformHost::requestFilePick(ports::FilePickRequest request, ports::FilePickCallback callback) {
    (void)request;
    // TODO(android-phase4): wire Android SAF ACTION_OPEN_DOCUMENT / ACTION_OPEN_DOCUMENT_TREE via JNI Activity bridge.
    log(ports::LogLevel::Warn, "TODO(android-phase4): Android SAF file picker is not wired yet");
    if (callback) {
        callback(std::nullopt);
    }
}

bool AndroidPlatformHost::revealPath(std::filesystem::path const& path) {
    (void)path;
    // TODO(android-phase4): wire Android FileProvider / share Intent bridge.
    log(ports::LogLevel::Debug, "TODO(android-phase4): Android revealPath share intent is not wired yet");
    return false;
}

ports::UiFontPaths AndroidPlatformHost::uiFontPaths() const {
    ports::UiFontPaths paths;

    auto const appendIfExists = [&](std::filesystem::path candidate) {
        std::error_code ec;
        if (!candidate.empty() && std::filesystem::exists(candidate, ec) && !ec) {
            paths.cjkFonts.push_back(std::move(candidate));
        }
    };

    auto const baseModDir  = modDir();
    auto const modFontsDir = baseModDir / "fonts";
    if (!baseModDir.empty()) {
        appendIfExists(modFontsDir / "ui_cjk.ttf");
        appendIfExists(modFontsDir / "ui_cjk.otf");
    }

    constexpr std::array<char const*, 10> kSystemCjkFonts{
        "/system/fonts/NotoSansCJK-Regular.ttc",
        "/system/fonts/NotoSansCJK-VF.ttf",
        "/system/fonts/NotoSansSC-Regular.ttf",
        "/system/fonts/NotoSansSC-Regular.otf",
        "/system/fonts/NotoSansHans-Regular.otf",
        "/system/fonts/MiSans-Regular.ttf",
        "/system/fonts/HarmonyOS_Sans_SC_Regular.ttf",
        "/system/fonts/OPPO-Sans-Regular.ttf",
        "/system/fonts/DroidSansFallback.ttf",
        "/system/fonts/NotoSerifCJK-Regular.ttc",
    };

    for (char const* rawPath : kSystemCjkFonts) {
        appendIfExists(std::filesystem::path(rawPath));
    }

    paths.iconFont = modFontsDir / "lucide.ttf";
    return paths;
}

bool AndroidPlatformHost::requestDeferredWindowClose(void* nativeWindow) {
    (void)nativeWindow;
    return false;
}

void AndroidPlatformHost::setRuntimeVersionInfo(std::string gameVersion, int protocolVersion) {
    std::lock_guard lock(mVersionMutex);
    mRuntimeGameVersion     = std::move(gameVersion);
    mRuntimeProtocolVersion = protocolVersion;
}

std::string AndroidPlatformHost::currentGameVersion() const {
    std::lock_guard lock(mVersionMutex);
    if (!mRuntimeGameVersion.empty()) {
        return mRuntimeGameVersion;
    }
    return std::string(profiles::activeTargetProfile().mcVersion);
}

int AndroidPlatformHost::currentProtocolVersion() const {
    std::lock_guard lock(mVersionMutex);
    if (mRuntimeProtocolVersion > 0) {
        return mRuntimeProtocolVersion;
    }
    auto const&            profile = profiles::activeTargetProfile();
    std::string_view const gameVersion =
        mRuntimeGameVersion.empty() ? profile.mcVersion : std::string_view(mRuntimeGameVersion);
    return profiles::resolveNetworkProtocolVersionForGameVersion(gameVersion, profile.networkProtocolVersion);
}

void AndroidPlatformHost::onActivityPause() {
    // TODO(android-phase4): flush active project / recorder state on Android Activity onPause.
    log(ports::LogLevel::Debug, "TODO(android-phase4): AndroidPlatformHost::onActivityPause");
}

void AndroidPlatformHost::onActivityResume() {
    // TODO(android-phase4): restore overlay / audio state on Android Activity onResume.
    log(ports::LogLevel::Debug, "TODO(android-phase4): AndroidPlatformHost::onActivityResume");
}

} // namespace playback::platform::android
