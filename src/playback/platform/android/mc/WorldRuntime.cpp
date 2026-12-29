#include "playback/platform/android/drivers/WorldInternal.h"

#include "playback/core/utils/Utf8Truncate.h"

#include <chrono>

namespace playback::platform::android::detail {

[[nodiscard]] bool hasPersistentNbtHooks(AndroidGameAnchors const& a) noexcept {
    return isValidVtable(a.vtableStringByteInput, a) && isValidVtable(a.vtableCompoundTag, a)
        && isCodePtrInImage(a.nbtIoReadVa, a) && isCodePtrInImage(a.compoundTagDeletingDtorVa, a);
}

[[nodiscard]] McTagOwner readPersistentTag(AndroidGameAnchors const& a, std::string_view bytes) {
    auto const destroy = reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa));
    if (bytes.empty()) return {nullptr, destroy};
    McStringByteInput
        input{reinterpret_cast<void*>(mc::stripTag(a.vtableStringByteInput)), 0, bytes.data(), bytes.size()};
    using Read     = McCompoundTagSret (*)(McStringByteInput*);
    auto const tag = reinterpret_cast<Read>(mc::stripTag(a.nbtIoReadVa))(&input);
    return {tag.ptr, destroy};
}

[[nodiscard]] void* getLevelListCachePtr(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) {
        return nullptr;
    }

    void* llc = nullptr;
    if (isCodePtrInImage(a.mgGetLevelListCacheVa, a)) {
        llc = reinterpret_cast<MgPtrFn>(mc::stripTag(a.mgGetLevelListCacheVa))(mg);
    }
    if (!isSanePtr(llc) && a.mgLevelListCacheOff >= 0) {
        llc = readField<void*>(mg, a.mgLevelListCacheOff);
    }
    return isSanePtr(llc) ? llc : nullptr;
}

struct ServerBusyReason {
    bool    hasLocalServer{};
    bool    reportsInServer{};
    bool    igssCanStartKnown{};
    bool    igssCanStartLocalServer{true};
    bool    hasIgssByte4c8{};
    uint8_t igssByte4c8{};
    bool    hasIgssInt4cc{};
    int32_t igssInt4cc{};

    [[nodiscard]] bool busy() const noexcept {
        return hasLocalServer || reportsInServer || (igssCanStartKnown && !igssCanStartLocalServer);
    }
};

[[nodiscard]] ServerBusyReason
inspectServerBusyReason(void* mg, AndroidGameAnchors const& a, bool probeDiagnostics) noexcept {
    ServerBusyReason reason{};
    if (!isSanePtr(mg)) return reason;
    reason.hasLocalServer = hasLocalServerInstance(mg, a);
    if (!probeDiagnostics && reason.hasLocalServer) return reason;
    reason.reportsInServer = reportsInServer(mg, a);
    if (!probeDiagnostics && reason.reportsInServer) return reason;
    if (a.mgGameServerStartupOff >= 0) {
        uintptr_t const igssAddr = mc::stripTag(reinterpret_cast<uintptr_t>(mg)) + a.mgGameServerStartupOff;
        if (isSaneAddr(igssAddr)) {
            if (isCodePtrInImage(a.igssCanStartLocalServerVa, a)) {
                reason.igssCanStartKnown       = true;
                reason.igssCanStartLocalServer = reinterpret_cast<MgBoolFn>(mc::stripTag(a.igssCanStartLocalServerVa))(
                    reinterpret_cast<void*>(igssAddr)
                );
            }
            if (probeDiagnostics) {
                // Diagnostic-only fault-safe probes of IGSS teardown fields (never used for gating).
                reason.hasIgssByte4c8 =
                    readProcessMemory(igssAddr + 0x4c8u, sizeof(reason.igssByte4c8), &reason.igssByte4c8);
                reason.hasIgssInt4cc =
                    readProcessMemory(igssAddr + 0x4ccu, sizeof(reason.igssInt4cc), &reason.igssInt4cc);
            }
        }
    }
    return reason;
}

[[nodiscard]] std::string formatServerBusyReason(AndroidGameRuntime const& rt, void* ci) {
    if (!rt.isOnGameThread()) {
        return std::string("offGameThread=true,inServer=") + (rt.isInServer() ? "true" : "false");
    }
    if (!isSanePtr(ci)) {
        return std::string("clientInstance=invalid,inServer=") + (rt.isInServer() ? "true" : "false");
    }
    AndroidGameAnchors const& a  = rt.anchors();
    void* const               mg = getMinecraftGamePtr(ci, a);
    if (!isSanePtr(mg)) {
        return std::string("minecraftGame=invalid,inServer=") + (rt.isInServer() ? "true" : "false");
    }
    auto const  r = inspectServerBusyReason(mg, a, /*probeDiagnostics=*/true);
    std::string out;
    out += "hasLocalServer=";
    out += r.hasLocalServer ? "true" : "false";
    out += ",reportsInServer=";
    out += r.reportsInServer ? "true" : "false";
    out += ",igssCanStartLocalServer=";
    out += r.igssCanStartKnown ? (r.igssCanStartLocalServer ? "true" : "false") : "unknown";
    if (r.hasIgssByte4c8) {
        out += ",igssByte4c8=" + std::to_string(r.igssByte4c8);
    }
    if (r.hasIgssInt4cc) {
        out += ",igssInt4cc=" + std::to_string(r.igssInt4cc);
    }
    return out;
}

[[nodiscard]] bool isAnyServerActive(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) return false;
    return inspectServerBusyReason(mg, a, /*probeDiagnostics=*/false).busy();
}

[[nodiscard]] uintptr_t
resolveRprVtableFn(void* rpr, int slot, uintptr_t expectedVa, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(rpr) || slot < 0 || !isSaneAddr(a.vtableResourcePackRepository)) return 0;
    uintptr_t const vt = mc::stripTag(readField<uintptr_t>(rpr, 0));
    if (vt != mc::stripTag(a.vtableResourcePackRepository)) return 0;
    uintptr_t const fn = readField<uintptr_t>(reinterpret_cast<void const*>(vt), slot * 8);
    return isCodePtrInImage(fn, a) && mc::stripTag(fn) == mc::stripTag(expectedVa) ? mc::stripTag(fn) : 0;
}

[[nodiscard]] bool parseReplayPackKey(std::string_view key, ReplayPackIdentity& id) {
    if (key.size() < 42 || key[36] != '_') return false;
    size_t digit = 0;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (key[i] != '-') return false;
            continue;
        }

        auto const nibble = std::string_view("0123456789abcdef").find(key[i]);
        if (nibble == std::string_view::npos) return false;
        auto& word = id.uuid[digit++ / 16];
        word       = (word << 4) | nibble;
    }
    auto const* cursor = key.data() + 37;
    auto const* end    = key.data() + key.size();
    for (size_t i = 0; i < 3; ++i) {
        if (i && (cursor == end || *cursor++ != '.')) return false;
        auto const [next, ec] = std::from_chars(cursor, end, id.version[i]);
        if (ec != std::errc{}) return false;
        cursor = next;
    }
    return cursor == end;
}

[[nodiscard]] bool collectReplayPackIdentities(
    core::io::packs::PreparedPackMount const& mount,
    std::vector<ReplayPackIdentity>&          expected
) {
    auto missing = mount.index.keys;
    if (missing.empty() || missing.size() != mount.index.folders.size()) return false;
    for (auto const& folder : mount.index.folders) {
        auto const key = core::io::packs::manifestKey(mount.embeddedDir / folder);
        if (!key || !missing.erase(*key) || !parseReplayPackKey(*key, expected.emplace_back())) return false;
    }

    return missing.empty();
}

[[nodiscard]] bool canVerifyReplayPacks(AndroidGameAnchors const& a) noexcept {
    return a.rprIsResourcePackLoadedSlot >= 0 && a.rprIsResourcePackLoadedVa != 0;
}

[[nodiscard]] bool repositoryMatchesReplayPacks(
    void*                                  repository,
    AndroidGameAnchors const&              a,
    std::vector<ReplayPackIdentity> const& expected,
    bool                                   shouldBeLoaded
) {
    if (!repository || !canVerifyReplayPacks(a)) return false;
    using IsResourcePackLoaded = bool (*)(void*, ReplayPackIdentity const*, uint8_t const*);
    auto const loaded          = reinterpret_cast<IsResourcePackLoaded>(
        resolveRprVtableFn(repository, a.rprIsResourcePackLoadedSlot, a.rprIsResourcePackLoadedVa, a)
    );
    constexpr uint8_t worldOrigin = 5; // PackOrigin::World, excluding installed/cache duplicates.
    return loaded && !expected.empty() && std::all_of(expected.begin(), expected.end(), [&](auto const& id) {
               return loaded(repository, &id, &worldOrigin) == shouldBeLoaded;
           });
}

[[nodiscard]] bool
prepareWorldPackDir(std::filesystem::path const& mountDir, std::filesystem::path const& embeddedDir) noexcept {
    std::error_code             ec;
    std::filesystem::path const worldPacksDir = mountDir / "resource_packs";
    auto const                  status        = std::filesystem::symlink_status(worldPacksDir, ec);
    if (!ec && status.type() != std::filesystem::file_type::not_found) return false;

    ec.clear();
    std::filesystem::create_directory_symlink(embeddedDir, worldPacksDir, ec);
    if (!ec) {
        return true;
    }
    ec.clear();
    std::filesystem::rename(embeddedDir, worldPacksDir, ec);
    return !ec;
}

void restoreWorldPackDir(std::filesystem::path const& mountDir) noexcept {
    std::error_code             ec;
    std::filesystem::path const worldPacksDir = mountDir / "resource_packs";
    std::filesystem::path const embeddedDir   = mountDir / "embedded";
    auto const                  status        = std::filesystem::symlink_status(worldPacksDir, ec);
    if (ec || status.type() == std::filesystem::file_type::not_found) {
        return;
    }

    if (status.type() == std::filesystem::file_type::symlink) {
        std::filesystem::remove(worldPacksDir, ec);
        return;
    }
    if (!std::filesystem::exists(embeddedDir, ec)) {
        ec.clear();
        std::filesystem::rename(worldPacksDir, embeddedDir, ec);
    }
}

} // namespace playback::platform::android::detail

namespace playback::platform::android {

using namespace detail;

// Called under mDimensionMutex; the server hook owns the binding.
void resetObserverPulse() noexcept;
void bindObserverPulse(void* server, std::shared_ptr<std::atomic_bool> const& cancel);

// World paths, settings and lifecycle

bool AndroidGameRuntime::canLaunchReplayWorld() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mUpdateHooked.load(std::memory_order_acquire)
        && mHasWorldLaunchHooks.load(std::memory_order_acquire)
        && isSanePtr(mClientInstance.load(std::memory_order_acquire))
        && isSanePtr(mScreenModel.load(std::memory_order_acquire));
}

bool AndroidGameRuntime::isAnyServerActive() const noexcept {
    if (isOnGameThread()) {
        void* const ci = mClientInstance.load(std::memory_order_acquire);
        if (isSanePtr(ci)) {
            AndroidGameAnchors const& a  = mDetourAnchors;
            void* const               mg = getMinecraftGamePtr(ci, a);
            if (isSanePtr(mg)) {
                return detail::isAnyServerActive(mg, a);
            }
        }
    }
    return mInServer.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isLeaveGameDone() const noexcept { return mIsLeaveGameDone.load(std::memory_order_acquire); }

std::filesystem::path AndroidGameRuntime::worldsRootPath() const {
    {
        std::lock_guard lock(mWorldsPathMutex);
        if (!mWorldsBasePath.empty()) {
            return mWorldsBasePath;
        }
    }
    if (auto root = game::modDirectory(); !root.empty()) {
        std::error_code ec;
        auto const      base           = root.parent_path().parent_path();
        auto const      internalMojang = base / "internal" / "games" / "com.mojang";
        if (std::filesystem::exists(internalMojang, ec)) {
            return internalMojang / "minecraftWorlds";
        }
        auto const directMojang = base / "games" / "com.mojang";
        if (std::filesystem::exists(directMojang, ec)) {
            return directMojang / "minecraftWorlds";
        }
    }
    return "/storage/emulated/0/Android/data/com.mojang.minecraftpe/files/games/com.mojang/minecraftWorlds";
}

namespace {

bool isReplayCycleRule(std::string_view name) noexcept {
    auto matches = [name](std::string_view lower) {
        return std::equal(name.begin(), name.end(), lower.begin(), lower.end(), [](char ch, char expected) {
            return (ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch) == expected;
        });
    };
    return matches("dodaylightcycle") || matches("doweathercycle");
}

template <size_t N>
bool configureReplaySettings(
    uint8_t (&settingsBuf)[N],
    AndroidGameAnchors const&            a,
    core::replay::ReplayWorldSpec const& spec
) noexcept {
    auto const& p   = a.packets;
    auto        put = [&](int32_t off, auto const& value) {
        if (off < 0 || static_cast<size_t>(off) + sizeof(value) > sizeof(settingsBuf)) return false;
        writeField(settingsBuf, off, value);
        return true;
    };
    int32_t const spawn[3]{spec.spawnX, spec.spawnY, spec.spawnZ};
    if (!put(p.levelSettingsSeedOff, spec.randomSeed) || !put(p.levelSettingsGameTypeOff, int32_t{6}) // Spectator
        || !put(p.levelSettingsForceGameTypeOff, uint8_t{0})
        || !put(p.levelSettingsGeneratorOff, int32_t{spec.useVoidGenerator ? 5 : 2}) // Void or Flat
        || !put(p.levelSettingsDayCycleStopTimeOff, static_cast<int32_t>(spec.timeOfDay))
        || !put(p.levelSettingsImmutableWorldOff, uint8_t{0}) || !put(p.levelSettingsMultiplayerIntentOff, uint8_t{0})
        || !put(p.levelSettingsLanBroadcastIntentOff, uint8_t{0})
        || !put(p.levelSettingsDaylightCycleOff, uint8_t{2}) // LockTime
        || !put(p.levelSettingsDisablePlayerInteractionsOff, uint8_t{0})
        || !put(p.levelSettingsDefaultSpawnOff, spawn)) {
        return false;
    }
    if (a.levelSettingsCheatsEnabledOff != 0
        && !put(static_cast<int32_t>(a.levelSettingsCheatsEnabledOff), uint8_t{1})) {
        return false;
    }
    if (a.levelSettingsCommandsEnabledOff != 0
        && !put(static_cast<int32_t>(a.levelSettingsCommandsEnabledOff), uint8_t{1})) {
        return false;
    }
    if (a.levelSettingsDefaultPermissionsOff != 0) {
        // CommandPermissionLevel::Owner (4), PlayerPermissionLevel::Operator (2)
        uint8_t const permissions[2]{uint8_t{4}, uint8_t{2}};
        if (!put(static_cast<int32_t>(a.levelSettingsDefaultPermissionsOff), permissions)) {
            return false;
        }
    }

    if (p.levelSettingsGameRulesOff < 0 || p.gameRulesVecOff < 0 || p.gameRuleStride <= 0
        || static_cast<size_t>(p.levelSettingsGameRulesOff) + p.gameRulesVecOff + 2 * sizeof(uintptr_t)
               > sizeof(settingsBuf)) {
        return false;
    }
    auto* const gameRulesPtr = settingsBuf + p.levelSettingsGameRulesOff;
    auto* const vec          = gameRulesPtr + p.gameRulesVecOff;
    auto const  begin        = readField<uintptr_t>(vec, 0);
    auto const  end          = readField<uintptr_t>(vec, sizeof(uintptr_t));
    auto const  stride       = static_cast<size_t>(p.gameRuleStride);
    auto fits = [stride](int32_t off, size_t size) { return off >= 0 && static_cast<size_t>(off) + size <= stride; };
    if (!isSaneAddr(begin) || end < begin || (end - begin) % stride != 0 || (end - begin) / stride > 256
        || !fits(p.gameRuleNameOff, sizeof(McLibcxxString)) || !fits(p.gameRuleTypeOff, sizeof(uint8_t))
        || !fits(p.gameRuleValueOff, sizeof(uint8_t)) || !fits(p.gameRuleEnabledOff, sizeof(uint8_t))) {
        return false;
    }
    for (auto addr = begin; addr < end; addr += stride) {
        auto* rule = reinterpret_cast<uint8_t*>(addr);
        if (readField<uint8_t>(rule, p.gameRuleTypeOff) != 1
            || !isReplayCycleRule(viewMcLibcxxString(rule + p.gameRuleNameOff))) {
            continue;
        }
        writeField(rule, p.gameRuleValueOff, uint8_t{0});
        writeField(rule, p.gameRuleEnabledOff, uint8_t{1});
    }
    return true;
}

} // namespace

void AndroidGameRuntime::launchReplayWorldAsync(
    std::string                   levelId,
    core::replay::ReplayWorldSpec spec,
    LaunchWorldCallback           onResult
) {
    uint64_t const gen = ++mLaunchGeneration;
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        if (onResult) {
            onResult(false, "Runtime update hook unavailable");
        }
        return;
    }

    auto launch = [this, gen, levelId = std::move(levelId), spec = std::move(spec), onResult = std::move(onResult)](
                      void* ci
                  ) mutable {
        auto finish = [&](bool ok, std::string error) {
            if (onResult) {
                onResult(ok, std::move(error));
            }
        };

        if (mLaunchGeneration.load(std::memory_order_acquire) != gen) {
            finish(false, "launch cancelled");
            return;
        }
        // LevelSettings only carries the spawn position. Non-overworld transitions run after join.
        if (spec.initialDimensionId < 0) {
            finish(false, "Invalid initial dimension");
            return;
        }
        if (!isSanePtr(ci)) {
            finish(false, "ClientInstance unavailable");
            return;
        }

        AndroidGameAnchors const& a = mDetourAnchors;

        bool inGameNow = mInWorld.load(std::memory_order_acquire);
        if (isCodePtrInImage(a.ciGetLocalPlayerVa, a)) {
            inGameNow = isSanePtr(reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci));
        } else if (isCodePtrInImage(a.ciIsInGameVa, a)) {
            inGameNow = reinterpret_cast<CiBoolFn>(mc::stripTag(a.ciIsInGameVa))(ci);
        }
        void* mg          = getMinecraftGamePtr(ci, a);
        bool  inServerNow = mInServer.load(std::memory_order_acquire);
        if (isSanePtr(mg)) {
            inServerNow = detail::isAnyServerActive(mg, a);
        }
        if (inGameNow || inServerNow) {
            finish(false, "Cannot launch while in world/server");
            return;
        }

        void* msm = mScreenModel.load(std::memory_order_acquire);
        if (!isSanePtr(msm) || !a.hasWorldLaunchHooks() || !isCodePtrInImage(a.msmStartLocalServerAsyncVa, a)
            || !isCodePtrInImage(a.levelSettingsDefaultCtorVa, a) || !isCodePtrInImage(a.levelSettingsDtorVa, a)) {
            finish(false, "World launch anchors or ScreenModel unavailable");
            return;
        }

        std::string const sanitizedName = core::utils::sanitizeWorldDisplayName(spec.levelName, 22);

        McLibcxxString levelNameStr{};
        {
            auto* bytes = reinterpret_cast<uint8_t*>(&levelNameStr);
            bytes[0]    = static_cast<uint8_t>(sanitizedName.size() << 1u);
            std::memcpy(bytes + 1, sanitizedName.data(), sanitizedName.size());
            bytes[1u + sanitizedName.size()] = '\0';
        }

        alignas(16) uint8_t settingsBuf[0x800]{};
        using CtorDtorFn = void (*)(void*);
        reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDefaultCtorVa))(settingsBuf);
        if (!configureReplaySettings(settingsBuf, a, spec)) {
            reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDtorVa))(settingsBuf);
            finish(false, "Invalid LevelSettings layout or GameRules vector");
            return;
        }

        using MsmStartLocalServerFn =
            void (*)(void* msm, std::string const* levelId, McLibcxxString* levelNameInOut, void const* levelSettings);
        if (mLaunchGeneration.load(std::memory_order_acquire) != gen) {
            reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDtorVa))(settingsBuf);
            finish(false, "launch cancelled");
            return;
        }
        reinterpret_cast<MsmStartLocalServerFn>(mc::stripTag(a.msmStartLocalServerAsyncVa))(
            msm,
            &levelId,
            &levelNameStr,
            settingsBuf
        );

        auto const* outBytes = reinterpret_cast<uint8_t const*>(&levelNameStr);
        if ((outBytes[0] & 1u) != 0u && isSaneAddr(levelNameStr.words[2])) {
            void* delFn = mMcDeleteFn.load(std::memory_order_acquire);
            if (delFn != nullptr) {
                reinterpret_cast<DeleteVoidFn>(delFn)(reinterpret_cast<void*>(levelNameStr.words[2]));
            }
        }
        levelNameStr.words[0] = 0;
        levelNameStr.words[1] = 0;
        levelNameStr.words[2] = 0;

        reinterpret_cast<CtorDtorFn>(mc::stripTag(a.levelSettingsDtorVa))(settingsBuf);

        {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Info,
                "AndroidGameRuntime: launched replay world id=" + levelId + " name=" + sanitizedName
                    + " initialDimension=" + std::to_string(spec.initialDimensionId)
            );
        }
        finish(true, {});
    };
    enqueueGameTask(std::move(launch), /*notifyOnDiscard=*/true);
}

void AndroidGameRuntime::cancelPendingWorldLaunch() { ++mLaunchGeneration; }

void AndroidGameRuntime::requestLeaveGameAsync() {
    cancelPendingWorldLaunch();
    clearCapturedNetworkState();
    if (mStopping.load(std::memory_order_acquire) || !mUpdateHooked.load(std::memory_order_acquire)) {
        return;
    }
    if (isCodePtrInImage(mDetourAnchors.ciRequestLeaveGameAsyncVa, mDetourAnchors)) {
        mIsLeaveGameDone.store(false, std::memory_order_release);
    }
    auto leave = [this](void* ci) {
        clearCachedReplaySkins();
        if (!isSanePtr(ci)) return;
        AndroidGameAnchors const& a = mDetourAnchors;
        if (!isCodePtrInImage(a.ciRequestLeaveGameAsyncVa, a)) return;
        reinterpret_cast<CiVoidFn>(mc::stripTag(a.ciRequestLeaveGameAsyncVa))(ci);
    };
    if (isOnGameThread()) leave(mClientInstance.load(std::memory_order_acquire));
    else enqueueGameTask(std::move(leave), false, true);
}

void AndroidGameRuntime::deleteWorldAsync(
    std::string                  levelId,
    std::filesystem::path        worldsRoot,
    std::function<void(bool ok)> onDone
) {
    struct DeleteCompletion {
        std::function<void(bool)> callback;
        void                      settle(bool ok) noexcept {
            auto cb = std::exchange(callback, {});
            try {
                if (cb) cb(ok);
            } catch (...) {
                // Completion ownership has already been consumed.
            }
        }
        ~DeleteCompletion() { settle(false); }
    };
    DeleteCompletion fallback{std::move(onDone)};
    auto             completion = std::make_shared<DeleteCompletion>();
    completion->callback        = std::exchange(fallback.callback, {});
    auto validateWorldDeletePath = [](std::string const&           id,
                                      std::filesystem::path const& root,
                                      std::filesystem::path&       outPath) -> bool {
        if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos
            || id.find('\\') != std::string::npos || root.empty()) {
            return false;
        }
        std::error_code ec;
        auto const      canonicalRoot = std::filesystem::canonical(root, ec);
        if (ec) return false;
        auto       candidate     = canonicalRoot / core::util::utf8ToPath(id);
        auto const canonicalPath = std::filesystem::weakly_canonical(candidate, ec);
        if (ec) return false;
        std::error_code symEc;
        bool const      isSym = std::filesystem::is_symlink(candidate, symEc);
        if (canonicalPath.parent_path() != canonicalRoot || (!symEc && isSym)) return false;
        outPath = std::move(candidate);
        return true;
    };
    auto removeDirSafe = [validateWorldDeletePath](std::string const& id, std::filesystem::path const& root) -> bool {
        std::filesystem::path targetPath;
        if (!validateWorldDeletePath(id, root, targetPath)) {
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(targetPath, ec);
        return !ec;
    };

    constexpr auto kCacheEvictRetryInterval = std::chrono::milliseconds(250);
    constexpr auto kCacheEvictLogInterval   = std::chrono::milliseconds(1000);
    constexpr auto kMaxDeleteRetryDuration  = std::chrono::seconds(15);

    struct DeleteOp {
        std::string                                        levelId;
        std::filesystem::path                              worldsRoot;
        std::shared_ptr<DeleteCompletion>                  completion;
        std::chrono::steady_clock::time_point              startedAt{};
        std::chrono::steady_clock::time_point              nextCheckAt{};
        std::chrono::steady_clock::time_point              lastRefreshLogAt{};
        std::chrono::steady_clock::time_point              lastPreCallLogAt{};
        int                                                attempts{0};
        bool                                               loggedRefresh{false};
        bool                                               loggedMissingHasFn{false};
    };

    auto const startNow = std::chrono::steady_clock::now();
    auto       op       = std::make_shared<DeleteOp>();
    op->levelId         = std::move(levelId);
    op->worldsRoot      = std::move(worldsRoot);
    op->completion      = std::move(completion);
    op->startedAt       = startNow;
    op->nextCheckAt     = startNow;

    auto stepFn = std::make_shared<std::function<void(std::shared_ptr<DeleteOp>, void*)>>();
    *stepFn     = [this,
               stepWeak = std::weak_ptr<std::function<void(std::shared_ptr<DeleteOp>, void*)>>(stepFn),
               validateWorldDeletePath,
               removeDirSafe,
               kCacheEvictRetryInterval,
               kCacheEvictLogInterval,
               kMaxDeleteRetryDuration](std::shared_ptr<DeleteOp> state, void* ci) {
        auto requeue = [&] {
            if (auto selfStep = stepWeak.lock()) {
                enqueueGameTask(
                    [state, selfStep](void* nextCi) { (*selfStep)(state, nextCi); },
                    /*notifyOnDiscard=*/true
                );
            } else {
                state->completion->settle(false);
            }
        };

        if (mStopping.load(std::memory_order_acquire)) {
            state->completion->settle(false);
            return;
        }
        auto const now = std::chrono::steady_clock::now();
        if (state->attempts > 0 && now < state->nextCheckAt) {
            requeue();
            return;
        }

        AndroidGameAnchors const& a = mDetourAnchors;
        if (!isSanePtr(ci)) {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: delete replay world skipped because ClientInstance is invalid id="
                    + state->levelId
            );
            state->completion->settle(false);
            return;
        }

        void* mg = getMinecraftGamePtr(ci, a);
        if (isSanePtr(mg) && detail::isAnyServerActive(mg, a)) {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: skipped deleting replay world while server active id=" + state->levelId
            );
            state->completion->settle(false);
            return;
        }

        std::filesystem::path targetPath;
        if (!validateWorldDeletePath(state->levelId, state->worldsRoot, targetPath)) {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: rejected unsafe replay world delete target id=" + state->levelId
            );
            state->completion->settle(false);
            return;
        }

        auto resolveLlcSlot = [&](void* llcPtr, int slot) -> uintptr_t {
            if (!isSanePtr(llcPtr) || slot < 0 || (a.llcSlotCount > 0 && slot >= a.llcSlotCount)) return 0;
            uintptr_t const llcVt = readField<uintptr_t>(llcPtr, 0);
            if (!isSaneAddr(llcVt)) return 0;
            uintptr_t const fn = readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(llcVt)), slot * 8);
            return isCodePtrInImage(fn, a) ? mc::stripTag(fn) : 0;
        };
        using LlcHasLevelFn = bool (*)(void*, McLibcxxString const*);
        using LlcDeleteFn   = void (*)(void*, McLibcxxString const*);
        using LlcRefreshFn  = void (*)(void*, McLibcxxString const*);

        void*      llc   = getLevelListCachePtr(mg, a);
        auto const hasFn = reinterpret_cast<LlcHasLevelFn>(resolveLlcSlot(llc, a.llcHasLevelWithIdSlot));
        auto const delFn = reinterpret_cast<LlcDeleteFn>(resolveLlcSlot(llc, a.llcDeleteLevelSlot));
        auto const refFn = reinterpret_cast<LlcRefreshFn>(resolveLlcSlot(llc, a.llcRefreshLevelSlot));

        // Match the read-only libc++ string ABI layout used by applyWorldResourcePacksOnGameThread.
        // Note: replay world IDs are 61 bytes (__playback_replay_world__ + UUID), always long-mode (> 22B).
        McLibcxxString levelIdArg{};
        std::string    ownedLevelId;
        if (state->levelId.size() <= 22u) {
            auto* bytes = reinterpret_cast<uint8_t*>(&levelIdArg);
            bytes[0]    = static_cast<uint8_t>(state->levelId.size() << 1u);
            std::memcpy(bytes + 1, state->levelId.data(), state->levelId.size());
            bytes[1u + state->levelId.size()] = '\0';
        } else {
            ownedLevelId.assign(state->levelId);
            levelIdArg.words[0] = static_cast<uint64_t>((ownedLevelId.size() + 1u) | 1ULL);
            levelIdArg.words[1] = static_cast<uint64_t>(ownedLevelId.size());
            levelIdArg.words[2] = reinterpret_cast<uint64_t>(ownedLevelId.c_str());
        }

        std::error_code existsEc;
        bool const      existsBefore = std::filesystem::exists(targetPath, existsEc);
        bool const      shouldLogPre =
            state->attempts == 0 || (now - state->lastPreCallLogAt >= kCacheEvictLogInterval);
        if (shouldLogPre) {
            state->lastPreCallLogAt = now;
            game::system::log(
                game::activeContext(),
                game::LogLevel::Info,
                "AndroidGameRuntime: deleteWorldAsync pre-check id=" + state->levelId
                    + " attempt=" + std::to_string(state->attempts + 1)
                    + " existsBefore=" + (existsBefore ? "true" : "false")
                    + " hasFn=" + (hasFn ? "true" : "false")
                    + " delFn=" + (delFn ? "true" : "false")
                    + " refFn=" + (refFn ? "true" : "false")
                    + " len=" + std::to_string(state->levelId.size())
            );
        }
        if (!hasFn && (!state->loggedMissingHasFn || shouldLogPre)) {
            state->loggedMissingHasFn = true;
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: LevelListCache::hasLevelWithId unavailable; cannot verify cache eviction id="
                    + state->levelId + " attempt=" + std::to_string(state->attempts + 1)
            );
        }
        bool const cachedBefore = hasFn ? hasFn(llc, &levelIdArg) : false;

        bool const willCallDelete = delFn
            && ((!hasFn && state->attempts == 0) || (hasFn && cachedBefore && (state->attempts == 0 || existsBefore)));
        bool nativeDeleteCalled = false;
        if (willCallDelete) {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Info,
                "AndroidGameRuntime: calling LevelListCache::deleteLevel id=" + state->levelId
                    + " attempt=" + std::to_string(state->attempts + 1)
                    + " existsBefore=" + (existsBefore ? "true" : "false")
                    + " cachedBefore=" + (cachedBefore ? "true" : "false")
            );
            delFn(llc, &levelIdArg);
            nativeDeleteCalled = true;
            game::system::log(
                game::activeContext(),
                game::LogLevel::Info,
                "AndroidGameRuntime: LevelListCache::deleteLevel returned id=" + state->levelId
                    + " attempt=" + std::to_string(state->attempts + 1)
            );
        }

        bool            removedDirectly = false;
        std::error_code postEc;
        bool const      stillExists = std::filesystem::exists(targetPath, postEc);
        bool            diskClear   = !postEc && !stillExists;
        if (!diskClear) {
            if (removeDirSafe(state->levelId, state->worldsRoot)) {
                std::error_code recheckEc;
                diskClear       = !std::filesystem::exists(targetPath, recheckEc) && !recheckEc;
                removedDirectly = true;
            }
        }

        bool       stillCached = hasFn ? hasFn(llc, &levelIdArg) : false;
        bool const shouldLogRefresh =
            !state->loggedRefresh || (now - state->lastRefreshLogAt >= kCacheEvictLogInterval);
        if (refFn && ((stillCached && (diskClear || removedDirectly)) || (removedDirectly && !hasFn))) {
            if (shouldLogRefresh) {
                state->loggedRefresh    = true;
                state->lastRefreshLogAt = now;
                game::system::log(
                    game::activeContext(),
                    game::LogLevel::Info,
                    "AndroidGameRuntime: refreshing LevelListCache for deleted replay world id=" + state->levelId
                        + " attempt=" + std::to_string(state->attempts + 1)
                        + " diskClear=" + (diskClear ? "true" : "false")
                        + " stillCachedBefore=" + (stillCached ? "true" : "false")
                );
            }
            refFn(llc, &levelIdArg);
            if (hasFn) stillCached = hasFn(llc, &levelIdArg);
            if (shouldLogRefresh) {
                game::system::log(
                    game::activeContext(),
                    game::LogLevel::Info,
                    "AndroidGameRuntime: LevelListCache::refreshLevel returned id=" + state->levelId
                        + " attempt=" + std::to_string(state->attempts + 1)
                        + " stillCachedAfter=" + (stillCached ? "true" : "false")
                );
            }
        } else if (stillCached && shouldLogRefresh) {
            state->loggedRefresh    = true;
            state->lastRefreshLogAt = now;
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: replay world still cached in LevelListCache without refresh slot id="
                    + state->levelId
            );
        }

        if (diskClear && !stillCached) {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Info,
                "AndroidGameRuntime: deleted replay world id=" + state->levelId
                    + " ok=true attempts=" + std::to_string(state->attempts + 1)
                    + " nativeDelete=" + (nativeDeleteCalled ? "true" : "false")
                    + " removedDirectly=" + (removedDirectly ? "true" : "false")
            );
            state->completion->settle(true);
            return;
        }

        if (now - state->startedAt >= kMaxDeleteRetryDuration) {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Warn,
                "AndroidGameRuntime: timed out deleting replay world id=" + state->levelId
                    + " diskClear=" + (diskClear ? "true" : "false")
                    + " stillCached=" + (stillCached ? "true" : "false")
            );
            state->completion->settle(false);
            return;
        }

        ++state->attempts;
        state->nextCheckAt = now + kCacheEvictRetryInterval;
        requeue();
    };

    enqueueGameTask([op, stepFn](void* ci) { (*stepFn)(op, ci); }, /*notifyOnDiscard=*/true);
}

void AndroidGameRuntime::captureWorldsBasePath(void* mg, AndroidGameAnchors const& anchors) {
    if (mWorldsPathCaptured.load(std::memory_order_acquire) || !isSanePtr(mg) || anchors.llcGetBasePathSlot < 0) {
        return;
    }

    void* llc = getLevelListCachePtr(mg, anchors);
    if (!isSanePtr(llc)) {
        return;
    }

    uintptr_t const llcVt = readField<uintptr_t>(llc, 0);
    if (!isSaneAddr(llcVt)) {
        return;
    }

    uintptr_t const fn =
        readField<uintptr_t>(reinterpret_cast<void const*>(mc::stripTag(llcVt)), anchors.llcGetBasePathSlot * 8);
    if (!isCodePtrInImage(fn, anchors)) {
        return;
    }

    using LlcGetBasePathFn = McLibcxxString (*)(void* llc);
    McLibcxxString raw     = reinterpret_cast<LlcGetBasePathFn>(mc::stripTag(fn))(llc);
    std::string    base    = decodeAndFreeMcString(raw, mMcDeleteFn.load(std::memory_order_acquire));
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    if (base.empty()) {
        return;
    }

    std::filesystem::path p = core::util::utf8ToPath(base);
    if (p.filename() != "minecraftWorlds") {
        p /= "minecraftWorlds";
    }

    {
        std::lock_guard lock(mWorldsPathMutex);
        if (mWorldsBasePath.empty()) {
            mWorldsBasePath = std::move(p);
        }
    }
    mWorldsPathCaptured.store(true, std::memory_order_release);
}

// Persistent items

bool AndroidGameRuntime::hasPersistentItemHooks() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load() && a.hasPersistentItemHooks() && hasPersistentNbtHooks(a)
        && isValidVtable(a.vtableActor, a) && isValidVtable(a.vtableItemStack, a)
        && isValidVtable(a.vtableItemStackBase, a) && isCodePtrInImage(a.ciGetLevelVa, a)
        && isCodePtrInImage(a.levelFetchEntityVa, a) && isCodePtrInImage(a.levelGetRuntimeEntityVa, a)
        && isCodePtrInImage(a.itemStackBaseLoadVa, a) && isCodePtrInImage(a.itemStackFromTagVa, a)
        && isCodePtrInImage(a.itemStackDtorVa, a) && isCodePtrInImage(a.actorSetCarriedItemVa, a)
        && isCodePtrInImage(a.actorSetOffhandSlotVa, a) && isCodePtrInImage(a.actorSetArmorVa, a);
}

bool AndroidGameRuntime::applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry) {
    if (!isOnGameThread() || !hasPersistentItemHooks()) return false;
    using Mode = core::format::PersistentItemDecodeMode;
    auto const mode = core::format::planPersistentItemDecode(entry.wasNonEmpty, !entry.itemNbt.empty());
    constexpr std::string_view emptyCompound{"\x0a\x00\x00\x00", 4};
    std::string_view nbt;
    switch (mode) {
    case Mode::ClearEmpty: nbt = emptyCompound; break;
    case Mode::DecodeNonEmpty: nbt = entry.itemNbt; break;
    case Mode::InvalidMissingNbt: return false;
    }

    auto const& a  = mDetourAnchors;
    void* const ci = mClientInstance.load();
    if (!isSanePtr(ci)) return false;
    void* const level = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci);
    if (!isSanePtr(level)) return false;

    using core::protocol::kRecordedPlayerRuntimeId;
    using core::protocol::kRecordedPlayerUniqueId;
    using FetchEntity      = void* (*)(void*, int64_t, bool);
    using GetRuntimeEntity = void* (*)(void*, uint64_t, bool);
    bool const recorded =
        entry.actorUniqueId == kRecordedPlayerUniqueId || entry.actorRuntimeId == kRecordedPlayerRuntimeId;
    auto const uniqueId  = recorded ? kRecordedPlayerUniqueId : entry.actorUniqueId;
    auto const runtimeId = recorded ? kRecordedPlayerRuntimeId : entry.actorRuntimeId;
    void*      actor     = nullptr;
    if (uniqueId != 0) {
        auto const fn = resolveInstanceVtableFn(level, a.levelFetchEntitySlot, a.levelFetchEntityVa, a);
        if (fn) actor = reinterpret_cast<FetchEntity>(fn)(level, uniqueId, false);
    }
    if (!isSanePtr(actor) && runtimeId != 0) {
        auto const fn = resolveInstanceVtableFn(level, a.levelGetRuntimeEntitySlot, a.levelGetRuntimeEntityVa, a);
        if (fn) actor = reinterpret_cast<GetRuntimeEntity>(fn)(level, runtimeId, false);
    }
    if (!isSanePtr(actor)) return false;

    try {
        ScopedCapturedItemRegistry registry(*this);
        auto const tag = readPersistentTag(a, nbt);
        if (!tag) return false;

        using FromTag = McItemStackSret (*)(void const*);
        auto item     = reinterpret_cast<FromTag>(mc::stripTag(a.itemStackFromTagVa))(tag.get());
        // D1 destroys the game object but leaves the caller-owned sret storage in place.
        std::unique_ptr<void, McDestructor> const destroyItem{
            item.bytes,
            reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa))
        };
        if (mode == Mode::DecodeNonEmpty) {
            void const* itemPtr = nullptr;
            std::memcpy(&itemPtr, item.bytes + 0x08, sizeof(itemPtr));
            if (item.bytes[0x23] == 0 || (!itemPtr && item.bytes[0x22] == 0)) return false;
        }

        using Slot     = core::format::PersistentItemSlotKind;
        using SetHand  = void (*)(void*, void const*);
        using SetArmor = void (*)(void*, int, void const*);
        if (entry.slot == Slot::MainHand) {
            auto const fn = resolveInstanceVtableFn(actor, a.actorSetCarriedItemSlot, a.actorSetCarriedItemVa, a);
            if (!fn) return false;
            reinterpret_cast<SetHand>(fn)(actor, item.bytes);
        } else if (entry.slot == Slot::Offhand) {
            auto const fn = resolveInstanceVtableFn(actor, a.actorSetOffhandSlotSlot, a.actorSetOffhandSlotVa, a);
            if (!fn) return false;
            reinterpret_cast<SetHand>(fn)(actor, item.bytes);
        } else if (entry.slot >= Slot::ArmorHead && entry.slot <= Slot::ArmorBody) {
            int const  slot = static_cast<int>(entry.slot) - static_cast<int>(Slot::ArmorHead);
            auto const fn   = resolveInstanceVtableFn(actor, a.actorSetArmorSlot, a.actorSetArmorVa, a);
            if (!fn) return false;
            reinterpret_cast<SetArmor>(fn)(actor, slot, item.bytes);
        } else {
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

// Dimension state, teleport and acknowledgement

bool AndroidGameRuntime::hasDimensionProfileBinding() const noexcept {
    auto const& a = mDetourAnchors;
    return !mStopping.load(std::memory_order_acquire) && a.dimensionHeightRangeOff >= 0 && a.ciGetLevelVa != 0
        && a.clientLevelGetDimensionVa != 0;
}

std::pair<int32_t, int32_t>
AndroidGameRuntime::readDimensionHeightRange(int32_t dimensionId, bool* outDegraded) const noexcept {
    auto const& a = mDetourAnchors;
    if (dimensionId >= 0 && isOnGameThread() && hasDimensionProfileBinding() && isCodePtrInImage(a.ciGetLevelVa, a)
        && isCodePtrInImage(a.clientLevelGetDimensionVa, a)) {
        void* const ci    = mClientInstance.load(std::memory_order_acquire);
        void* const level = isSanePtr(ci) ? reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetLevelVa))(ci) : nullptr;
        if (isSanePtr(level)) {
            auto const        lookup = reinterpret_cast<GetDimensionFn>(mc::stripTag(a.clientLevelGetDimensionVa));
            WeakRefSret const ref    = lookup(level, dimensionId);
            int16_t           range[2]{};
            if (isSanePtr(ref.ptr)
                && readProcessMemory(
                    reinterpret_cast<uintptr_t>(ref.ptr) + a.dimensionHeightRangeOff,
                    sizeof(range),
                    range
                )
                && range[0] < range[1] && range[0] >= -2048 && range[1] <= 2048) {
                if (outDegraded) *outDegraded = false;
                return {range[0], range[1]};
            }
        }
    }

    if (outDegraded) *outDegraded = true;
    return {};
}

bool AndroidGameRuntime::canChangeDimension() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasDimensionTeleportHooks()
        && mServerSubTickHooked.load(std::memory_order_acquire) && mDetourAnchors.hasDimensionAckHooks()
        && mLoopbackSendHooked.load(std::memory_order_acquire);
}

int32_t AndroidGameRuntime::readLocalDimensionId() const noexcept {
    // Replay tick thread: the game thread publishes the id from onClientInstanceUpdate.
    return mLocalDimensionId.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::hasObservedLocalDimension() const noexcept { return mLocalDimensionReadLatch.hasObserved(); }

bool AndroidGameRuntime::isDimensionTransitionScreenVisible() const noexcept {
    // Same thread split as readLocalDimensionId: the thunks run on the game thread only.
    return mDimensionTransitionScreen.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isWaitingForDimensionAck() const noexcept {
    return mLocalDimensionWaitingForAck.load(std::memory_order_acquire);
}

auto AndroidGameRuntime::readDimensionTransitionSnapshot() const noexcept
    -> decltype(std::declval<AndroidGameRuntime const&>().readDimensionTransitionSnapshot()) {
    std::lock_guard                             lock(mDimensionMutex);
    decltype(readDimensionTransitionSnapshot()) snapshot;
    snapshot.localDimensionId     = readLocalDimensionId();
    snapshot.playerAvailable      = mLocalPlayerAvailable;
    snapshot.clientAvailable      = mClientAvailable;
    snapshot.waitingForAck        = mLocalDimensionWaitingForAck.load(std::memory_order_acquire);
    snapshot.loadingScreenVisible = isDimensionTransitionScreenVisible();
    snapshot.readyToRender        = isInWorld() && snapshot.clientAvailable && !snapshot.loadingScreenVisible;
    return snapshot;
}

void AndroidGameRuntime::clearDimensionRuntime(bool endSession) {
    if (endSession) clearCachedReplaySkins();
    std::optional<PendingDimensionTeleport> pending;
    {
        std::scoped_lock lock(mDimensionMutex, mTickDedupMutex);
        resetObserverPulse();
        if (endSession) {
            mWorldSessionId.store(0, std::memory_order_release);
            mObservedLevelId.clear();
            mObservedWorldName.clear();
            mLocalGameType.store(-1, std::memory_order_release);
            setLevelDefaultGameType(-1);
            mPauseScreenSeen.store(false, std::memory_order_release);
            mPauseControlsBound.store(false, std::memory_order_release);
        }
        mClientLevel.store(nullptr, std::memory_order_release);
        game::publishLevel(mClientLevel.load(), mClientNetworkHandler.load(), worldSessionId());
        mServerLevelAtomic.store(nullptr, std::memory_order_release);
        mClientTickDeduplicator.reset();
        mLocalDimensionId.store(-1, std::memory_order_release);
        mDimensionTransitionScreen.store(false, std::memory_order_release);
        mClientAvailable             = false;
        mLocalPlayerAvailable        = false;
        mLocalDimensionWaitingForAck.store(false, std::memory_order_release);
        mLocalIdentityWorldSessionId = 0;
        mLocalPlayerUniqueId.reset();
        mLocalPlayerRuntimeId = 0;
        mLocalPlayerUuid      = {};
        mServerLevel          = nullptr;
        mLoopbackSender       = nullptr;
        ++mDimensionRequestSerial;
        pending.swap(mPendingDimensionTeleport);
    }
    if (pending && pending->completion) {
        pending->completion({pending->request.generation, game::Teleport::Outcome::Cancelled});
    }
}

void AndroidGameRuntime::requestDimensionTeleport(
    game::Teleport::Argument request,
    game::Teleport::Callback completion
) {
    using Status = game::Teleport::Outcome;
    if (request.cancellation.isCancelled()) {
        if (completion) completion({request.generation, Status::Cancelled});
        return;
    }
    // WorldSessionDriver also issues same-dimension moves. Only the observer owns this token.
    bool observer = false;
    if (request.relocateWithinDimension && request.cancellation.state) {
        auto& context = game::activeContext();
        std::lock_guard lock(context.mutex);
        observer = context.observerCancel == request.cancellation.state;
    }
    std::unique_lock lock(mDimensionMutex);
    auto const&      a      = mDetourAnchors;
    char const*      reason = nullptr;
    if (mStopping.load()) reason = "runtime stopping";
    else if (!request.targetPose) reason = "missing target pose";
    else if (!a.hasDimensionTeleportHooks() || !mServerSubTickHooked.load()) reason = "missing server hooks";
    else if (!isSanePtr(mServerLevel)) reason = "missing server level";
    else if (!mLocalPlayerUuid[0] && !mLocalPlayerUuid[1]) reason = "missing player UUID";
    if (reason) {
        lock.unlock();
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: dimension teleport {} failed: {}",
            request.generation,
            reason
        );
        if (completion) completion({request.generation, Status::Failed});
        return;
    }
    auto const serial = ++mDimensionRequestSerial;
    resetObserverPulse();
    PendingDimensionTeleport
         task{std::move(request), std::move(completion), mLocalPlayerUuid, readLocalDimensionId(), mServerLevel};
    auto previous = std::exchange(mPendingDimensionTeleport, std::nullopt);
    if (previous && previous->completion) {
        // Complete the old request before publishing its replacement. The callback may re-enter or leave the world.
        lock.unlock();
        previous->completion({previous->request.generation, Status::Cancelled});
        lock.lock();
    }
    if (serial != mDimensionRequestSerial || mStopping.load() || task.request.cancellation.isCancelled()) {
        lock.unlock();
        if (task.completion) task.completion({task.request.generation, Status::Cancelled});
        return;
    }
    auto const target = task.request.targetDimensionId;
    bool const changing = !task.request.relocateWithinDimension;
    mPendingDimensionTeleport.emplace(std::move(task));
    auto const& pending = *mPendingDimensionTeleport;
    if (observer && pending.fromDim == target && readLocalDimensionId() == target && pending.serverLevel == mServerLevel
        && mReplayIsolationActive.load() && mSuppressServerSubTick.load())
        bindObserverPulse(mServerLevel, pending.request.cancellation.state);
    lock.unlock();
    if (changing) mc::dispatchDimensionTransitionPending(game::activeContext(), target);
}

void AndroidGameRuntime::cancelObserverServerTeleport(std::shared_ptr<std::atomic_bool> const& cancel) noexcept {
    // Wait for any committed move without holding the context or dimension lock.
    if (cancel) {
        std::lock_guard execLock(mObserverTeleportExecMutex);
        cancel->store(true, std::memory_order_release);
    }
    std::lock_guard lock(mDimensionMutex);
    resetObserverPulse();
}

bool AndroidGameRuntime::executeDimensionTeleport(void* serverLevel, PendingDimensionTeleport const& task) {
    auto const& a       = mDetourAnchors;
    auto const& request = task.request;
    auto const  target  = request.targetDimensionId;
    auto const fail = [&](char const* step) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: executeDimensionTeleport failed ({}) generation={} fromDim={} target={}",
            step,
            request.generation,
            task.fromDim,
            target
        );
        return false;
    };
    if (request.cancellation.isCancelled() || mStopping.load()) return false;
    if (task.fromDim < 0) return fail("invalid fromDim");
    if (target < 0) return fail("invalid target");
    auto const getDimension = resolveInstanceVtableFn(
        serverLevel,
        a.serverLevelGetOrCreateDimensionSlot,
        a.serverLevelGetOrCreateDimensionVa,
        a
    );
    if (!getDimension) return fail("resolve getOrCreateDimension");
    // Discard the WeakRef without releasing its control block, as in pinWeatherOnGameThread.
    WeakRefSret const dimRef = reinterpret_cast<GetDimensionFn>(getDimension)(serverLevel, target);
    if (!isSanePtr(dimRef.ptr)) return fail("invalid dimension pointer");
    using GetPlayerFn    = void* (*)(void*, uint64_t const*);
    auto const getPlayer = resolveInstanceVtableFn(serverLevel, a.serverLevelGetPlayerByUuidSlot, 0, a);
    if (!getPlayer) return fail("resolve getPlayerByUuid");
    void* const serverPlayer = reinterpret_cast<GetPlayerFn>(getPlayer)(serverLevel, task.uuid.data());
    if (request.cancellation.isCancelled() || mStopping.load()) return false;
    if (!isSanePtr(serverPlayer)) return fail("invalid server player pointer");

    struct Position {
        float x, y, z;
    };
    auto const&    pose = *request.targetPose;
    Position const toPos{pose.x, pose.y, pose.z};
    if (request.relocateWithinDimension && task.fromDim == target) {
        using TeleportFn    = void (*)(void*, Position const*, bool, int32_t, int32_t, bool);
        auto const teleport = resolveInstanceVtableFn(serverPlayer, a.actorTeleportToSlot, 0, a);
        if (!teleport) return fail("resolve teleportTo");
        std::lock_guard execLock(mObserverTeleportExecMutex);
        if (request.cancellation.isCancelled() || mStopping.load()) return false;
        reinterpret_cast<TeleportFn>(teleport)(serverPlayer, &toPos, true, 0, 1, false);
    } else {
        struct RawChangeDimensionRequest {
            int32_t  state, fromDim, toDim;
            Position fromPos, toPos;
            uint8_t  usePortal, respawn;
            uint16_t padding;
            void*    agentTag;
        };
        static_assert(sizeof(RawChangeDimensionRequest) == 0x30);
        using ChangeFn    = void (*)(void*, void*, RawChangeDimensionRequest*);
        auto const change = resolveInstanceVtableFn(serverLevel, a.levelRequestPlayerChangeDimensionSlot, 0, a);
        if (!change) return fail("resolve requestPlayerChangeDimension");
        RawChangeDimensionRequest req{0, task.fromDim, target, toPos, toPos, 0, 0, 0, nullptr};
        reinterpret_cast<ChangeFn>(change)(serverLevel, serverPlayer, &req);
    }
    return true;
}

bool AndroidGameRuntime::sendDimensionChangeAck() {
    auto const& a = mDetourAnchors;
    void*       sender;
    uint64_t    runtimeId;
    {
        std::lock_guard lock(mDimensionMutex);
        if (mStopping.load() || !a.hasDimensionAckHooks() || !mLoopbackSendHooked.load()
            || !loadOrigPtr(mOrigLoopbackSend) || !isSanePtr(mLoopbackSender) || !mLocalPlayerRuntimeId)
            return false;
        sender    = mLoopbackSender;
        runtimeId = mLocalPlayerRuntimeId;
    }
    return runOnGameThreadSync([this, sender, runtimeId] {
        TrampolineLease lease;
        {
            std::lock_guard lock(mDimensionMutex);
            if (mStopping.load() || mLoopbackSender != sender || mLocalPlayerRuntimeId != runtimeId) return false;
        }
        auto const origLoopbackSend = reinterpret_cast<LoopbackSendFn>(loadOrigPtr(mOrigLoopbackSend));
        if (!origLoopbackSend) return false;
        auto pkt = createNativePacket(36);
        if (!pkt.ptr) return false;
        writeField(pkt.ptr, mDetourAnchors.packets.playerActionActionOff, int32_t{14});
        writeField(pkt.ptr, mDetourAnchors.packets.playerActionRuntimeIdOff, runtimeId);
        origLoopbackSend(sender, pkt.ptr);
        releaseNativeSharedPtr(pkt);
        return true;
    });
}

void AndroidGameRuntime::updateLocalDimensionSnapshot(void* ci) noexcept {
    AndroidGameAnchors const& a = mDetourAnchors;

    bool transition = false;
    if (isSanePtr(ci) && a.hasDimensionTransitionScreenHooks()) {
        if (isCodePtrInImage(a.ciIsProgressScreenVa, a)) {
            transition = reinterpret_cast<CiBoolFn>(mc::stripTag(a.ciIsProgressScreenVa))(ci);
        }
        if (!transition && isCodePtrInImage(a.ciIsWorldLoadingProgressScreenVa, a)) {
            transition = reinterpret_cast<CiBoolFn>(mc::stripTag(a.ciIsWorldLoadingProgressScreenVa))(ci);
        }
    }
    bool const clientAvailable = mInWorld.load(std::memory_order_acquire) && isSanePtr(ci);
    void*      lp              = nullptr;
    if (clientAvailable && isCodePtrInImage(a.ciGetLocalPlayerVa, a)) {
        lp = reinterpret_cast<CiGetLocalPlayerFn>(mc::stripTag(a.ciGetLocalPlayerVa))(ci);
    }
    uint8_t                 waiting{};
    std::optional<int64_t>  uniqueId;
    uint64_t                runtimeId{};
    std::array<uint64_t, 2> uuid{};

    // Dimension id is the DimensionTypeComponent reached from the Actor pointer itself, not an Actor
    // field and not Actor+8. The getter aborts when the component is missing, so it runs only on the
    // game thread, only for a local player already spawned in the world, and only after a fault-safe
    // probe of the same entt layout says the component is present. Otherwise the cache stays -1.
    int32_t id = -1;
    if (isSanePtr(lp)) {
        uintptr_t const actorAddress = reinterpret_cast<uintptr_t>(lp);
        auto const      probe        = [actorAddress](uint32_t component, int32_t stride, int32_t offset, auto& value) {
            if (stride <= 0 || offset < 0) return;
            auto const result = probeEntityComponentBytes(
                readProcessMemory,
                actorAddress,
                component,
                stride,
                offset,
                &value,
                sizeof(value)
            );
            if (result.stage != ProbeStage::ok) value = {};
        };
        probe(kLocalPlayerDimensionWaitComponentId, a.dimensionWaitComponentStride, 0, waiting);
        probe(kRuntimeIdComponentId, sizeof(runtimeId), 0, runtimeId);
        uniqueId = probeEnttActorComponent<int64_t>(actorAddress, kActorUniqueIdComponentId);
        probe(kUserEntityIdentifierComponentId, a.userEntityIdComponentStride, a.userEntityIdUuidOff, uuid);
        if (a.hasLocalDimensionHooks() && isCodePtrInImage(a.dimensionTypeGetterVa, a)) {
            // The getter and the probe both take the Actor pointer unchanged. Adding 8 lands the
            // registry and entity loads on the wrong fields.
            if (!mLoggedDimensionProbeBase) {
                mLoggedDimensionProbeBase = true;
                playback::log::info(
                    game::activeContext(),
                    "AndroidGameRuntime: [DimProbe] base={:#x} actor={:#x}",
                    actorAddress,
                    actorAddress
                );
            }
            ProbeResult const probed = probeDimensionTypeComponent(
                [](uintptr_t address, size_t bytes, void* out) noexcept {
                    return readProcessMemory(address, bytes, out);
                },
                actorAddress
            );
            if (probed.stage != ProbeStage::ok) {
                uint64_t const frame = mUpdateTicks.load(std::memory_order_relaxed);
                if (frame - mDimensionProbeLogTick >= 20u) {
                    mDimensionProbeLogTick = frame;
                    playback::log::info(
                        game::activeContext(),
                        "AndroidGameRuntime: [DimProbe] stage={} reg={:#x} id={:#x} buckets={} node={:#x} page={} "
                        "pages={} raw={:#x}",
                        probeStageName(probed.stage),
                        probed.registry,
                        probed.entityId,
                        probed.bucketCount,
                        probed.nodeIndex,
                        probed.pageIndex,
                        probed.pageCount,
                        probed.raw
                    );
                }
            } else {
                if (!mLoggedDimensionProbe.exchange(true, std::memory_order_acq_rel)) {
                    playback::log::info(game::activeContext(), "AndroidGameRuntime: [DimProbe] ok");
                }
                int32_t const raw = reinterpret_cast<DimensionTypeGetterFn>(mc::stripTag(a.dimensionTypeGetterVa))(lp);
                if (raw >= 0) {
                    id                     = raw;
                    int32_t const previous = mLocalDimensionId.load(std::memory_order_relaxed);
                    if (!mLoggedDimensionId.exchange(true, std::memory_order_acq_rel) || previous != id) {
                        playback::log::info(game::activeContext(), "AndroidGameRuntime: local dimension id {}", id);
                    }
                }
            }
        }
    }
    std::lock_guard lock(mDimensionMutex);
    if (mStopping.load(std::memory_order_acquire)) return;
    mClientAvailable             = clientAvailable;
    mLocalPlayerAvailable        = isSanePtr(lp);
    mLocalDimensionWaitingForAck.store(waiting != 0, std::memory_order_release);
    mLocalIdentityWorldSessionId = mWorldSessionId.load(std::memory_order_acquire);
    mLocalPlayerUniqueId         = uniqueId;
    mLocalPlayerRuntimeId        = runtimeId;
    mLocalPlayerUuid             = uuid;
    mDimensionTransitionScreen.store(transition, std::memory_order_release);
    // A later frame that cannot read again keeps the latch: one successful id makes reads supported.
    mLocalDimensionReadLatch.observe(id);
    if (readLocalDimensionId() != id) resetObserverPulse();
    mLocalDimensionId.store(id, std::memory_order_release);
}

// Resource pack repository and replay mounts

bool AndroidGameRuntime::hasResourcePackRepoHooks() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mDetourAnchors.hasResourcePackRepoHooks()
        && canVerifyReplayPacks(mDetourAnchors);
}

bool AndroidGameRuntime::areResourcePacksReady() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mUpdateHooked.load(std::memory_order_acquire)
        && mResourcePackRepoReady.load(std::memory_order_acquire);
}

bool AndroidGameRuntime::isPackEmbeddingReady() const noexcept {
    return areResourcePacksReady() && isPacketCaptureReady();
}

void* AndroidGameRuntime::getResourcePackRepositoryOnGameThread() const noexcept {
    if (!isOnGameThread() || !hasResourcePackRepoHooks()) {
        return nullptr;
    }
    void* const ci = mClientInstance.load(std::memory_order_acquire);
    if (!isSanePtr(ci)) {
        return nullptr;
    }
    AndroidGameAnchors const& a     = mDetourAnchors;
    auto const                ready = [&a](void* rpr) {
        return resolveRprVtableFn(rpr, a.rprRefreshPacksSlot, a.rprRefreshPacksVa, a)
            && resolveRprVtableFn(rpr, a.rprAddWorldPackSourceSlot, a.rprAddWorldPackSourceVa, a)
            && resolveRprVtableFn(rpr, a.rprAddWorldResourcePacksSlot, a.rprAddWorldResourcePacksVa, a)
            && resolveRprVtableFn(rpr, a.rprRemovePacksLoadedFromWorldSlot, a.rprRemovePacksLoadedFromWorldVa, a)
            && resolveRprVtableFn(rpr, a.rprIsResourcePackLoadedSlot, a.rprIsResourcePackLoadedVa, a);
    };
    // The CI repository getter dereferences MinecraftGame without checking it during transitions.
    auto const  getGame = resolveInstanceVtableFn(ci, a.ciGetMinecraftGameSlot, a.ciGetMinecraftGameVa, a);
    void* const mg      = getGame ? reinterpret_cast<CiPtrFn>(getGame)(ci) : getMinecraftGamePtr(ci, a);
    if (!isSanePtr(mg)) return nullptr;
    if (isCodePtrInImage(a.ciGetResourcePackRepoVa, a)) {
        void* const rpr = reinterpret_cast<CiPtrFn>(mc::stripTag(a.ciGetResourcePackRepoVa))(ci);
        if (ready(rpr)) {
            return rpr;
        }
    }
    if (a.mgResourcePackRepoOff >= 0) {
        void* const rpr = readField<void*>(mg, a.mgResourcePackRepoOff);
        if (ready(rpr)) return rpr;
    }
    if (isCodePtrInImage(a.mgGetResourcePackRepoVa, a)) {
        void* const rpr = reinterpret_cast<MgPtrFn>(mc::stripTag(a.mgGetResourcePackRepoVa))(mg);
        if (ready(rpr)) return rpr;
    }
    return nullptr;
}

bool AndroidGameRuntime::refreshResourcePacksOnGameThread() const noexcept {
    void* const rpr = getResourcePackRepositoryOnGameThread();
    if (!isSanePtr(rpr)) {
        return false;
    }
    AndroidGameAnchors const& a  = mDetourAnchors;
    uintptr_t const           fn = resolveRprVtableFn(rpr, a.rprRefreshPacksSlot, a.rprRefreshPacksVa, a);
    if (fn == 0) {
        return false;
    }
    reinterpret_cast<RprVoidFn>(fn)(rpr);
    return true;
}

bool AndroidGameRuntime::applyWorldResourcePacksOnGameThread(
    std::string_view worldPath,
    bool             refreshPacks
) const noexcept {
    if (worldPath.empty()) {
        return false;
    }
    void* const rpr = getResourcePackRepositoryOnGameThread();
    if (!isSanePtr(rpr)) {
        return false;
    }
    AndroidGameAnchors const& a  = mDetourAnchors;
    uintptr_t const           fn = resolveRprVtableFn(
        rpr,
        refreshPacks ? a.rprAddWorldResourcePacksSlot : a.rprAddWorldPackSourceSlot,
        refreshPacks ? a.rprAddWorldResourcePacksVa : a.rprAddWorldPackSourceVa,
        a
    );
    if (fn == 0) {
        return false;
    }

    // Both add calls return void. Require a transition to our exact source on the same live repository.
    auto const* currentPath = static_cast<char const*>(rpr) + a.rprCurrentWorldPathOff;
    if (viewMcLibcxxString(currentPath) == worldPath) return false;
    McLibcxxString rawPath{};
    std::string    ownedPath;
    if (worldPath.size() <= 22u) {
        auto* bytes = reinterpret_cast<uint8_t*>(&rawPath);
        bytes[0]    = static_cast<uint8_t>(worldPath.size() << 1u);
        std::memcpy(bytes + 1, worldPath.data(), worldPath.size());
        bytes[1u + worldPath.size()] = '\0';
    } else {
        // Read-only long-mode libc++ string view: addWorldPackSource copies the path.
        ownedPath.assign(worldPath);
        rawPath.words[0] = static_cast<uint64_t>((ownedPath.size() + 1u) | 1ULL);
        rawPath.words[1] = static_cast<uint64_t>(ownedPath.size());
        rawPath.words[2] = reinterpret_cast<uint64_t>(ownedPath.c_str());
    }
    reinterpret_cast<RprPathFn>(fn)(rpr, &rawPath);
    return getResourcePackRepositoryOnGameThread() == rpr && viewMcLibcxxString(currentPath) == worldPath;
}

bool AndroidGameRuntime::addWorldPackSourceOnGameThread(std::string_view worldPath) const noexcept {
    return applyWorldResourcePacksOnGameThread(worldPath, false);
}

bool AndroidGameRuntime::addWorldResourcePacksOnGameThread(std::string_view worldPath) const noexcept {
    return applyWorldResourcePacksOnGameThread(worldPath, true);
}

bool AndroidGameRuntime::removePacksLoadedFromWorldOnGameThread(std::string_view worldPath) const noexcept {
    void* const rpr = getResourcePackRepositoryOnGameThread();
    if (!isSanePtr(rpr)) {
        return false;
    }
    AndroidGameAnchors const& a = mDetourAnchors;
    uintptr_t const           fn =
        resolveRprVtableFn(rpr, a.rprRemovePacksLoadedFromWorldSlot, a.rprRemovePacksLoadedFromWorldVa, a);
    if (fn == 0 || a.rprCurrentWorldPathOff < 0) {
        return false;
    }
    // The native call returns void. Only remove our source and confirm that the same repository dropped it.
    auto const* currentPath = static_cast<char const*>(rpr) + a.rprCurrentWorldPathOff;
    auto const  current     = viewMcLibcxxString(currentPath);
    if (!current.empty() && current != worldPath) return false;
    // An earlier remove may have cleared the native path before verification became available.
    if (current.empty()) {
        if (!mPackOwnership) return false;
        if (repositoryMatchesReplayPacks(rpr, a, mPackOwnership->identities, false)) return true;
    }
    reinterpret_cast<RprVoidFn>(fn)(rpr);
    return getResourcePackRepositoryOnGameThread() == rpr && viewMcLibcxxString(currentPath).empty()
        && (!mPackOwnership || repositoryMatchesReplayPacks(rpr, a, mPackOwnership->identities, false));
}

bool AndroidGameRuntime::mountReplayResourcePacks(std::filesystem::path const& replayFile) {
    if (!areResourcePacksReady()) {
        return false;
    }
    auto const root = game::modDirectory();
    if (root.empty()) return false;
    auto const dataDir = root / "data";
    if (dataDir.empty()) {
        return false;
    }
    // WorldSync owns already-materialized cache directories and releases them after unmount.
    bool const staged = replayFile.parent_path() == dataDir / "cache/replay_packs";
    std::filesystem::path const sharedTempDir = staged ? std::filesystem::path{} : dataDir / "temp";

    // Serialize the entire replacement, but never block the game thread behind a pending game task.
    std::unique_lock lock(mResourcePackMutex, std::try_to_lock);
    if (!lock || !areResourcePacksReady() || !unmountReplayResourcePacksLocked()) return false;

    std::optional<core::io::packs::PreparedPackMount> mounted;
    auto                                              ownership = std::make_unique<PackOwnership>();
    auto&                                             expected  = ownership->identities;
    try {
        if (staged) {
            if (replayFile.filename() == ".." || replayFile.filename() == "." || std::filesystem::is_symlink(replayFile)) return false;
            auto& mount = mounted.emplace();
            mount.mountDir = replayFile;
            mount.embeddedDir = replayFile / "embedded";
            if (std::filesystem::is_symlink(mount.embeddedDir)) return false;
            for (auto const& folder : std::filesystem::directory_iterator(mount.embeddedDir)) {
                if (folder.is_symlink() || !folder.is_directory()) return false;
                auto key = core::io::packs::manifestKey(folder.path());
                if (!key || !mount.index.keys.insert(*key).second) return false;
                mount.index.folders.insert(folder.path().filename().string());
            }
            mount.mountedFolders = mount.index.folders.size();
        } else mounted = core::io::packs::prepareReplayPackMount(replayFile, sharedTempDir);
        if (mounted && !collectReplayPackIdentities(*mounted, expected)) {
            throw std::runtime_error("embedded pack identities do not match the staged manifests");
        }
    } catch (std::exception const& ex) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: failed to prepare replay resource packs: {}",
            ex.what()
        );
        if (mounted && !staged) {
            std::error_code ec;
            std::filesystem::remove_all(mounted->mountDir, ec);
        }
        return false;
    }
    if (!mounted) {
        return false;
    }

    if (!prepareWorldPackDir(mounted->mountDir, mounted->embeddedDir)) {
        playback::log::warn(game::activeContext(), "AndroidGameRuntime: failed to map replay resource_packs directory");
        if (!staged) core::io::packs::releaseReplayPackMount(mounted->mountDir, sharedTempDir);
        return false;
    }

    std::string const worldPath   = core::util::pathToUtf8(mounted->mountDir);
    bool              sourceAdded = false;
    bool const        added       = runOnGameThreadSync([this, &sourceAdded, &expected, worldPath]() {
        sourceAdded = addWorldResourcePacksOnGameThread(worldPath); // Includes the native refresh.
        return sourceAdded
            && repositoryMatchesReplayPacks(getResourcePackRepositoryOnGameThread(), mDetourAnchors, expected, true);
    });

    if (!sourceAdded) {
        restoreWorldPackDir(mounted->mountDir);
        if (!staged) core::io::packs::releaseReplayPackMount(mounted->mountDir, sharedTempDir);
        return false;
    }

    mPackOwnership           = std::move(ownership);
    mActivePackMountDir      = mounted->mountDir;
    mActivePackSharedTempDir = sharedTempDir;
    if (!added) {
        playback::log::warn(
            game::activeContext(),
            "AndroidGameRuntime: repository did not accept all embedded replay resource packs"
        );
        if (!unmountReplayResourcePacksLocked()) {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: pack rollback unconfirmed; retaining mount for retry"
            );
        }
        return false;
    }
    playback::log::info(
        game::activeContext(),
        "AndroidGameRuntime: mounted {} replay resource packs ({} files{})",
        mounted->mountedFolders,
        mounted->files,
        mounted->fromCache ? ", cached" : ""
    );
    return true;
}

bool AndroidGameRuntime::unmountReplayResourcePacks() {
    std::unique_lock lock(mResourcePackMutex, std::try_to_lock);
    return lock && unmountReplayResourcePacksLocked();
}

bool AndroidGameRuntime::unmountReplayResourcePacksLocked() {
    if (mActivePackMountDir.empty() && !mPackOwnership) return true;

    auto const worldPath = core::util::pathToUtf8(mActivePackMountDir);
    if (!runOnGameThreadSync([this, worldPath]() { return removePacksLoadedFromWorldOnGameThread(worldPath); })) {
        return false;
    }

    mPackOwnership.reset();
    auto mountDir      = std::move(mActivePackMountDir);
    auto sharedTempDir = std::move(mActivePackSharedTempDir);
    mActivePackMountDir.clear();
    mActivePackSharedTempDir.clear();
    if (mountDir.empty()) return true;
    restoreWorldPackDir(mountDir);
    if (!sharedTempDir.empty()) {
        try {
            core::io::packs::releaseReplayPackMount(mountDir, sharedTempDir);
        } catch (std::exception const& ex) {
            playback::log::warn(
                game::activeContext(),
                "AndroidGameRuntime: failed to release replay resource packs: {}",
                ex.what()
            );
        }
    }
    return true;
}

} // namespace playback::platform::android
