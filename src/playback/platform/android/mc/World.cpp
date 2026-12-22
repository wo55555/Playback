#include "playback/platform/android/mc/RuntimeInternal.h"

#include "playback/io/ReplayPackArchive.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/game/System.h"
#include "playback/utils/PathUtf8.h"
#include "playback/platform/android/mc/ActorCapture.h"
#include "playback/platform/android/mc/AddressNorm.h"
#include "playback/platform/android/mc/AndroidCapabilityProbe.h"
#include "playback/platform/android/mc/Context.h"
#include "playback/platform/android/runtime/EntityComponentProbe.h"
#include "playback/platform/android/runtime/AndroidNativePacketCodec.h"
#include "playback/utils/Log.h"
#include <cmath>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace playback::platform::android::detail {

void clearCachedReplaySkins() noexcept;
std::optional<game::UuidBytes> playerUuid(void const* player, AndroidGameAnchors const& a) noexcept;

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

[[nodiscard]] bool isAnyServerActive(void* mg, AndroidGameAnchors const& a) noexcept {
    if (!isSanePtr(mg)) return false;
    if (hasLocalServerInstance(mg, a) || reportsInServer(mg, a)) return true;
    // Launch and deletion must also wait for integrated server startup/teardown.
    if (a.mgGameServerStartupOff < 0 || !isCodePtrInImage(a.igssCanStartLocalServerVa, a)) return false;
    void* igss = reinterpret_cast<uint8_t*>(mg) + a.mgGameServerStartupOff;
    return !reinterpret_cast<MgBoolFn>(mc::stripTag(a.igssCanStartLocalServerVa))(igss);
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

// World paths, settings and lifecycle

bool AndroidGameRuntime::canLaunchReplayWorld() const noexcept {
    return !mStopping.load(std::memory_order_acquire) && mUpdateHooked.load(std::memory_order_acquire)
        && mHasWorldLaunchHooks.load(std::memory_order_acquire)
        && isSanePtr(mClientInstance.load(std::memory_order_acquire))
        && isSanePtr(mScreenModel.load(std::memory_order_acquire));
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
        || !put(p.levelSettingsForceGameTypeOff, uint8_t{1})
        || !put(p.levelSettingsGeneratorOff, int32_t{spec.useVoidGenerator ? 5 : 2}) // Void or Flat
        || !put(p.levelSettingsDayCycleStopTimeOff, static_cast<int32_t>(spec.timeOfDay))
        || !put(p.levelSettingsImmutableWorldOff, uint8_t{1}) || !put(p.levelSettingsMultiplayerIntentOff, uint8_t{0})
        || !put(p.levelSettingsLanBroadcastIntentOff, uint8_t{0})
        || !put(p.levelSettingsDaylightCycleOff, uint8_t{2}) // LockTime
        || !put(p.levelSettingsDisablePlayerInteractionsOff, uint8_t{1})
        || !put(p.levelSettingsDefaultSpawnOff, spawn)) {
        return false;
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
            inServerNow = isAnyServerActive(mg, a);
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

        std::string sanitizedName;
        sanitizedName.reserve(22);
        for (unsigned char ch : spec.levelName) {
            if (ch >= 0x20u && ch <= 0x7Eu) {
                sanitizedName.push_back(static_cast<char>(ch));
                if (sanitizedName.size() >= 22u) {
                    break;
                }
            }
        }
        while (!sanitizedName.empty() && sanitizedName.back() == ' ') {
            sanitizedName.pop_back();
        }
        if (sanitizedName.empty()) {
            sanitizedName = "Playback Replay";
        }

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
    auto removeDirSafe          = [](std::string const& id, std::filesystem::path const& root) -> bool {
        if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos
            || id.find('\\') != std::string::npos || root.empty()) {
            return false;
        }
        std::error_code ec;
        std::filesystem::remove_all(root / core::util::utf8ToPath(id), ec);
        return !ec;
    };

    enqueueGameTask([this,
                     levelId    = std::move(levelId),
                     worldsRoot = std::move(worldsRoot),
                     completion = std::move(completion),
                     removeDirSafe](void* ci) {
        AndroidGameAnchors const& a                  = mDetourAnchors;
        bool                      nativeDeleteCalled = false;
        if (!isSanePtr(ci)) return;
        {
            void* mg = getMinecraftGamePtr(ci, a);
            if (isSanePtr(mg) && isAnyServerActive(mg, a)) {
                {
                    game::system::log(
                        game::activeContext(),
                        game::LogLevel::Warn,
                        "AndroidGameRuntime: skipped deleting replay world while server active id=" + levelId
                    );
                }
                completion->settle(false);
                return;
            }
            void* llc = getLevelListCachePtr(mg, a);
            if (isSanePtr(llc) && a.llcDeleteLevelSlot >= 0) {
                uintptr_t const llcVt = readField<uintptr_t>(llc, 0);
                if (isSaneAddr(llcVt)) {
                    uintptr_t const delFn = readField<uintptr_t>(
                        reinterpret_cast<void const*>(mc::stripTag(llcVt)),
                        a.llcDeleteLevelSlot * 8
                    );
                    if (isCodePtrInImage(delFn, a)) {
                        using LlcDeleteFn = void (*)(void*, std::string const*);
                        reinterpret_cast<LlcDeleteFn>(mc::stripTag(delFn))(llc, &levelId);
                        nativeDeleteCalled = true;
                    }
                }
            }
        }
        bool ok = false;
        if (nativeDeleteCalled) {
            std::error_code ec;
            bool const      stillExists = std::filesystem::exists(worldsRoot / core::util::utf8ToPath(levelId), ec);
            ok                          = !ec && (!stillExists || removeDirSafe(levelId, worldsRoot));
        } else {
            ok = removeDirSafe(levelId, worldsRoot);
        }
        {
            game::system::log(
                game::activeContext(),
                game::LogLevel::Info,
                "AndroidGameRuntime: deleted replay world id=" + levelId + (ok ? " ok=true" : " ok=false")
            );
        }
        completion->settle(ok);
    });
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
        constexpr std::string_view emptyCompound{"\x0a\x00\x00\x00", 4};
        auto const tag = readPersistentTag(a, entry.wasNonEmpty ? std::string_view{entry.itemNbt} : emptyCompound);
        if (!tag) return false;

        using FromTag = McItemStackSret (*)(void const*);
        auto item     = reinterpret_cast<FromTag>(mc::stripTag(a.itemStackFromTagVa))(tag.get());
        // D1 destroys the game object but leaves the caller-owned sret storage in place.
        std::unique_ptr<void, McDestructor> const destroyItem{
            item.bytes,
            reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa))
        };
        if (entry.wasNonEmpty) {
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

auto AndroidGameRuntime::readDimensionTransitionSnapshot() const noexcept
    -> decltype(std::declval<AndroidGameRuntime const&>().readDimensionTransitionSnapshot()) {
    std::lock_guard                             lock(mDimensionMutex);
    decltype(readDimensionTransitionSnapshot()) snapshot;
    snapshot.localDimensionId     = readLocalDimensionId();
    snapshot.playerAvailable      = mLocalPlayerAvailable;
    snapshot.clientAvailable      = mClientAvailable;
    snapshot.waitingForAck        = mLocalDimensionWaitingForAck;
    snapshot.loadingScreenVisible = isDimensionTransitionScreenVisible();
    snapshot.readyToRender        = isInWorld() && snapshot.clientAvailable && !snapshot.loadingScreenVisible;
    return snapshot;
}

void AndroidGameRuntime::clearDimensionRuntime(bool endSession) {
    if (endSession) clearCachedReplaySkins();
    std::optional<PendingDimensionTeleport> pending;
    {
        std::scoped_lock lock(mDimensionMutex, mTickDedupMutex);
        if (endSession) {
            mWorldSessionId.store(0, std::memory_order_release);
            mObservedLevelId.clear();
            mObservedWorldName.clear();
        }
        mClientLevel.store(nullptr, std::memory_order_release);
        game::publishLevel(mClientLevel.load(), mClientNetworkHandler.load(), worldSessionId());
        mServerLevelAtomic.store(nullptr, std::memory_order_release);
        mClientTickDeduplicator.reset();
        mLocalDimensionId.store(-1, std::memory_order_release);
        mDimensionTransitionScreen.store(false, std::memory_order_release);
        mClientAvailable             = false;
        mLocalPlayerAvailable        = false;
        mLocalDimensionWaitingForAck = false;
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
    lock.unlock();
    if (changing) mc::dispatchDimensionTransitionPending(game::activeContext(), target);
}

void AndroidGameRuntime::cancelObserverServerTeleport(std::shared_ptr<std::atomic_bool> const& cancel) noexcept {
    if (!cancel) return;
    // Wait for any committed move without holding the context or dimension lock.
    std::lock_guard execLock(mObserverTeleportExecMutex);
    cancel->store(true, std::memory_order_release);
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
    mLocalDimensionWaitingForAck = waiting != 0;
    mLocalIdentityWorldSessionId = mWorldSessionId.load(std::memory_order_acquire);
    mLocalPlayerUniqueId         = uniqueId;
    mLocalPlayerRuntimeId        = runtimeId;
    mLocalPlayerUuid             = uuid;
    mDimensionTransitionScreen.store(transition, std::memory_order_release);
    // A later frame that cannot read again keeps the latch: one successful id makes reads supported.
    mLocalDimensionReadLatch.observe(id);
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

namespace playback::platform::android::mc {
bool persistentChunkCodecReady(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return rt.isPacketCodecReady() && rt.mcDeleteFn() && detail::isValidVtable(a.vtableBinaryStream, a)
        && detail::isValidVtable(a.vtableVarIntDataOutput, a);
}
bool persistentChunksBound(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return a.hasChunkSerializationAnchors() && detail::subChunkSerializationReady(a)
        && game::columnStateReady(rt) && rt.hasWorldSnapshotBinding() && persistentChunkCodecReady(rt);
}
bool persistentBlockExtractionReady(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return a.hasPersistentNbtExtractAnchors() && detail::isCodePtrInImage(a.blockPaletteGetBlockVa, a)
        && detail::isValidVtable(a.vtableCompoundTag, a)
        && (detail::isCodePtrInImage(a.compoundTagWriteVa, a) || detail::isCodePtrInImage(a.nbtIoWriteVa, a))
        && persistentChunkCodecReady(rt);
}
bool persistentItemExtractionReady(AndroidGameRuntime const& rt) {
    auto const& a = rt.anchors();
    return persistentBlockExtractionReady(rt) && game::itemRegistryReady(rt) && detail::hasPersistentNbtHooks(a)
        && detail::isCodePtrInImage(a.itemStackBaseSaveVa, a) && detail::isCodePtrInImage(a.itemStackFromTagVa, a)
        && detail::isCodePtrInImage(a.itemStackDtorVa, a);
}
} // namespace playback::platform::android::mc

namespace playback::game {
bool columnStateReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return a.levelChunkLoadStateOff > 0 && (a.levelChunkStateLoadedVal == 11 || a.levelChunkStateLoadedVal == 13)
        && rt.hasChunkSourceBinding() && rt.hasDimensionProfileBinding()
        && subChunkAccessReady(a);
}
bool itemRegistryReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return rt.isPacketCodecReady() && rt.mcDeleteFn() && rt.mcNewFn() && a.vtableBinaryStream
        && a.levelGetItemRegistrySlot >= 0 && a.itemRegistryPacketItemsOff > 0 && a.packetWriteWithModeSlot >= 0
        && isCodePtrInImage(a.weakPtrReleaseWeakVa, a) && isCodePtrInImage(a.itemRegistryPacketBuildVa, a)
        && isCodePtrInImage(a.itemDataFromRegistryVa, a) && isCodePtrInImage(a.itemRegistryPacketWriteVa, a);
}
bool definitionInsertReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return a.cnhDimensionDefGroupOff >= 0 && isCodePtrInImage(a.dimensionDefGroupInsertVa, a)
        && isCodePtrInImage(a.dimensionDefGroupLookupVa, a) && isCodePtrInImage(a.cnhHandleDimensionDataPacketVa, a);
}
bool registrationAnchorsReady(Runtime const& rt) {
    using namespace platform::android::detail;
    auto const& a = rt.anchors();
    return a.hasDimensionManagerAnchors() && a.dimensionManagerFactoryOff >= 0 && definitionInsertReady(rt)
        && a.dimensionManagerDefGroupOff > 0 && a.clientLevelGetDimensionSlot >= 0 && a.dimensionHeightRangeOff >= 0
        && isCodePtrInImage(a.clientLevelGetDimensionVa, a)
        && isCodePtrInImage(a.dimensionManagerRegisterVa, a) && isCodePtrInImage(a.dimensionManagerRegisterFactoryVa, a);
}
void publishLevel(void* level, void* handler, uint64_t session) {
    auto& c = activeContext();
    {
        std::lock_guard lock(c.mutex);
        if (!c.observed.session && session) {
            // Login packets may precede the first active ClientLevel by one update.
            c.observed.session = session;
        } else if (c.observed.session != session) {
            c.observed = {};
            c.observed.session = session;
        }
    }
    c.level.store(level);
    c.networkHandler.store(level ? handler : nullptr);
    c.levelSession.store(level ? session : 0);
}
namespace world {
void setReplayDefaultGameType(Context&, int32_t gameType) noexcept {
    platform::android::detail::setReplayDefaultGameType(core::protocol::resolvePlayerGameType(gameType, 0));
}

namespace {
using namespace platform::android::detail;
namespace ids = core::protocol::PacketIds;
void* liveLevel(WorldGuard guard) {
    auto& ctx = activeContext();
    return ctx.levelSession.load() == guard.sessionId ? ctx.level.load() : nullptr;
}
Error  invalid(char const* name) { return failure(ErrorCode::InvalidArgument, name, "Invalid native request"); }
Error  failed(char const* name) { return failure(ErrorCode::Failed, name, "Native operation failed"); }
Status applied(bool result, char const* name) {
    if (!result) return failed(name);
    return okStatus();
}
using Pin = std::shared_ptr<ScopedMcSharedPtr>;
Result<Pin> fetch(WorldGuard g, ColumnKey key) {
    auto const& a     = runtime().anchors();
    auto        level = liveLevel(g);
    if (!isSanePtr(level) || !runtime().hasChunkSourceBinding() || a.dimensionChunkSourceOff < 0)
        return unavailable("retainColumn", "Level or chunk source unavailable");
    auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
        resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
    );
    if (!lookup) return unavailable("getDimension");
    auto dimension = lookup(level, g.dimensionId);
    if (!isSanePtr(dimension.ptr)) return unavailable("getDimension");
    auto source = readField<void*>(dimension.ptr, a.dimensionChunkSourceOff);
    if (!isSanePtr(source)) return unavailable("chunkSource");
    auto get = reinterpret_cast<GetExistingChunkFn>(resolveInstanceVtableFn(
        source,
        a.networkChunkSourceGetExistingChunkSlot,
        a.networkChunkSourceGetExistingChunkVa,
        a
    ));
    if (!get) return unavailable("getExistingChunk");
    ChunkPosData pos{key.first, key.second};
    return std::make_shared<ScopedMcSharedPtr>(get(source, &pos));
}
Result<ColumnState> inspect(WorldGuard g, Pin const& pin) {
    auto const& a = runtime().anchors();
    if (!columnStateReady(runtime()))
        return unavailable("readColumnState", "Unverified chunk load state");
    auto ptr = static_cast<uint8_t*>(pin->sp.ptr);
    if (!ptr) return ColumnState{false, true, {}};
    if (!isSanePtr(ptr)) return failed("readColumnState");
    auto state = __atomic_load_n(ptr + a.levelChunkLoadStateOff, __ATOMIC_ACQUIRE);
    if (state != a.levelChunkStateLoadedVal) return ColumnState{false, true, {}};
    // Replay worlds inject request-mode FullChunkData (-2) whose subchunks stay placeholders
    // until ChunkInjectionQueue applies SubChunkPacket (174) after isColumnReady() succeeds.
    if (runtime().isReplayIsolationActive()) return ColumnState{true, false, {}};
    bool degraded{};
    auto [low, high] = runtime().readDimensionHeightRange(g.dimensionId, &degraded);
    if (degraded || low % 16 || high % 16 || high - low > 2048) return failed("readColumnState");
    for (int y = low / 16; y < high / 16; ++y) {
        auto sub = runtime().getLevelChunkSubChunk(ptr, static_cast<int16_t>(y));
        if (sub && !runtime().isSubChunkPlaceHolder(sub)) return ColumnState{true, false, {}};
    }
    return ColumnState{true, true, {}};
}
Result<Pin> ready(Context&, WorldGuard g, ColumnKey key) {
    auto pin = fetch(g, key);
    if (auto e = errorOf(pin)) return *e;
    auto state = inspect(g, std::get<Pin>(pin));
    if (auto e = errorOf(state)) return *e;
    if (!std::get<ColumnState>(state).ready())
        return failure(ErrorCode::Busy, "readColumnState", "Column unloading or not ready");
    return pin;
}
bool validProfile(DimensionProfile const& p) {
    return p.dimensionId >= core::protocol::kFirstCustomDimensionId && !p.name.empty()
        && p.name.find('\0') == std::string::npos
        && core::protocol::DimensionHeightBounds::validRange(p.bounds.minY, p.bounds.maxY);
}
} // namespace
Result<bool> isWorldReady(Context& c, WorldGuard g) {
    return onGameThread<bool>(c, "isWorldReady", g, [&](Runtime&) { return client::sessionState(c).worldReady; });
}
Result<std::optional<std::string>> readDimensionDefinitions(Context& c, WorldGuard g) {
    return onGameThread<std::optional<std::string>>(
        c,
        "readDimensionDefinitions",
        g,
        [&](Runtime&) -> Result<std::optional<std::string>> {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId) return failed("readDimensionDefinitions");
            auto const& data = c.observed.definitions;
            if (!data && g.dimensionId >= core::protocol::kFirstCustomDimensionId)
                return unavailable("readDimensionDefinitions", "No DimensionData for this session");
            std::vector<DimensionProfile> profiles;
            if (data && !core::protocol::parseDimensionDataPacket(*data, profiles))
                return failed("readDimensionDefinitions");
            return data;
        }
    );
}
Result<DimensionProfile> readDimensionProfile(Context& c, WorldGuard g) {
    return onGameThread<DimensionProfile>(c, "readDimensionProfile", g, [&](Runtime& rt) -> Result<DimensionProfile> {
        bool degraded    = true;
        auto [low, high] = rt.readDimensionHeightRange(g.dimensionId, &degraded);
        if (degraded) return unavailable("readDimensionProfile", "Native height range unavailable");
        if (g.dimensionId >= 0 && g.dimensionId <= 2) {
            constexpr char const* names[]{"minecraft:overworld", "minecraft:nether", "minecraft:the_end"};
            return DimensionProfile{
                g.dimensionId,
                names[g.dimensionId],
                {low, high, false, false},
                1
            };
        }
        auto data = readDimensionDefinitions(c, g);
        if (auto e = errorOf(data)) return *e;
        auto&                         bytes = std::get<0>(data);
        std::vector<DimensionProfile> profiles;
        if (bytes && core::protocol::parseDimensionDataPacket(*bytes, profiles))
            for (auto& p : profiles)
                if (p.dimensionId == g.dimensionId && p.bounds.minY == low && p.bounds.maxY == high) return p;
        return unavailable("readDimensionProfile", "No matching live definition");
    });
}
Status installDimensionDefinition(Context& c, WorldGuard g, DimensionProfile const& p) {
    return onGameThread(c, "installDimensionDefinition", g, [&](Runtime& rt) -> Status {
        if (!validProfile(p)) return invalid("installDimensionDefinition");
        if (!definitionInsertReady(rt)) return unavailable("installDimensionDefinition", "Definition anchors unresolved");
        if (!isSanePtr(liveLevel(g)) || !isSanePtr(activeContext().networkHandler.load()) || !rt.isPacketReplayReady())
            return failed("installDimensionDefinition");
        // Let the native DimensionData handler construct and insert the game's own definitions.
        std::vector<DimensionProfile> profiles;
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId) return failed("installDimensionDefinition");
            if (c.observed.definitions && !core::protocol::parseDimensionDataPacket(*c.observed.definitions, profiles))
                return failed("installDimensionDefinition");
        }
        for (auto const& old : profiles) {
            if (old.name != p.name && old.dimensionId != p.dimensionId) continue;
            if (old.name == p.name && old.dimensionId == p.dimensionId && old.bounds.minY == p.bounds.minY
                && old.bounds.maxY == p.bounds.maxY && old.generatorType == p.generatorType) return okStatus();
            return failure(ErrorCode::Rejected, "installDimensionDefinition", "Conflicting dimension definition");
        }
        profiles.push_back(p);
        core::format::ByteBuffer wire;
        wire.writeUnsignedVarInt(static_cast<uint32_t>(profiles.size()));
        for (auto const& entry : profiles) {
            wire.writeString(entry.name);
            wire.writeVarInt(entry.bounds.maxY);
            wire.writeVarInt(entry.bounds.minY);
            wire.writeVarInt(entry.generatorType);
        }
        std::vector<DimensionProfile> decoded;
        if (!core::protocol::parseDimensionDataPacket(wire.mBuffer, decoded)) return invalid("installDimensionDefinition");
        for (size_t i = 0; i < decoded.size(); ++i)
            if (decoded[i].dimensionId != profiles[i].dimensionId) return invalid("installDimensionDefinition");
        if (!rt.injectPacketOnGameThread(ids::DimensionDataPacket, wire.mBuffer)) return failed("installDimensionDefinition");
        std::lock_guard lock(c.mutex);
        if (c.observed.session != g.sessionId) return failed("installDimensionDefinition");
        c.observed.definitions = std::move(wire.mBuffer);
        return okStatus();
    });
}
Status registerDimension(Context& c, WorldGuard g, DimensionProfile const& p) {
    return onGameThread(c, "registerDimension", g, [&](Runtime& rt) -> Status {
        bool const vanilla = p.dimensionId >= 0 && p.dimensionId <= 2;
        if ((!vanilla && !validProfile(p)) || p.dimensionId >= UINT16_MAX) return invalid("registerDimension");
        auto const& a = rt.anchors();
        auto level = liveLevel(g);
        if (&c != &activeContext() || !isSanePtr(level) || a.dimensionHeightRangeOff < 0 || a.clientLevelGetDimensionSlot < 0
            || !isCodePtrInImage(a.clientLevelGetDimensionVa, a))
            return unavailable("registerDimension", "Dimension lookup unavailable");
        auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
            resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a)
        );
        if (!lookup) return unavailable("registerDimension", "Dimension lookup unavailable");
        auto verifyLive = [&](void* dimension) -> Status {
            int16_t range[2]{};
            if (!isSanePtr(dimension)
                || !readProcessMemory(mc::stripTag(reinterpret_cast<uintptr_t>(dimension)) + a.dimensionHeightRangeOff,
                                      sizeof(range), range))
                return unavailable("registerDimension", "Live dimension unconfirmed");
            if (range[0] != p.bounds.minY || range[1] != p.bounds.maxY)
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting live dimension bounds");
            return okStatus();
        };
        if (vanilla) {
            constexpr char const* names[]{"minecraft:overworld", "minecraft:nether", "minecraft:the_end"};
            if (p.name != names[p.dimensionId] || p.generatorType != 1)
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting vanilla dimension");
            return verifyLive(lookup(level, p.dimensionId).ptr);
        }
        std::vector<DimensionProfile> definitions;
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId || !c.observed.definitions
                || !core::protocol::parseDimensionDataPacket(*c.observed.definitions, definitions))
                return unavailable("registerDimension", "Missing installed definitions");
        }
        bool found = false;
        for (auto const& def : definitions) {
            if (def.name != p.name && def.dimensionId != p.dimensionId) continue;
            if (found || def.name != p.name || def.dimensionId != p.dimensionId || def.bounds.minY != p.bounds.minY
                || def.bounds.maxY != p.bounds.maxY || def.generatorType != p.generatorType)
                return failure(ErrorCode::Rejected, "registerDimension", "Conflicting dimension definition");
            found = true;
        }
        if (!found) return failure(ErrorCode::Rejected, "registerDimension", "Definition not installed");
        if (auto dimension = lookup(level, p.dimensionId); dimension.ptr) return verifyLive(dimension.ptr);
        if (!registrationAnchorsReady(rt)) return unavailable("registerDimension", "Registration anchors unresolved");
        auto pointerAt = [](void* base, int32_t offset) -> void* {
            if (!isSanePtr(base) || offset < 0 || offset % alignof(void*)) return nullptr;
            auto address = mc::stripTag(reinterpret_cast<uintptr_t>(base)) + static_cast<uintptr_t>(offset);
            void* value{};
            return readProcessMemory(address, sizeof(value), &value) && isSanePtr(value) ? value : nullptr;
        };
        auto owner   = pointerAt(level, a.levelDimensionMgrPtrOff);
        auto manager = pointerAt(owner, a.levelDimensionMgrSubOff);
        auto factory = pointerAt(manager, a.dimensionManagerFactoryOff);
        auto table   = pointerAt(factory, 0);
        if (!isValidVtable(reinterpret_cast<uintptr_t>(pointerAt(manager, 0)), a)
            || !isValidVtable(reinterpret_cast<uintptr_t>(table), a)
            || !isCodePtrInImage(reinterpret_cast<uintptr_t>(pointerAt(table, 0x20)), a))
            return unavailable("registerDimension", "Dimension factory unavailable");

        // Android's DimensionDataPacket handler populates the client definition group. Unlike Windows we have
        // no direct name/ID store binding. Check the manager's embedded libc++ hash table separately.
        struct GroupHeader {
            void*  buckets;
            size_t bucketCount;
            void*  firstNode;
            size_t size;
        } header{};
        auto group = mc::stripTag(reinterpret_cast<uintptr_t>(manager)) + a.dimensionManagerDefGroupOff;
        if (group % alignof(GroupHeader) || !readProcessMemory(group, sizeof(header), &header)
            || !isSanePtr(header.buckets) || !header.bucketCount || !isSanePtr(header.firstNode) || !header.size)
            return unavailable("registerDimension", "Missing native dimension definitions");

        // Custom dimensions may stay lazy until first entry. Cache only successful factory calls.
        struct FactoryRegistrations {
            uint64_t generation{}, session{};
            void* manager{};
            std::unordered_map<int32_t, std::string> names;
        };
        static FactoryRegistrations registered;
        auto sameScope = [&] {
            return registered.generation == g.generation && registered.session == g.sessionId && registered.manager == manager;
        };
        {
            std::lock_guard lock(c.mutex);
            if (c.observed.session != g.sessionId || liveLevel(g) != level) return failed("registerDimension");
            if (!sameScope()) registered = {g.generation, g.sessionId, manager, {}};
            for (auto const& [id, name] : registered.names) {
                if (id == p.dimensionId && name == p.name) return okStatus();
                if (id == p.dimensionId || name == p.name)
                    return failure(ErrorCode::Rejected, "registerDimension", "Conflicting factory registration");
            }
        }
        try {
            using RegisterFactory = void (*)(void*, std::string const*, int32_t);
            reinterpret_cast<RegisterFactory>(mc::stripTag(a.dimensionManagerRegisterFactoryVa))(
                manager, &p.name, p.dimensionId
            );
        } catch (...) {
            return failure(ErrorCode::Rejected, "registerDimension", "Factory registration failed");
        }
        if (currentGuard(c) != g || liveLevel(g) != level) return failed("registerDimension");
        if (auto dimension = lookup(level, p.dimensionId); dimension.ptr) {
            if (auto status = verifyLive(dimension.ptr); !isOk(status)) return status;
        }
        {
            std::lock_guard lock(c.mutex);
            if (!sameScope() || c.observed.session != g.sessionId || liveLevel(g) != level) return failed("registerDimension");
            registered.names.emplace(p.dimensionId, p.name);
        }
        return okStatus();
    });
}
Result<std::string> serializeItemRegistry(Context& c, WorldGuard g) {
    return onGameThread<std::string>(c, "serializeItemRegistry", g, [&](Runtime& rt) -> Result<std::string> {
        auto const& a     = rt.anchors();
        auto        level = liveLevel(g);
        if (!isSanePtr(level) || !itemRegistryReady(rt))
            return unavailable("serializeItemRegistry", "Live registry construction unavailable");
        // ItemRegistryRef owns a weak reference, not a shared owner. Non-trivial return selects x8.
        struct ItemRegistryRef {
            void* ptr;
            void* control;
            ~ItemRegistryRef() noexcept {}
        };
        static_assert(sizeof(ItemRegistryRef) == 16 && !std::is_trivially_destructible_v<ItemRegistryRef>);
        using GetRegistry = ItemRegistryRef (*)(void*);
        auto getter = reinterpret_cast<GetRegistry>(resolveInstanceVtableFn(level, a.levelGetItemRegistrySlot, 0, a));
        if (!getter) return unavailable("Level::getItemRegistry");
        auto registry = getter(level);
        if (!isSanePtr(registry.control)) return unavailable("Level::getItemRegistry");
        std::unique_ptr<void, DeleteVoidFn> weak(
            registry.control,
            reinterpret_cast<DeleteVoidFn>(mc::stripTag(a.weakPtrReleaseWeakVa))
        );
        auto owners = reinterpret_cast<int64_t const*>(static_cast<uint8_t*>(registry.control) + sizeof(void*));
        if (!isSanePtr(registry.ptr) || __atomic_load_n(owners, __ATOMIC_ACQUIRE) < 0)
            return unavailable("Level::getItemRegistry");
        ScopedMcSharedPtr packet(rt.createNativePacket(ids::ItemRegistryPacket));
        if (!isSanePtr(packet.sp.ptr)
            || resolveInstanceVtableFn(packet.sp.ptr, a.packetWriteWithModeSlot, 0, a)
                   != mc::stripTag(a.itemRegistryPacketWriteVa))
            return unavailable("ItemRegistryPacket::write");
        // The builder calls ItemData::fromItemRegistry and constructs a complete packet. Reuse the
        // factory allocation only after destroying its empty object with the non-deleting destructor.
        auto destroy = reinterpret_cast<DeleteVoidFn>(resolveInstanceVtableFn(packet.sp.ptr, 0, 0, a));
        if (!destroy) return unavailable("ItemRegistryPacket::~ItemRegistryPacket");
        destroy(packet.sp.ptr);
        using Build = void (*)(void*, void*, void*);
        reinterpret_cast<Build>(mc::stripTag(a.itemRegistryPacketBuildVa))(
            packet.sp.ptr,
            registry.ptr,
            registry.control
        );
        auto items = readField<uintptr_t>(packet.sp.ptr, a.itemRegistryPacketItemsOff);
        auto end   = readField<uintptr_t>(packet.sp.ptr, a.itemRegistryPacketItemsOff + sizeof(void*));
        if (!isSaneAddr(items) || end <= items) return failed("ItemData::fromItemRegistry");
        // The normal Packet::write entry supplies the mode to the verified writeWithMode slot.
        auto body = rt.writeNativePacket(packet.sp.ptr);
        if (!core::protocol::validateItemRegistryPacket(body)) return failed("ItemRegistryPacket::write");
        return body;
    });
}
Result<std::vector<ColumnKey>> enumerateLoadedColumns(Context& c, WorldGuard g, ColumnKey center, int32_t radius) {
    return onGameThread<std::vector<ColumnKey>>(
        c,
        "enumerateLoadedColumns",
        g,
        [&](Runtime& rt) -> Result<std::vector<ColumnKey>> {
            if (radius < 0) return invalid("enumerateLoadedColumns");
            if (!rt.hasChunkSourceBinding()) return unavailable("enumerateLoadedColumns");
            std::vector<ColumnKey> out;
            for (int64_t x = int64_t(center.first) - radius; x <= int64_t(center.first) + radius; ++x)
                for (int64_t z = int64_t(center.second) - radius; z <= int64_t(center.second) + radius; ++z) {
                    if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(z)) continue;
                    if (rt.hasResidentChunk(g.dimensionId, x, z)) out.emplace_back(x, z);
                }
            return out;
        }
    );
}
Result<ColumnState> readColumnState(Context& c, WorldGuard g, ColumnKey key) {
    return onGameThread<ColumnState>(c, "readColumnState", g, [&](Runtime&) -> Result<ColumnState> {
        auto pin = fetch(g, key);
        if (auto e = errorOf(pin)) return *e;
        return inspect(g, std::get<Pin>(pin));
    });
}
Result<ColumnLease> retainColumn(Context& c, WorldGuard g, ColumnKey key) {
    return onGameThread<ColumnLease>(c, "retainColumn", g, [&](Runtime&) -> Result<ColumnLease> {
        auto pin = ready(c, g, key);
        if (auto e = errorOf(pin)) return *e;
        ColumnLease     lease{c.ticket(), g, key};
        std::lock_guard lock(c.mutex);
        c.leases.emplace(lease.id.sequence, std::make_pair(lease, std::get<Pin>(pin)));
        return lease;
    });
}
Status releaseColumn(Context& c, ColumnLease const& lease) {
    if (lease.id.generation != c.generation || !lease.id.sequence) return invalid("releaseColumn");
    std::shared_ptr<void> pin;
    std::lock_guard       lock(c.mutex);
    auto                  it = c.leases.find(lease.id.sequence);
    if (it != c.leases.end()) {
        if (it->second.first.guard != lease.guard || it->second.first.key != lease.key) return invalid("releaseColumn");
        pin = std::move(it->second.second);
        c.leases.erase(it);
    }
    return okStatus();
}
namespace {
struct PersistentOutput {
    McBinaryStream     stream{};
    McVarIntDataOutput output;
    void*              freeFn;

    explicit PersistentOutput(Runtime& rt)
    : output{reinterpret_cast<void const*>(mc::stripTag(rt.anchors().vtableVarIntDataOutput)), &stream},
      freeFn(rt.mcDeleteFn()) {
        stream.vptr    = mc::stripTag(rt.anchors().vtableBinaryStream);
        stream.mBuffer = &stream.mOwnedBuffer;
    }
    ~PersistentOutput() {
        auto const& words = stream.mOwnedBuffer.words;
        if ((words[0] & 1u) && isSaneAddr(words[2]))
            reinterpret_cast<DeleteVoidFn>(freeFn)(reinterpret_cast<void*>(words[2]));
    }
    std::string take() {
        if (stream.mHasOverflowed) return {};
        return extractAndFreeMcPacketBuffer(stream.mOwnedBuffer, freeFn);
    }
};
std::string encodePersistentColumnFromPackets(Runtime& rt, void* chunk, SerializedColumn const& packets) {
    auto const& a = rt.anchors();
    auto level = core::protocol::parseLevelChunkPacket(packets.level.payload);
    if (!level || level->cacheEnabled || level->payload.empty() || !isCodePtrInImage(a.subChunkSerializeVa, a)
        || !isValidVtable(a.vtableBinaryStream, a) || !isValidVtable(a.vtableVarIntDataOutput, a)) return {};
    bool degraded{};
    auto [low, high] = rt.readDimensionHeightRange(level->dimensionId, &degraded);
    if (degraded || low % 16 || high % 16 || low >= high) return {};
    core::format::PersistentChunkColumn column;
    column.chunkX           = level->chunkX;
    column.chunkZ           = level->chunkZ;
    column.dimensionId      = level->dimensionId;
    column.minimumSubChunkY = low / 16;
    column.biomesAndBorders = level->payload;
    auto serialize = reinterpret_cast<SubChunkSerializeFn>(mc::stripTag(a.subChunkSerializeVa));
    auto entities = isCodePtrInImage(a.levelChunkSerializeSubChunkBlockEntitiesVa, a)
        ? reinterpret_cast<LevelChunkSerializeSubChunkBlockEntitiesFn>(mc::stripTag(a.levelChunkSerializeSubChunkBlockEntitiesVa))
        : nullptr;
    // The snapshot path already checked that the block entity list is empty if this hook is absent.
    std::unordered_set<int32_t> seen;
    for (auto const& packet : packets.subs) {
        auto sub = core::protocol::parseSubChunkPacket(packet.payload);
        if (!sub || sub->cacheEnabled || sub->dimensionId != column.dimensionId) return {};
        for (auto const& entry : sub->entries) {
            int64_t const y = int64_t{sub->originY} + entry.dy;
            if (int64_t{sub->originX} + entry.dx != column.chunkX || int64_t{sub->originZ} + entry.dz != column.chunkZ
                || y < column.minimumSubChunkY || y >= high / 16 || !std::in_range<int16_t>(y)
                || !std::in_range<int8_t>(y - column.minimumSubChunkY) || !seen.insert(static_cast<int32_t>(y)).second)
                return {};
            auto& data = column.subChunks.emplace_back();
            data.offsetY = static_cast<int8_t>(y - column.minimumSubChunkY);
            data.allAir = entry.result == core::protocol::kSubChunkResultSuccessAllAir;
            if (!data.allAir && entry.result != core::protocol::kSubChunkResultSuccess) return {};
            if (entry.heightMap.type <= 3) data.heightMapType = static_cast<int8_t>(entry.heightMap.type);
            if (data.heightMapType == 1) {
                if (entry.heightMap.bytes.size() != 256) return {};
                data.heightMapBytes = entry.heightMap.bytes;
            }
            // Network palettes contain runtime IDs. Let the native persistent serializer write block NBT.
            PersistentOutput buffer(rt);
            auto& out = buffer.output;
            if (!data.allAir) {
                auto native = rt.getLevelChunkSubChunk(chunk, static_cast<int16_t>(y));
                if (!isSanePtr(native)) return {};
                serialize(native, &out, false);
            }
            if (entities) {
                BlockPosData const pos{column.chunkX, static_cast<int32_t>(y), column.chunkZ};
                uint8_t const networkSaveContext = 1;
                entities(chunk, &out, &pos, &networkSaveContext);
            }
            if (buffer.stream.mHasOverflowed) return {};
            data.serializedSubChunk = buffer.take();
            if (!data.allAir && data.serializedSubChunk.empty()) return {};
        }
    }
    if (column.subChunks.empty()) return {};
    return core::format::encodePersistentChunkColumn(column);
}
} // namespace
Result<SerializedColumn> serializeColumn(Context& c, WorldGuard g, ColumnKey key, bool persistent) {
    return onGameThread<SerializedColumn>(c, "serializeColumn", g, [&](Runtime& rt) -> Result<SerializedColumn> {
        if (persistent ? !mc::persistentChunksBound(rt) : !rt.hasWorldSnapshotBinding())
            return unavailable("serializeColumn");
        auto pin = ready(c, g, key);
        if (auto e = errorOf(pin)) return *e;
        auto level = rt.serializeLiveLevelChunkPacket(g.dimensionId, key.first, key.second);
        if (!level) return failed("serializeColumn");
        SerializedColumn result;
        result.level = {level->packetId, std::move(level->payload)};
        for (auto& sub : rt.serializeLiveSubChunkPackets(g.dimensionId, key.first, key.second))
            result.subs.push_back({sub.packetId, std::move(sub.payload)});
        if (result.subs.empty() || !result.validFor(g.dimensionId, key.first, key.second))
            return failed("serializeColumn");
        if (persistent) {
            result.persistentChunk = encodePersistentColumnFromPackets(rt, std::get<Pin>(pin)->sp.ptr, result);
            if (result.persistentChunk.empty()) return failed("serializeColumn");
        }
        auto check = ready(c, g, key);
        if (auto e = errorOf(check)) return *e;
        if (std::get<Pin>(check)->sp.ptr != std::get<Pin>(pin)->sp.ptr)
            return failure(ErrorCode::Busy, "serializeColumn", "Column changed");
        return result;
    });
}
Status launchReplayWorld(Context& c, LaunchWorldRequest const& request) {
    return onGameThread(c, "launchReplayWorld", {}, [&](Runtime& rt) -> Status {
        if (!core::replay::isReplayWorldId(request.levelId) || request.initialDimensionId < 0
            || request.initialDimensionId > 2)
            return invalid("launchReplayWorld");
        // Launch precedes the live Level; only the native bindings can be checked here.
        if (!rt.canLaunchReplayWorld() || (request.usePersistentChunks && !mc::persistentChunksBound(rt)))
            return unavailable("launchReplayWorld");
        auto progress = c.progress;
        {
            std::lock_guard lock(progress->mutex);
            if (rt.isInWorld() || rt.isInServer() || progress->launch.progress == NativeProgress::Pending)
                return failure(ErrorCode::Busy, "launchReplayWorld", "World active");
            progress->launch = {NativeProgress::Pending, request.levelId, {}};
        }
        core::replay::ReplayWorldSpec spec{
            request.worldName,
            request.spawnX,
            request.spawnY,
            request.spawnZ,
            request.worldTime,
            request.seed,
            request.voidGenerator,
            request.networkVersion,
            request.enableServerResourcePacks ? core::util::utf8ToPath(request.replayFilePath) : std::filesystem::path{},
            request.initialDimensionId
        };
        rt.launchReplayWorldAsync(
            request.levelId,
            std::move(spec),
            [progress, id = request.levelId](bool ok, std::string error) {
                std::lock_guard lock(progress->mutex);
                if (progress->launch.levelId == id)
                    progress->launch = {ok ? NativeProgress::Ready : NativeProgress::Failed, id, std::move(error)};
            }
        );
        return okStatus();
    });
}
Result<LaunchStatus> launchStatus(Context& c) {
    std::lock_guard lock(c.progress->mutex);
    return c.progress->launch;
}
Status leaveReplayWorld(Context& c, WorldGuard g) {
    return onGameThread(c, "leaveReplayWorld", g, [&](Runtime& rt) -> Status {
        if (!core::replay::isReplayWorldId(rt.activeWorldIdentity().levelId))
            return failure(ErrorCode::Rejected, "leaveReplayWorld", "Not a replay world");
        {
            std::lock_guard lock(c.progress->mutex);
            if (c.progress->cancelled) c.progress->cancelled->store(true);
            c.progress->dimension = {};
        }
        restorePresentation(c);
        rt.requestLeaveGameAsync();
        return okStatus();
    });
}
Status deleteReplayWorld(Context& c, std::string_view id) {
    return onGameThread(c, "deleteReplayWorld", {}, [&](Runtime& rt) -> Status {
        if (!core::replay::isReplayWorldId(id) || id == rt.activeWorldIdentity().levelId
            || std::filesystem::path(id).has_parent_path())
            return invalid("deleteReplayWorld");
        auto root = rt.worldsRootPath();
        if (root.empty()) return unavailable("deleteReplayWorld");
        rt.deleteWorldAsync(std::string(id), root);
        return okStatus();
    });
}
Status changeDimension(Context& c, WorldGuard g, DimensionChangeRequest const& request) {
    return onGameThread(c, "changeDimension", g, [&](Runtime& rt) -> Status {
        if (!rt.canChangeDimension()) return unavailable("changeDimension");
        auto p = request.spawnPos;
        if (request.targetDimensionId < 0 || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            return invalid("changeDimension");
        Teleport::Argument teleport{};
        teleport.generation              = nextGeneration();
        teleport.targetDimensionId       = request.targetDimensionId;
        teleport.relocateWithinDimension = g.dimensionId == teleport.targetDimensionId;
        auto& pose                       = teleport.targetPose.emplace();
        pose.x                           = p.x;
        pose.y                           = p.y;
        pose.z                           = p.z;
        pose.valid = pose.hasPosition = true;
        auto cancel                   = std::make_shared<std::atomic_bool>(false);
        teleport.cancellation.state   = cancel;
        auto progress                 = c.progress;
        {
            std::lock_guard lock(progress->mutex);
            if (progress->cancelled) progress->cancelled->store(true);
            progress->cancelled = cancel;
            progress->dimension = {NativeProgress::Pending, g.sessionId, request.targetDimensionId, false, {}};
        }
        rt.requestDimensionTeleport(std::move(teleport), [cancel, progress](auto result) {
            std::lock_guard lock(progress->mutex);
            if (cancel->load()) return;
            if (result.status != decltype(result.status)::Succeeded) {
                progress->dimension.progress = NativeProgress::Failed;
                progress->dimension.error    = "Teleport failed";
            }
        });
        return okStatus();
    });
}
Result<DimensionStatus> dimensionStatus(Context& c) {
    auto            state = client::sessionState(c);
    std::lock_guard lock(c.progress->mutex);
    auto&           d = c.progress->dimension;
    if (d.progress == NativeProgress::Pending) {
        if (d.sessionId != state.guard.sessionId) {
            d.progress = NativeProgress::Failed;
            d.error    = "Session changed";
        } else {
            d.waitingForAck = state.waitingForDimensionAck;
            if (state.worldReady && state.guard.dimensionId == d.targetDimensionId) d.progress = NativeProgress::Ready;
        }
    }
    return d;
}
Status retryDimensionChangeAck(Context& c, WorldGuard g) {
    return onGameThread(c, "retryDimensionChangeAck", g, [&](Runtime& rt) -> Status {
        auto d = std::get<DimensionStatus>(dimensionStatus(c));
        if (!d.waitingForAck || d.sessionId != g.sessionId || d.targetDimensionId != g.dimensionId
            || d.progress != NativeProgress::Pending)
            return failure(ErrorCode::StaleSession, "retryDimensionChangeAck", "Transition changed");
        return applied(rt.sendDimensionChangeAck(), "retryDimensionChangeAck");
    });
}
Status applyPacket(Context& c, WorldGuard g, uint16_t id, std::string_view data) {
    return onGameThread(c, "applyPacket", g, [&](Runtime& rt) -> Status {
        if (!id || id == ids::FullChunkData || id == ids::SubChunkPacket) return invalid("applyPacket");
        if (!rt.isPacketReplayReady()) return unavailable("applyPacket");
        return applied(rt.injectPacketOnGameThread(id, data), "applyPacket");
    });
}
Status applyLevelChunk(Context& c, WorldGuard g, std::string_view data) {
    return onGameThread(c, "applyLevelChunk", g, [&](Runtime& rt) -> Status {
        auto packet = core::protocol::parseLevelChunkPacket(data);
        if (!packet || packet->cacheEnabled || packet->dimensionId != g.dimensionId) return invalid("applyLevelChunk");
        return applied(rt.injectPacketOnGameThread(ids::FullChunkData, data), "applyLevelChunk");
    });
}
Status applySubChunk(Context& c, WorldGuard g, std::string_view data) {
    return onGameThread(c, "applySubChunk", g, [&](Runtime& rt) -> Status {
        auto packet = core::protocol::parseSubChunkPacket(data);
        if (!packet || packet->cacheEnabled || packet->dimensionId != g.dimensionId || packet->entries.empty())
            return invalid("applySubChunk");
        std::map<ColumnKey, Pin> pins;
        for (auto const& e : packet->entries) {
            if (e.result != core::protocol::kSubChunkResultSuccess
                && e.result != core::protocol::kSubChunkResultSuccessAllAir)
                continue;
            auto x = int64_t(packet->originX) + e.dx, z = int64_t(packet->originZ) + e.dz;
            if (!std::in_range<int32_t>(x) || !std::in_range<int32_t>(z)
                || !std::in_range<int8_t>(int64_t(packet->originY) + e.dy))
                return invalid("applySubChunk");
            ColumnKey key{x, z};
            if (pins.contains(key)) continue;
            auto pin = ready(c, g, key);
            if (auto err = errorOf(pin)) return *err;
            pins.emplace(key, std::get<Pin>(pin));
        }
        if (pins.empty()) return okStatus();
        return applied(rt.injectPacketOnGameThread(ids::SubChunkPacket, data), "applySubChunk");
    });
}
Status notifySubChunkLoaded(Context& c, WorldGuard g, ColumnKey k, int8_t y) {
    return onGameThread(c, "notifySubChunkLoaded", g, [&](Runtime& rt) {
        return applied(rt.notifySubChunkRequestManager(g.dimensionId, k.first, k.second, y), "notifySubChunkLoaded");
    });
}
Status markChunkDirty(Context& c, WorldGuard g, ColumnKey k) {
    return onGameThread(c, "markChunkDirty", g, [&](Runtime& rt) {
        return applied(rt.markChunkDirty(g.dimensionId, k.first, k.second), "markChunkDirty");
    });
}
Result<WorldSample> sampleWorld(Context& c, WorldGuard g) {
    return onGameThread<WorldSample>(c, "sampleWorld", g, [&](Runtime& rt) -> Result<WorldSample> {
        auto const& a = rt.anchors();
        auto level = liveLevel(g);
        if (!isSanePtr(level) || a.dimensionWeatherOff < 0 || a.weatherRainTargetOff < 0 || a.weatherLightningTargetOff < 0)
            return unavailable("sampleWorld", "Weather anchors unavailable");
        auto lookup = reinterpret_cast<platform::android::GetDimensionFn>(
            resolveInstanceVtableFn(level, a.clientLevelGetDimensionSlot, a.clientLevelGetDimensionVa, a));
        if (!lookup) return unavailable("sampleWorld", "Dimension unavailable");
        auto dim = lookup(level, g.dimensionId);
        if (!isSanePtr(dim.ptr)) return failed("sampleWorld");
        auto weather = readField<void*>(dim.ptr, a.dimensionWeatherOff);
        if (!isSanePtr(weather)) return failed("sampleWorld");
        WorldSample sample;
        sample.rainLevel = readField<float>(weather, a.weatherRainTargetOff);
        sample.lightningLevel = readField<float>(weather, a.weatherLightningTargetOff);
        if (!std::isfinite(sample.rainLevel) || !std::isfinite(sample.lightningLevel)) return failed("sampleWorld");
        auto pose = rt.readLivePose();
        if (pose.hasPosition) sample.observerFeet = Vec3{pose.x, platform::android::playerEyeToFeetY(pose.y), pose.z};
        std::lock_guard lock(c.mutex);
        if (c.observed.session != g.sessionId || !c.observed.time) return unavailable("sampleWorld", "No observed world time");
        sample.timeOfDay = *c.observed.time;
        sample.daylightCycle = c.observed.daylightCycle;
        sample.weatherCycle = c.observed.weatherCycle;
        return sample;
    });
}
Result<BlockPickResult> pickBlock(Context& c, WorldGuard g, Vec3 start, Vec3 end) {
    return onGameThread<BlockPickResult>(c, "pickBlock", g, [&](Runtime& rt) -> Result<BlockPickResult> {
        if (!rt.hasBlockRaycastHooks()) return unavailable("pickBlock");
        auto  x = end.x - start.x, y = end.y - start.y, z = end.z - start.z;
        float length = std::hypot(x, y, z);
        if (!std::isfinite(length) || length <= 0) return invalid("pickBlock");
        auto hit = rt.pickBlock({start.x, start.y, start.z}, {x / length, y / length, z / length}, length);
        if (!hit) return BlockPickResult{};
        return BlockPickResult{true, (*hit)[0], (*hit)[1], (*hit)[2], -1, {}};
    });
}
Result<std::vector<ActorKey>> enumerateActors(Context& c, WorldGuard g) {
    return onGameThread<std::vector<ActorKey>>(
        c,
        "enumerateActors",
        g,
        [&](Runtime& rt) -> Result<std::vector<ActorKey>> {
            if (!rt.hasActorEnumerationBinding()) return unavailable("enumerateActors");
            std::vector<ActorKey> keys;
            for (auto const& actor : rt.enumerateLiveActorsOnGameThread(g.dimensionId))
                keys.push_back({actor.uniqueId, actor.runtimeId});
            return keys;
        }
    );
}
namespace {
template <class T> bool snapshotField(void const* base, int32_t offset, T& out) {
    return isSanePtr(base) && offset >= 0
        && readProcessMemory(mc::stripTag(reinterpret_cast<uintptr_t>(base)) + offset, sizeof(T), &out);
}

void* snapshotActor(Runtime& rt, WorldGuard g, ActorKey key) {
    if (!key.uniqueId || key.uniqueId == -1 || !key.runtimeId || key.runtimeId == UINT64_MAX) return nullptr;
    auto const& a = rt.anchors();
    auto level = liveLevel(g);
    if (!rt.isOnGameThread() || !isSanePtr(level) || !isCodePtrInImage(a.levelFetchEntityVa, a)
        || !isCodePtrInImage(a.levelGetRuntimeEntityVa, a)) return nullptr;
    using Fetch = void* (*)(void*, int64_t, bool);
    using Lookup = void* (*)(void*, uint64_t, bool);
    auto raw = reinterpret_cast<Fetch>(mc::stripTag(a.levelFetchEntityVa))(level, key.uniqueId, false);
    uintptr_t vt{};
    if (!snapshotField(raw, 0, vt) || !isValidVtable(vt, a)
        || raw != reinterpret_cast<Lookup>(mc::stripTag(a.levelGetRuntimeEntityVa))(level, key.runtimeId, false))
        return nullptr;
    return raw;
}

bool syncSpawn(Context&, WorldGuard, Runtime&, void*, ActorState&);
bool appendLiveHud(Context&, WorldGuard, Runtime&, void*, ActorState const&, std::vector<Packet>&, std::string* failStep);

Status buildSpawn(Context& c, WorldGuard g, Runtime& rt, void* raw, ActorState& actor, char const* operation) {
    auto const& a = rt.anchors();
    auto create = reinterpret_cast<ActorTryCreateAddActorPacketFn>(
        resolveInstanceVtableFn(raw, a.actorTryCreateAddActorPacketSlot, 0, a)
    );
    if (create) {
        auto packet = create(raw);
        if (isSanePtr(packet.ptr)) {
            auto destroy = reinterpret_cast<DeleteVoidFn>(resolveInstanceVtableFn(packet.ptr, 1, 0, a));
            if (!destroy) return unavailable(operation, "Packet destructor unresolved");
            std::unique_ptr<void, DeleteVoidFn> owner(packet.ptr, destroy);
            auto id   = getPacketId(packet.ptr, a);
            auto body = rt.writeNativePacket(packet.ptr);
            if (id > 0 && id <= UINT16_MAX && !body.empty())
                actor.spawnPacket = Packet{static_cast<uint16_t>(id), std::move(body)};
        }
    }
    return applied(syncSpawn(c, g, rt, raw, actor), operation);
}
} // namespace

Result<ActorCaptureBatch> captureActorStates(Context& c, WorldGuard g, ActorCaptureOptions const& options) {
    constexpr auto operation = "captureActorStates";
    return onGameThread<ActorCaptureBatch>(c, operation, g, [&](Runtime& rt) -> Result<ActorCaptureBatch> {
        if (!rt.hasActorEnumerationBinding()) return unavailable(operation);
        auto* level = liveLevel(g);
        if (!isSanePtr(level)) return unavailable(operation, "Level unavailable");
        ActorKey local{};
        if (options.includeLocalActor) {
            auto const identity = rt.readLocalIdentity();
            if (identity.worldSessionId != g.sessionId || !identity.isValid())
                return unavailable(operation, "Untrusted identity");
            local = {*identity.uniqueId, *identity.runtimeId};
        }

        std::unordered_set<ActorKey, mc::ActorKeyHash> known;
        known.reserve(options.knownActors.size());
        known.insert(options.knownActors.begin(), options.knownActors.end());
        ActorCaptureBatch batch;
        batch.actors.reserve(known.size());
        auto const exclude = options.excludeActor;
        Status     status  = okStatus();
        auto capture = [&](void* raw, ActorState&& actor) {
            ActorKey const key{actor.uniqueId, actor.runtimeId};
            bool const captureLocal = options.includeLocalActor && key == local;
            bool const excluded = (exclude.uniqueId && key.uniqueId == exclude.uniqueId)
                               || (exclude.runtimeId && key.runtimeId == exclude.runtimeId);
            if (excluded && !captureLocal) return true;

            bool const unknown    = !excluded && !known.contains(key);
            bool const actorSpawn = unknown && options.unknownDetail == ActorDetail::WithSpawn;
            bool const localSpawn = captureLocal && options.localDetail == ActorDetail::WithSpawn;
            // Unknown Pose queries also supply the entity picker's labels.
            if ((unknown || localSpawn) && !mc::readActorMetadata(raw, actor)) return true;
            if (actorSpawn || localSpawn) {
                if (mc::stripTag(snapshotActor(rt, g, key)) != mc::stripTag(raw)) {
                    status = failed(operation);
                    return false;
                }
                status = buildSpawn(c, g, rt, raw, actor, operation);
                if (!isOk(status)) return false;
            }
            if (excluded) {
                batch.localActor = std::move(actor);
                return true;
            }
            if (captureLocal) {
                batch.localActor = actor;
                if (!localSpawn) batch.localActor->spawnPacket.reset();
                if (!actorSpawn) actor.spawnPacket.reset();
            }
            batch.actors.push_back(std::move(actor));
            return true;
        };
        if (!mc::visitActorPoses(rt, level, g.dimensionId, capture)) {
            if (auto e = errorOf(status)) return *e;
            return failed(operation);
        }
        // Some runtime lists omit the local player. Resolve just that identity in the guarded level.
        if (options.includeLocalActor && !batch.localActor) {
            auto const sharesLocalId = [&](ActorState const& actor) {
                return actor.uniqueId == local.uniqueId || actor.runtimeId == local.runtimeId;
            };
            if (std::any_of(batch.actors.begin(), batch.actors.end(), sharesLocalId)) return batch;
            if (auto* raw = snapshotActor(rt, g, local)) {
                auto actor = mc::readActorPose(raw, rt.anchors(), g.dimensionId, local);
                if (actor && !capture(raw, std::move(*actor))) return std::get<Error>(status);
            }
        }
        return batch;
    });
}

Result<std::optional<ActorState>> readActorState(Context& c, WorldGuard g, ActorKey key, ActorDetail detail) {
    return onGameThread<std::optional<ActorState>>(
        c,
        "readActorState",
        g,
        [&](Runtime& rt) -> Result<std::optional<ActorState>> {
            auto const& a = rt.anchors();
            if (!isSanePtr(liveLevel(g)) || !isCodePtrInImage(a.levelFetchEntityVa, a)
                || !isCodePtrInImage(a.levelGetRuntimeEntityVa, a)
                || a.actorIsAliveSlot < 0 || a.actorRemovedOff < 0 || a.actorStateVectorOff < 0 || a.actorRotationOff < 0
                || (detail == ActorDetail::WithSpawn && a.actorTryCreateAddActorPacketSlot < 0))
                return unavailable("readActorState");
            auto* raw = snapshotActor(rt, g, key);
            if (!raw) return std::optional<ActorState>{};
            auto actor = mc::readActorPose(raw, a, g.dimensionId, key);
            if (!actor || !mc::readActorMetadata(raw, *actor)) return std::optional<ActorState>{};
            if (detail == ActorDetail::WithSpawn) {
                auto status = buildSpawn(c, g, rt, raw, *actor, "readActorState");
                if (auto e = errorOf(status)) return *e;
            }
            return actor;
        }
    );
}
Result<std::optional<ActorState>> readLocalActor(Context& c, WorldGuard g, ActorDetail detail) {
    auto state = client::sessionState(c);
    if (!state.localIdentityTrusted) return unavailable("readLocalActor", "Untrusted identity");
    return readActorState(c, g, {state.localActorId, state.localRuntimeId}, detail);
}
Result<std::vector<Packet>> readInventoryAndHud(Context& c, WorldGuard g, ActorKey key) {
    return onGameThread<std::vector<Packet>>(c, "readInventoryAndHud", g, [&](Runtime& rt) -> Result<std::vector<Packet>> {
        auto actor = readActorState(c, g, key, ActorDetail::Pose);
        if (auto e = errorOf(actor)) return *e;
        if (!std::get<0>(actor) || !std::get<0>(actor)->isPlayer) return invalid("readInventoryAndHud");
        std::vector<Packet> packets;
        auto local = rt.readLocalIdentity();
        auto raw = snapshotActor(rt, g, key);
        if (!raw) {
            playback::log::warn(c, "readInventoryAndHud failed at step=snapshotActor");
            return failure(ErrorCode::Failed, "readInventoryAndHud", "snapshotActor failed");
        }
        {
            // No native calls under the observation lock. Full container images precede slot overrides.
            std::lock_guard lock(c.mutex);
            if (c.observed.session == g.sessionId) {
                bool const isLocal = local.worldSessionId == g.sessionId && local.uniqueId == key.uniqueId
                                  && local.runtimeId == key.runtimeId;
                if (isLocal) {
                    for (auto const& [slot, packet] : c.observed.inventory)
                        if ((slot >> 8) == 119 || (slot >> 8) == 120) packets.push_back(packet);
                }
                // Retain the last offhand seen by a snapshot across subsequent main-hand updates.
                // The observer writes the shared PlayerEquipment key; packet IDs never use the high bit.
                constexpr uint16_t offhandKey = ids::PlayerEquipment | 0x8000u;
                auto& equipment = c.observed.equipment;
                auto hand = equipment.find({ids::PlayerEquipment, key.runtimeId});
                if (hand != equipment.end() && hand->second.payload.size() >= 5 && hand->second.payload.back() == 119) {
                    equipment[{offhandKey, key.runtimeId}] = std::move(hand->second);
                    equipment.erase(hand);
                }
                bool const hasOffhand = isLocal && (c.observed.inventory.contains(119u << 8)
                                                 || c.observed.inventory.contains((119u << 8) + 1));
                for (auto const& [identity, packet] : equipment) {
                    if (identity.second != key.runtimeId) continue;
                    if (packet.packetId == ids::PlayerEquipment && (identity.first != offhandKey || hasOffhand)) continue;
                    packets.push_back(packet);
                }
            }
        }
        std::string failStep;
        if (!appendLiveHud(c, g, rt, raw, *std::get<0>(actor), packets, &failStep)) {
            if (failStep.empty()) failStep = "appendLiveHud";
            playback::log::warn(c, "readInventoryAndHud failed at step={}", failStep);
            return failure(ErrorCode::Failed, "readInventoryAndHud", std::move(failStep));
        }
        return packets;
    });
}
namespace {
struct BadUpdate {};
struct UpdateReader {
    std::string_view bytes;
    std::string_view take(size_t n) {
        if (n > bytes.size()) throw BadUpdate{};
        auto value = bytes.substr(0, n);
        bytes.remove_prefix(n);
        return value;
    }
    template <class T> T fixed() {
        T value;
        std::memcpy(&value, take(sizeof(T)).data(), sizeof(T));
        return value;
    }
    uint64_t wide() {
        auto value = core::protocol::readVarUInt(bytes);
        if (!value) throw BadUpdate{};
        return *value;
    }
    uint32_t word() {
        auto value = wide();
        if (value > UINT32_MAX) throw BadUpdate{};
        return static_cast<uint32_t>(value);
    }
    int32_t integer() {
        auto value = word();
        return static_cast<int32_t>((value >> 1) ^ (0u - (value & 1u)));
    }
};

// VarIntDataOutput writes network NBT. The archive and StringByteInput use fixed-width little endian.
template <class T> void appendFixed(std::string& out, T value) {
    out.append(reinterpret_cast<char const*>(&value), sizeof(value));
}
void appendNbtString(std::string& out, std::string_view text) {
    if (text.size() > UINT16_MAX) throw BadUpdate{};
    appendFixed(out, static_cast<uint16_t>(text.size()));
    out.append(text);
}
void transcodeTag(UpdateReader& in, std::string& out, uint8_t type, bool network, unsigned depth = 0) {
    if (depth > 64) throw BadUpdate{};
    auto string = [&] { appendNbtString(out, in.take(network ? in.word() : in.fixed<uint16_t>())); };
    switch (type) {
    case 1: out.append(in.take(1)); break;
    case 2: out.append(in.take(2)); break;
    case 3: appendFixed(out, network ? in.integer() : in.fixed<int32_t>()); break;
    case 4: {
        auto n = network ? in.wide() : in.fixed<uint64_t>();
        appendFixed(out, network ? (n >> 1) ^ (uint64_t{0} - (n & 1u)) : n);
        break;
    }
    case 5: out.append(in.take(4)); break;
    case 6: out.append(in.take(8)); break;
    case 8: string(); break;
    case 7:
    case 9:
    case 11:
    case 12: {
        uint8_t child = type == 11 ? 3 : 4;
        if (type == 9) {
            child = in.fixed<uint8_t>();
            if (child > 12) throw BadUpdate{};
            appendFixed(out, child);
        }
        auto n = network ? in.integer() : in.fixed<int32_t>();
        if (n < 0 || static_cast<size_t>(n) > in.bytes.size()) throw BadUpdate{};
        appendFixed(out, n);
        if (type == 7) out.append(in.take(n));
        else for (int32_t i = 0; i < n; ++i) transcodeTag(in, out, child, network, depth + 1);
        break;
    }
    case 10:
        for (;;) {
            auto child = in.fixed<uint8_t>();
            appendFixed(out, child);
            if (!child) break;
            string();
            transcodeTag(in, out, child, network, depth + 1);
        }
        break;
    default: throw BadUpdate{};
    }
}
void compoundHeader(UpdateReader& in, bool network) {
    if (in.fixed<uint8_t>() != 10) throw BadUpdate{};
    in.take(network ? in.word() : in.fixed<uint16_t>());
}
std::string saveCompound(Runtime& rt, void const* tag) {
    auto const& a = rt.anchors();
    if (!isSanePtr(tag) || mc::stripTag(readField<uintptr_t>(tag, 0)) != mc::stripTag(a.vtableCompoundTag))
        return {};
    PersistentOutput buffer(rt);
    bool const bodyOnly = isCodePtrInImage(a.compoundTagWriteVa, a);
    using Write = void (*)(void const*, McVarIntDataOutput*);
    reinterpret_cast<Write>(mc::stripTag(bodyOnly ? a.compoundTagWriteVa : a.nbtIoWriteVa))(tag, &buffer.output);
    auto bytes = buffer.take();
    UpdateReader in{bytes};
    if (!bodyOnly) compoundHeader(in, true);
    std::string out("\x0a\x00\x00", 3);
    transcodeTag(in, out, 10, true);
    if (!in.bytes.empty()) return {};
    return out;
}
std::string saveBlock(Runtime& rt, void* level, uint32_t runtimeId) {
    auto const& a = rt.anchors();
    auto palette = readField<void*>(level, a.levelBlockPaletteOff);
    if (!isSanePtr(palette)) return {};
    using GetBlock = void const* (*)(void const*, uint32_t const*);
    auto block = reinterpret_cast<GetBlock>(mc::stripTag(a.blockPaletteGetBlockVa))(palette, &runtimeId);
    if (!isSanePtr(block)) return {};
    return saveCompound(rt, static_cast<uint8_t const*>(block) + a.blockSerializationIdOff);
}

// Equipment carries network IDs. Resolve names once per world, never retain a native registry or actor pointer.
auto const& itemNames(Context& c, WorldGuard g) {
    static thread_local WorldGuard cached{};
    static thread_local std::unordered_map<int32_t, std::string> names;
    if (cached != g || names.empty()) {
        auto registry = serializeItemRegistry(c, g);
        if (errorOf(registry)) throw BadUpdate{};
        UpdateReader in{std::get<std::string>(registry)};
        std::unordered_map<int32_t, std::string> next;
        std::string scratch;
        for (auto n = in.word(); n; --n) {
            auto name = in.take(in.word());
            auto key = in.fixed<int16_t>();
            in.take(1);
            in.integer();
            compoundHeader(in, true);
            scratch.clear();
            transcodeTag(in, scratch, 10, true);
            next.emplace(key, name);
        }
        names.swap(next);
        cached = g;
    }
    return names;
}
std::string_view itemName(Context& c, WorldGuard g, int32_t id) {
    auto const& names = itemNames(c, g);
    auto it = names.find(id);
    return it == names.end() ? std::string_view{} : std::string_view{it->second};
}

struct PlayerInventory {
    void* container{};
    void const* (*get)(void*, int){};
    int selected{-1};

    bool resolve(Runtime& rt, void* player) {
        auto const& a = rt.anchors();
        void* supplies{};
        uintptr_t vt{};
        if (!rt.isOnGameThread() || !snapshotField(player, a.playerSuppliesOff, supplies) || !isSanePtr(supplies)
            || !isCodePtrInImage(a.playerGetSuppliesVa, a)
            || reinterpret_cast<void* (*)(void*)>(mc::stripTag(a.playerGetSuppliesVa))(player) != supplies
            || !snapshotField(supplies, a.playerInventoryContainerOff, container)
            || !snapshotField(container, 0, vt) || !isValidVtable(vt, a)
            || mc::stripTag(vt) != mc::stripTag(a.vtableInventory) || a.inventoryGetItemSlot < 0
            || !snapshotField(supplies, a.playerInventorySelectedOff, selected) || selected < 0 || selected >= 9)
            return false;
        get = reinterpret_cast<decltype(get)>(resolveInstanceVtableFn(container, a.inventoryGetItemSlot, 0, a));
        return get != nullptr;
    }
};

// Use the active version's empty descriptor and container fields. Never retain a native stack or its network ID.
struct SnapshotItem {
    int16_t id{};
    uint16_t count{}, damage{};
    int32_t blockRuntimeId{};
    std::string extra;

    std::string encode(bool fixedId) const {
        core::format::ByteBuffer wire;
        if (fixedId) appendFixed(wire.mBuffer, id);
        else wire.writeVarInt(id);
        if (id || fixedId) {
            appendFixed(wire.mBuffer, count);
            wire.writeUnsignedVarInt(damage);
            wire.writeBool(false);
            wire.writeVarInt(blockRuntimeId);
            wire.writeString(extra);
        }
        return std::move(wire.mBuffer);
    }
};

SnapshotItem readStack(Context& c, WorldGuard g, Runtime& rt, void const* item) {
    auto const& a = rt.anchors();
    std::array<uint8_t, 0x24> header{};
    if (!snapshotField(item, 0, header)) throw BadUpdate{};
    void* definition{};
    std::memcpy(&definition, header.data() + 8, sizeof(definition));
    if (!header[0x23] || (!definition && !header[0x22])) return {};
    if (definition && !isSanePtr(definition)) throw BadUpdate{};
    if (!mc::persistentItemExtractionReady(rt) || !isCodePtrInImage(a.compoundTagDeletingDtorVa, a)) throw BadUpdate{};
    using Save = McCompoundTagSret (*)(void const*, uint8_t const*);
    constexpr uint8_t clone = 2;
    auto saved = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(item, &clone);
    if (!isSanePtr(saved.ptr)) throw BadUpdate{};
    McTagOwner tag(saved.ptr, reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa)));
    auto bytes = saveCompound(rt, tag.get());
    UpdateReader in{bytes};
    compoundHeader(in, false);
    SnapshotItem result;
    std::string_view name;
    std::string nbt, place, destroy, scratch;
    while (auto type = in.fixed<uint8_t>()) {
        auto key = in.take(in.fixed<uint16_t>());
        if (type == 8 && key == "Name") name = in.take(in.fixed<uint16_t>());
        else if (type == 1 && key == "Count") result.count = in.fixed<uint8_t>();
        else if (type == 2 && key == "Damage") result.damage = in.fixed<uint16_t>();
        else if (type == 10 && key == "tag") transcodeTag(in, nbt, type, false);
        else if (type == 9 && (key == "CanPlaceOn" || key == "CanDestroy")) {
            auto& list = key == "CanPlaceOn" ? place : destroy;
            auto child = in.fixed<uint8_t>();
            auto n = in.fixed<uint32_t>();
            if (n && (child != 8 || n > in.bytes.size() / 2)) throw BadUpdate{};
            appendFixed(list, n);
            while (n--) appendNbtString(list, in.take(in.fixed<uint16_t>()));
        } else {
            scratch.clear();
            transcodeTag(in, scratch, type, false);
        }
    }
    if (name.empty() || !result.count) throw BadUpdate{};
    for (auto const& [id, text] : itemNames(c, g)) {
        if (text == name) {
            result.id = static_cast<int16_t>(id);
            break;
        }
    }
    if (!result.id) throw BadUpdate{};
    if (nbt.empty()) appendFixed(result.extra, uint16_t{});
    else {
        result.extra.assign("\xff\xff\x01\x0a\0\0", 6);
        result.extra += nbt;
    }
    for (auto const* list : {&place, &destroy}) {
        if (list->empty()) appendFixed(result.extra, uint32_t{});
        else result.extra += *list;
    }
    if (name == "minecraft:shield") appendFixed(result.extra, uint64_t{});
    return result;
}

bool validSnapshotPacket(Runtime& rt, uint16_t id, std::string_view payload) {
    ScopedMcSharedPtr packet(rt.createNativePacket(id));
    return isSanePtr(packet.sp.ptr) && rt.readNativePacket(packet.sp.ptr, payload)
        && rt.writeNativePacket(packet.sp.ptr) == payload;
}

// Bedrock 1.26.6x CerealOnly DataItemEntry writes DataItemType both as variant tag and payload field.
bool duplicateDataItemType(Runtime& rt) {
    auto probe = [&](bool dup) {
        core::format::ByteBuffer wire;
        wire.writeUnsignedVarInt64(0); // runtimeId
        wire.writeByte(1);             // 1 entry
        wire.writeUnsignedVarInt(7);   // AirSupply
        wire.writeUnsignedVarInt(1);   // Short
        if (dup) wire.writeUnsignedVarInt(1);
        appendFixed(wire.mBuffer, int16_t{0});
        wire.writeUnsignedVarInt(0);   // int props
        wire.writeUnsignedVarInt(0);   // float props
        wire.writeUnsignedVarInt64(0); // tick
        return validSnapshotPacket(rt, ids::SetActorData, wire.mBuffer);
    };
    if (probe(false)) return false;
    if (probe(true)) return true;
    throw BadUpdate{};
}

std::string spawnPlayerName(ActorState const& actor) {
    if (!actor.displayName.empty() && actor.displayName.size() <= 256) return actor.displayName;
    return "Player " + std::to_string(actor.uniqueId);
}

template <class T>
struct PlayerDataItem {
    uintptr_t vt;
    uint8_t type;
    uint16_t id;
    T value;
};

// The low flags word travels as metadata key 0. Newer actors store it in a separate component.
std::string playerMetadata(void* raw, std::string_view name, bool duplicateType, bool repairSpawn = false) {
    struct SynchedData {
        uintptr_t begin, end, capacity;
        uint64_t masks[6];
    } data{};
    auto reader = [](uintptr_t at, size_t n, void* dst) {
        at = mc::stripTag(at);
        return isSanePtr(reinterpret_cast<void const*>(at)) && readProcessMemory(at, n, dst);
    };
    auto probe = platform::android::probeEntityComponentBytes(
        reader, mc::stripTag(reinterpret_cast<uintptr_t>(raw)), fnv1a32("SynchedActorDataComponent"),
        sizeof(data), 0, &data, sizeof(data)
    );
    auto begin = mc::stripTag(data.begin), end = mc::stripTag(data.end), capacity = mc::stripTag(data.capacity);
    if (probe.stage != platform::android::ProbeStage::ok || !isSanePtr(reinterpret_cast<void const*>(begin))
        || !isSanePtr(reinterpret_cast<void const*>(end)) || !isSanePtr(reinterpret_cast<void const*>(capacity))
        || end < begin || capacity < end || (end - begin) % sizeof(uintptr_t) || (capacity - begin) % sizeof(uintptr_t))
        throw BadUpdate{};
    auto readItem = [&](uint16_t key, uint8_t type, auto& item) {
        uintptr_t ptr{};
        return end - begin >= (key + 1u) * sizeof(ptr) && reader(begin + key * sizeof(ptr), sizeof(ptr), &ptr)
            && reader(ptr, sizeof(item), &item) && item.id == key && item.type == type;
    };
    core::format::ByteBuffer wire;
    wire.writeByte(0);
    auto header = [&](uint32_t key, uint32_t type) {
        wire.writeUnsignedVarInt(key);
        wire.writeUnsignedVarInt(type);
        if (duplicateType) wire.writeUnsignedVarInt(type);
        ++wire.mBuffer.front();
    };
    // Preserve the other live flags (sneaking, swimming, etc.) when enabling both visibility bits.
    constexpr uint64_t canShowName = uint64_t{1} << 14, alwaysShowName = uint64_t{1} << 15;
    PlayerDataItem<uint64_t> flags{};
    bool haveFlags = readItem(0, 7, flags);
    if (!haveFlags) {
        using FlagWords = std::array<uint64_t, 3>; // ActorDataFlagComponent's 130/131-bit bitset
        auto const flagProbe = platform::android::probeEntityComponentBytes(
            reader, mc::stripTag(raw), fnv1a32("ActorDataFlagComponent"), sizeof(FlagWords), 0,
            &flags.value, sizeof(flags.value)
        );
        haveFlags = flagProbe.stage == platform::android::ProbeStage::ok;
    }
    constexpr uint64_t visibility = canShowName | alwaysShowName;
    bool writeName = !name.empty() && name.size() <= 256;
    if (repairSpawn) {
        // Only a confirmed empty tag needs repair. An unreadable tag may already be formatted.
        PlayerDataItem<McLibcxxString> item{};
        PlayerDataItem<uint8_t> always{};
        auto const liveName = readItem(4, 4, item) ? viewMcLibcxxString(&item.value) : std::string_view{};
        writeName = writeName && liveName.data() && liveName.empty();
        if (!writeName && (!haveFlags || (flags.value & visibility) == visibility)
            && readItem(81, 0, always) && always.value) return {};
    }
    if (haveFlags) {
        header(0, 7); // Actor flags, Int64
        wire.writeVarInt64(static_cast<int64_t>(flags.value | visibility));
    }
    if (writeName) {
        header(4, 4); // Name, String
        wire.writeString(name);
    }
    if (!repairSpawn) {
        for (uint16_t key : {7, 42}) { // AirSupply, AirSupplyMax
            PlayerDataItem<int16_t> entry{};
            static_assert(offsetof(PlayerDataItem<int16_t>, value) == 12);
            if (!readItem(key, 1, entry)) throw BadUpdate{};
            header(key, entry.type);
            appendFixed(wire.mBuffer, entry.value);
        }
    }
    header(81, 0); // NametagAlwaysShow, Byte
    wire.writeByte(1);
    return std::move(wire.mBuffer);
}

std::string actorDataPayload(uint64_t runtimeId, std::string_view metadata) {
    core::format::ByteBuffer wire;
    wire.writeUnsignedVarInt64(runtimeId);
    wire.write(metadata.data(), metadata.size());
    wire.writeUnsignedVarInt(0);   // integer properties
    wire.writeUnsignedVarInt(0);   // float properties
    wire.writeUnsignedVarInt64(0); // tick
    return std::move(wire.mBuffer);
}

bool fixedItemId(Runtime& rt) {
    ScopedMcSharedPtr equipment(rt.createNativePacket(ids::PlayerEquipment));
    if (!isSanePtr(equipment.sp.ptr)) throw BadUpdate{};
    auto hand = rt.writeNativePacket(equipment.sp.ptr);
    UpdateReader descriptor{hand};
    descriptor.wide();
    if (descriptor.bytes.size() != 4 && descriptor.bytes.size() != 11) throw BadUpdate{};
    return descriptor.bytes.size() == 11;
}

void skipDescriptor(UpdateReader& in, bool fixedId, SnapshotItem* live = nullptr) {
    auto id = fixedId ? in.fixed<int16_t>() : in.integer();
    if (!fixedId && !id) return;
    auto count = in.fixed<uint16_t>();
    auto damage = in.word();
    auto network = in.fixed<uint8_t>();
    if (network > 1) throw BadUpdate{};
    if (network) in.integer();
    auto block = in.integer();
    auto extra = in.take(in.word());
    if (live && id && id == live->id && count && damage == live->damage && extra == live->extra)
        live->blockRuntimeId = block;
}

// ItemStackBase::save has no network block ID. Match the same player's slot and item state;
// the count may have changed since observation. Never copy the session-local stack network ID.
void restoreBlockId(Context& c, WorldGuard g, uint64_t actor, int slot, bool fixedId, std::string_view slotPrefix,
                    SnapshotItem& item) {
    if (!item.id) return;
    std::lock_guard lock(c.mutex);
    auto const& cache = c.observed;
    if (cache.session != g.sessionId) return;
    auto update = cache.inventory.find(1 + slot);
    if (update != cache.inventory.end()) {
        UpdateReader in{update->second.payload};
        if (in.word() != 0 || in.word() != static_cast<uint32_t>(slot) || in.take(slotPrefix.size()) != slotPrefix)
            throw BadUpdate{};
        skipDescriptor(in, fixedId, &item);
        if (!in.bytes.empty()) throw BadUpdate{};
    } else if (auto full = cache.inventory.find(0); full != cache.inventory.end()) {
        UpdateReader in{full->second.payload};
        if (in.word() != 0) throw BadUpdate{};
        if (in.word() > static_cast<uint32_t>(slot)) {
            for (int i = 0; i < slot; ++i) skipDescriptor(in, fixedId);
            skipDescriptor(in, fixedId, &item);
        }
    }
    if (item.blockRuntimeId) return;
    auto hand = cache.equipment.find({ids::PlayerEquipment, actor});
    if (hand == cache.equipment.end()) return;
    UpdateReader in{hand->second.payload};
    if (in.wide() != actor || in.bytes.size() < 4 || in.bytes.back() != 0 || in.bytes[in.bytes.size() - 2] != slot)
        return;
    skipDescriptor(in, fixedId, &item);
    if (in.bytes.size() != 3) throw BadUpdate{};
}

std::string inventorySlotPrefix(Runtime& rt, bool fixedId) {
    ScopedMcSharedPtr empty(rt.createNativePacket(50));
    if (!isSanePtr(empty.sp.ptr)) throw BadUpdate{};
    auto body = rt.writeNativePacket(empty.sp.ptr);
    auto air  = SnapshotItem{}.encode(fixedId);
    auto tryParse = [&](bool fixedContainerByte) -> std::optional<std::string> {
        try {
            UpdateReader in{body};
            if (fixedContainerByte) (void)in.fixed<uint8_t>();
            else (void)in.word(); // container
            (void)in.word();      // slot
            if (!in.bytes.ends_with(air)) return std::nullopt;
            in.bytes.remove_suffix(air.size());
            std::string prefix(in.bytes);
            std::string probe{char(0), char(0)};
            probe.append(prefix);
            probe.append(air);
            if (!validSnapshotPacket(rt, 50, probe)) return std::nullopt;
            return prefix;
        } catch (BadUpdate const&) {
            return std::nullopt;
        }
    };
    if (auto prefix = tryParse(false)) return *prefix;
    if (auto prefix = tryParse(true)) return *prefix;
    throw BadUpdate{};
}

core::protocol::MinimalAddPlayerSpec playerSpec(Runtime& rt, WorldGuard g, void* raw, ActorState const& actor) {
    core::protocol::MinimalAddPlayerSpec spec;
    spec.uniqueId = actor.uniqueId;
    spec.runtimeId = actor.runtimeId;
    spec.name = spawnPlayerName(actor);
    auto const& a = rt.anchors();
    // snapshotActor has already matched both actor IDs in this session. Remote players own their UUID.
    if (auto uuid = playerUuid(raw, a)) {
        spec.uuid = *uuid;
    } else {
        auto local = rt.readLocalIdentity();
        if (local.worldSessionId != g.sessionId || local.uniqueId != actor.uniqueId || local.runtimeId != actor.runtimeId
            || !local.uuid || !core::protocol::isNonZeroUuid(*local.uuid)) throw BadUpdate{};
        spec.uuid = *local.uuid;
    }
    spec.x = actor.position.x;
    spec.y = actor.position.y - core::camera::kPlayerEyeHeight;
    spec.z = actor.position.z;
    spec.pitch = actor.pitch;
    spec.yaw = actor.yaw;
    spec.headYaw = actor.headYaw;
    int const rawGameType = isCodePtrInImage(a.playerGetGameTypeVa, a)
        ? reinterpret_cast<int (*)(void*)>(mc::stripTag(a.playerGetGameTypeVa))(raw) : -1;
    spec.gameType = core::protocol::resolvePlayerGameType(rawGameType, levelDefaultGameType());
    return spec;
}

bool syncSpawn(Context& c, WorldGuard g, Runtime& rt, void* raw, ActorState& actor) try {
    bool synthesize = actor.isPlayer && (!actor.spawnPacket || actor.spawnPacket->packetId != ids::AddPlayer);
    bool coreFallback = false;
    core::protocol::MinimalAddPlayerSpec spec;
    if (synthesize) {
        spec = playerSpec(rt, g, raw, actor);
        auto payload = platform::android::AndroidNativePacketCodec{}.encodeMinimalAddPlayer(spec);
        coreFallback = payload.empty();
        if (coreFallback) payload = core::protocol::encodeMinimalAddPlayer(spec);
        if (payload.empty()) return false;
        actor.spawnPacket = Packet{ids::AddPlayer, std::move(payload)};
    }
    if (!actor.spawnPacket) return true;
    auto& [id, body] = *actor.spawnPacket;
    if (id != ids::AddActor && id != ids::AddPlayer && id != ids::AddItemActor) return true;
    void* state{};
    StateVectorData live{};
    if (!snapshotField(raw, rt.anchors().actorStateVectorOff, state) || !snapshotField(state, 0, live)) return false;
    auto v = live.posDelta;
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) return false;
    UpdateReader in{body};
    if (id == ids::AddPlayer) {
        in.take(16);
        in.take(in.word());
    } else in.wide();
    if (in.wide() != actor.runtimeId) return false;
    if (id == ids::AddItemActor) skipDescriptor(in, fixedItemId(rt));
    else in.take(in.word()); // actor identifier or player platform ID
    auto pos = actor.position;
    if (id == ids::AddPlayer) pos.y -= core::camera::kPlayerEyeHeight;
    float values[]{pos.x, pos.y, pos.z, v.x, v.y, v.z, actor.pitch, actor.yaw, actor.headYaw, actor.bodyYaw.value_or(actor.yaw)};
    size_t count = id == ids::AddItemActor ? 6 : id == ids::AddPlayer ? 9 : 10;
    auto offset = body.size() - in.bytes.size();
    in.take(count * sizeof(float));
    std::memcpy(body.data() + offset, values, count * sizeof(float));
    if (!synthesize) return true;
    auto heldOffset = body.size() - in.bytes.size();
    bool fixedId = fixedItemId(rt);
    // The core encoder always writes an eight-byte air item. Parse its source layout before replacing it.
    skipDescriptor(in, coreFallback || fixedId);
    auto heldSize = body.size() - in.bytes.size() - heldOffset;
    auto const gameType = in.integer();
    if (!core::protocol::isExplicitPlayerGameType(gameType) || gameType != spec.gameType) {
        log::warn(c, "Encoded AddPlayer game type mismatch: expected={} actual={}", spec.gameType, gameType);
    }
    auto metadataOffset = body.size() - in.bytes.size();
    bool replaceMetadata = !in.word();
    PlayerInventory inventory;
    SnapshotItem item;
    auto const vt = mc::stripTag(readField<uintptr_t>(raw, 0));
    bool const remote = vt && vt == mc::stripTag(rt.anchors().vtableRemotePlayer);
    if (inventory.resolve(rt, raw)) {
        item = readStack(c, g, rt, inventory.get(inventory.container, inventory.selected));
        if (item.id && !remote)
            restoreBlockId(c, g, actor.runtimeId, inventory.selected, fixedId, inventorySlotPrefix(rt, fixedId), item);
    } else if (!remote) {
        // A remote actor may only have replicated equipment, without a local inventory container.
        return false;
    }
    auto encodedHeld = item.encode(fixedId);
    if (!replaceMetadata) {
        body.replace(heldOffset, heldSize, encodedHeld);
        return validSnapshotPacket(rt, id, body);
    }
    auto baseBody = body;
    for (bool dup : {false, true}) {
        auto candidate = baseBody;
        candidate.replace(metadataOffset, 1, playerMetadata(raw, spec.name, dup));
        candidate.replace(heldOffset, heldSize, encodedHeld);
        if (validSnapshotPacket(rt, id, candidate)) {
            body = std::move(candidate);
            return true;
        }
    }
    return false;
} catch (BadUpdate const&) {
    return false;
}

bool appendLiveHud(
    Context&             c,
    WorldGuard           g,
    Runtime&             rt,
    void*                raw,
    ActorState const&    actor,
    std::vector<Packet>& out,
    std::string*         failStep
) {
    auto const runtimeId = actor.runtimeId;
    std::string step = "inventory.resolve";
    try {
    constexpr uint16_t slotId = 50, hotbarId = 48;
    auto               setFail = [&](std::string msg) {
        if (failStep) *failStep = std::move(msg);
        return false;
    };
    PlayerInventory inventory;
    if (!inventory.resolve(rt, raw)) return setFail("inventory.resolve");
    step          = "fixedItemId";
    bool fixedId  = fixedItemId(rt);
    step          = "inventorySlotPrefix";
    auto prefix   = inventorySlotPrefix(rt, fixedId);
    auto local    = rt.readLocalIdentity();
    bool const localInventory = local.worldSessionId == g.sessionId && local.runtimeId == runtimeId;
    // If only equipment packets were observed, copy their descriptors into the corresponding HUD
    // containers. Explicit inventory observations take priority over equipment of unknown age.
    auto slotPacket = [&](int container, int slot, std::string_view item) {
        std::string payload{static_cast<char>(container), static_cast<char>(slot)};
        payload.append(prefix);
        payload.append(item);
        if (!validSnapshotPacket(rt, slotId, payload)) {
            step = "slotPacket(container=" + std::to_string(container) + ",slot=" + std::to_string(slot)
                 + ",size=" + std::to_string(payload.size()) + ")";
            throw BadUpdate{};
        }
        return Packet{slotId, std::move(payload)};
    };
    std::vector<Packet> equipmentSlots;
    auto observed = [&](int container, int slot) {
        return std::any_of(out.begin(), out.end(), [&](Packet const& p) {
            if (p.packetId != 49 && p.packetId != slotId) return false;
            UpdateReader r{p.payload};
            return r.word() == static_cast<uint32_t>(container)
                && (p.packetId == 49 || r.word() == static_cast<uint32_t>(slot));
        });
    };
    for (auto const& packet : out) {
        bool armor = packet.packetId == ids::MobArmorEquipment;
        if (!armor && packet.packetId != ids::PlayerEquipment) continue;
        step = "equipmentSlot";
        UpdateReader r{packet.payload};
        if (r.wide() != runtimeId) continue;
        if (!armor && (r.bytes.size() < 4 || r.bytes.back() != 119)) continue;
        int container = armor ? 120 : 119;
        for (int i = 0; i < (armor ? 4 : 1); ++i) {
            auto start = r.bytes;
            skipDescriptor(r, fixedId);
            if (!armor && r.bytes.size() != 3) {
                return setFail(
                    "equipmentSlot(container=" + std::to_string(container) + ",slot=" + std::to_string(i)
                    + ",remaining=" + std::to_string(r.bytes.size()) + ")"
                );
            }
            if (!observed(container, i))
                equipmentSlots.push_back(slotPacket(container, i, start.substr(0, start.size() - r.bytes.size())));
        }
    }
    for (auto& slot : equipmentSlots) out.push_back(std::move(slot));
    // Empty offhand and armor slots may never receive an equipment or inventory packet.
    for (int slot = 0; slot < 36; ++slot) {
        step      = "readStack(slot=" + std::to_string(slot) + ")";
        auto item = readStack(c, g, rt, inventory.get(inventory.container, slot));
        if (localInventory) restoreBlockId(c, g, runtimeId, slot, fixedId, prefix, item);
        out.push_back(slotPacket(0, slot, item.encode(fixedId)));
    }
    step = "hotbar";
    std::string hotbar{static_cast<char>(inventory.selected), char(0), char(1)};
    if (!validSnapshotPacket(rt, hotbarId, hotbar)) return setFail("hotbar");
    out.push_back({hotbarId, std::move(hotbar)});
    step          = "duplicateDataItemType";
    bool dupType  = duplicateDataItemType(rt);
    step          = "playerMetadata";
    auto metadata = playerMetadata(raw, actor.displayName, dupType);
    if (metadata.front()) {
        step = "setActorData";
        auto wire = actorDataPayload(runtimeId, metadata);
        if (!validSnapshotPacket(rt, ids::SetActorData, wire)) {
            auto hex32 = [](std::string_view s) {
                static constexpr char kHex[] = "0123456789abcdef";
                size_t const n = std::min<size_t>(s.size(), 32);
                std::string h;
                h.reserve(n * 2);
                for (size_t i = 0; i < n; ++i) {
                    auto b = static_cast<unsigned char>(s[i]);
                    h.push_back(kHex[b >> 4]);
                    h.push_back(kHex[b & 0x0f]);
                }
                return h;
            };
            ScopedMcSharedPtr emptyPkt(rt.createNativePacket(ids::SetActorData));
            std::string emptyHex = isSanePtr(emptyPkt.sp.ptr) ? hex32(rt.writeNativePacket(emptyPkt.sp.ptr)) : "";
            std::string wireHex  = hex32(wire);
            ScopedMcSharedPtr probePkt(rt.createNativePacket(ids::SetActorData));
            bool readOk = isSanePtr(probePkt.sp.ptr) && rt.readNativePacket(probePkt.sp.ptr, wire);
            std::string rtHex = readOk ? hex32(rt.writeNativePacket(probePkt.sp.ptr)) : "";
            return setFail("setActorData(empty=" + emptyHex + ",wire=" + wireHex + ",readOk=" + (readOk ? "1" : "0") + ",rt=" + rtHex + ")");
        }
        out.push_back({ids::SetActorData, std::move(wire)});
    }
    return true;
    } catch (BadUpdate const&) {
        if (failStep && failStep->empty()) *failStep = step.empty() ? "BadUpdate" : step;
        return false;
    }
}

// Bedrock 1.26.6x CerealOnly MobEquipment/MobArmorEquipment serialize NetworkItemStackDescriptor
// unconditionally (int16 id + uint16 count + uvarint32 aux + optional netId + uvarint32 blockId + extra,
// 8 zero bytes for an empty slot) instead of early-returning after a single zero varint32 id.
bool usesCerealEquipmentDescriptor(Runtime& rt, uint16_t packetId) {
    static std::atomic<int> cachedHand{-1};
    static std::atomic<int> cachedArmor{-1};
    auto& slot = (packetId == ids::PlayerEquipment) ? cachedHand : cachedArmor;
    int const cached = slot.load(std::memory_order_acquire);
    if (cached >= 0) return cached != 0;
    auto sp = rt.createNativePacket(packetId);
    if (!isSanePtr(sp.ptr)) return false;
    auto const empty = rt.writeNativePacket(sp.ptr);
    rt.releaseNativeSharedPtr(sp);
    // ManualOnly empty packet: MobEquipment=5B (1+1+3), MobArmorEquipment=6B (1+5*1).
    // CerealOnly empty packet: MobEquipment=12B (1+8+3), MobArmorEquipment=41B (1+5*8).
    bool const cereal = (packetId == ids::PlayerEquipment) ? (empty.size() >= 12) : (empty.size() >= 41);
    slot.store(cereal ? 1 : 0, std::memory_order_release);
    return cereal;
}

// Reconstruct the descriptor from this packet, even if the actor has since changed equipment.
std::string saveEquipment(Context& c, WorldGuard g, Runtime& rt, void* level, UpdateReader& in, bool cereal) {
    int32_t id = 0;
    uint16_t count = 0;
    uint32_t damage = 0;
    uint32_t blockId = 0;
    UpdateReader extra{{}};
    if (cereal) {
        id = static_cast<int32_t>(in.fixed<int16_t>());
        count = in.fixed<uint16_t>();
        damage = in.word();
        auto const hasStackNetworkId = in.fixed<uint8_t>();
        if (hasStackNetworkId > 1) throw BadUpdate{};
        if (hasStackNetworkId) in.integer(); // Stack network IDs are session-local.
        blockId = in.word();
        extra = UpdateReader{in.take(in.word())};
        if (!id) return {};
    } else {
        id = in.integer();
        if (!id) return {};
        count = in.fixed<uint16_t>();
        damage = in.word();
        auto const hasStackNetworkId = in.fixed<uint8_t>();
        if (hasStackNetworkId > 1) throw BadUpdate{};
        if (hasStackNetworkId) in.integer(); // Stack network IDs are session-local.
        blockId = static_cast<uint32_t>(in.integer());
        extra = UpdateReader{in.take(in.word())};
    }
    auto name = itemName(c, g, id);
    if (name.empty() || !count || count > UINT8_MAX || damage > UINT16_MAX) throw BadUpdate{};
    std::string bytes("\x0a\x00\x00", 3);
    auto field = [&](uint8_t type, std::string_view key) {
        appendFixed(bytes, type);
        appendNbtString(bytes, key);
    };
    field(8, "Name");
    appendNbtString(bytes, name);
    field(1, "Count");
    appendFixed(bytes, static_cast<uint8_t>(count));
    field(2, "Damage");
    appendFixed(bytes, static_cast<uint16_t>(damage));
    if (blockId) {
        auto block = saveBlock(rt, level, blockId);
        if (block.size() < 4) throw BadUpdate{};
        field(10, "Block");
        bytes.append(block, 3);
    }
    if (!extra.bytes.empty()) {
        auto marker = extra.fixed<uint16_t>();
        if (marker) {
            if (marker == UINT16_MAX && extra.fixed<uint8_t>() != 1) throw BadUpdate{};
            compoundHeader(extra, false);
            field(10, "tag");
            transcodeTag(extra, bytes, 10, false);
        }
        for (auto key : {"CanPlaceOn", "CanDestroy"}) {
            auto n = extra.fixed<uint32_t>();
            if (!n) continue;
            if (n > extra.bytes.size() / 2) throw BadUpdate{};
            field(9, key);
            appendFixed(bytes, uint8_t{8});
            appendFixed(bytes, n);
            while (n--) appendNbtString(bytes, extra.take(extra.fixed<uint16_t>()));
        }
    }
    bytes.push_back('\0');
    auto const& a = rt.anchors();
    auto source = readPersistentTag(a, bytes);
    if (!source) throw BadUpdate{};
    using FromTag = McItemStackSret (*)(void const*);
    using Save = McCompoundTagSret (*)(void const*, uint8_t const*);
    auto stack = reinterpret_cast<FromTag>(mc::stripTag(a.itemStackFromTagVa))(source.get());
    McTagOwner destroyStack(stack.bytes, reinterpret_cast<McDestructor>(mc::stripTag(a.itemStackDtorVa)));
    if (!stack.bytes[0x23] || (!readField<void*>(stack.bytes, 8) && !stack.bytes[0x22])) throw BadUpdate{};
    constexpr uint8_t clone = 2;
    auto saved = reinterpret_cast<Save>(mc::stripTag(a.itemStackBaseSaveVa))(stack.bytes, &clone);
    if (!isSanePtr(saved.ptr)) throw BadUpdate{};
    McTagOwner tag(saved.ptr, reinterpret_cast<McDestructor>(mc::stripTag(a.compoundTagDeletingDtorVa)));
    auto result = saveCompound(rt, tag.get());
    if (result.empty()) throw BadUpdate{};
    return result;
}
} // namespace

void restoreReplayNametag(Runtime& rt, void* player, core::protocol::AddPlayerHeader const& spawn) try {
    // Old recordings and minimal spawns may carry only the AddPlayer header name.
    auto metadata = playerMetadata(player, spawn.name, false, true);
    if (metadata.empty()) return;
    if (duplicateDataItemType(rt)) metadata = playerMetadata(player, spawn.name, true, true);
    auto wire = actorDataPayload(spawn.runtimeId, metadata);
    if (!validSnapshotPacket(rt, ids::SetActorData, wire) || !rt.injectPacketOnGameThread(ids::SetActorData, wire))
        log::warn(activeContext(), "Failed to restore replay player nametag for runtime {}", spawn.runtimeId);
} catch (BadUpdate const&) {
    log::warn(activeContext(), "Unable to read replay player metadata for runtime {}", spawn.runtimeId);
}

Result<PersistentUpdates> readPersistentUpdates(Context& c, WorldGuard g, uint16_t id, std::string_view payload) try {
    return onGameThread<PersistentUpdates>(c, "readPersistentUpdates", g, [&](Runtime& rt) -> Result<PersistentUpdates> {
        bool const hand = id == ids::PlayerEquipment;
        bool const equipment = hand || id == ids::MobArmorEquipment;
        if (!equipment && id != ids::UpdateBlock && id != ids::UpdateBlockSynced && id != ids::UpdateSubChunkBlocks)
            return PersistentUpdates{};
        if (equipment ? !mc::persistentItemExtractionReady(rt) : !mc::persistentBlockExtractionReady(rt))
            return unavailable("readPersistentUpdates");
        auto level = liveLevel(g);
        if (!isSanePtr(level)) return failed("readPersistentUpdates");
        UpdateReader in{payload};
        PersistentUpdates out;
        try {
            if (equipment) {
                using Slot = core::format::PersistentItemSlotKind;
                bool const cereal = usesCerealEquipmentDescriptor(rt, id);
                auto actor = in.wide();
                auto emit = [&](Slot slot) {
                    auto& entry = out.items.emplace_back();
                    entry.actorRuntimeId = actor;
                    entry.slot = slot;
                    entry.itemNbt = saveEquipment(c, g, rt, level, in, cereal);
                    entry.wasNonEmpty = !entry.itemNbt.empty();
                };
                if (hand) {
                    if (in.bytes.size() < 4) throw BadUpdate{};
                    auto container = static_cast<uint8_t>(in.bytes.back());
                    if (container != 0 && container != 119) return out;
                    emit(container == 0 ? Slot::MainHand : Slot::Offhand);
                    in.take(3); // Inventory slot, hotbar slot, container ID.
                } else {
                    for (auto slot : {Slot::ArmorHead, Slot::ArmorChest, Slot::ArmorLegs, Slot::ArmorFeet, Slot::ArmorBody})
                        emit(slot);
                }
            } else {
                bool const batch = id == ids::UpdateSubChunkBlocks;
                bool const signedY = playback::game::system::protocolVersion(c) >= 944;
                auto readBlock = [&](uint32_t layer) {
                    auto& entry = out.blocks.emplace_back();
                    entry.x = in.integer();
                    entry.y = signedY ? in.integer() : static_cast<int32_t>(in.word());
                    entry.z = in.integer();
                    auto runtimeId = in.word();
                    in.word(); // Update flags.
                    entry.layer = batch ? layer : in.word();
                    if (batch || id == ids::UpdateBlockSynced) {
                        in.wide(); // Synchronised actor ID and transition type.
                        in.wide();
                    }
                    entry.blockNbt = saveBlock(rt, level, runtimeId);
                    if (entry.blockNbt.empty()) throw BadUpdate{};
                };
                if (batch) {
                    for (int i = 0; i < 3; ++i) in.integer(); // Subchunk origin.
                    for (uint32_t layer : {0u, 1u}) {
                        auto n = in.word();
                        if (n > 4096 || n > in.bytes.size() / 7) throw BadUpdate{};
                        while (n--) readBlock(layer);
                    }
                } else readBlock(0);
            }
            if (!in.bytes.empty()) {
                log::warn(c, "readPersistentUpdates failed: packetId={} len={} rem={}", id, payload.size(), in.bytes.size());
                return invalid("readPersistentUpdates");
            }
            return out;
        } catch (BadUpdate const&) {
            log::warn(c, "readPersistentUpdates failed: packetId={} len={} rem={}", id, payload.size(), in.bytes.size());
            return invalid("readPersistentUpdates");
        }
    });
} catch (BadUpdate const&) {
    return invalid("readPersistentUpdates");
} catch (...) {
    return failed("readPersistentUpdates");
}
Status applyPersistentBlockUpdates(
    Context&                                                  c,
    WorldGuard                                                g,
    std::span<core::format::PersistentBlockUpdateEntry const> entries
) {
    return onGameThread(c, "applyPersistentBlockUpdates", g, [&](Runtime& rt) -> Status {
        if (!rt.hasPersistentBlockHooks()) return unavailable("applyPersistentBlockUpdates");
        core::format::PersistentBlockUpdates batch{
            g.dimensionId,
            {entries.begin(), entries.end()}
        };
        return applied(
            rt.applyPersistentBlockUpdatesOnGameThread(batch).applied == entries.size(),
            "applyPersistentBlockUpdates"
        );
    });
}
Status applyPersistentItemUpdate(Context& c, WorldGuard g, core::format::PersistentItemUpdateEntry const& entry) {
    return onGameThread(c, "applyPersistentItemUpdate", g, [&](Runtime& rt) {
        return applied(rt.applyPersistentItemUpdateOnGameThread(entry), "applyPersistentItemUpdate");
    });
}
void setEntityPoseSampler(Context& c, core::replay::EntityPoseSampler sampler) noexcept {
    std::lock_guard lock(c.mutex);
    c.entityPoseSampler = sampler;
}

Status applyEntityMoveSample(Context& c, WorldGuard g, core::format::EntityMoveSample const& move) {
    return onGameThread(c, "applyEntityMoveSample", g, [&](Runtime& rt) -> Status {
        if (!core::protocol::isValidMoveSample(move)) return invalid("applyEntityMoveSample");
        return applied(rt.applyEntityMoveSampleOnGameThread(move), "applyEntityMoveSample");
    });
}
Status resetEntityInterpolation(Context& c, WorldGuard g, uint64_t id) {
    return onGameThread(c, "resetEntityInterpolation", g, [&](Runtime& rt) {
        return applied(rt.resetEntityInterpolationOnGameThread(id), "resetEntityInterpolation");
    });
}
Status holdItemUseBetweenTicks(Context& c, WorldGuard g) {
    return onGameThread(c, "holdItemUseBetweenTicks", g, [&](Runtime& rt) -> Status {
        auto const& a = rt.anchors();
        auto level = liveLevel(g);
        if (!rt.hasActorEnumerationBinding() || !a.hasItemInUseComponentAnchors() || a.itemInUsePayloadOff != 0x50
            || a.itemInUseStride != 0x10 || a.itemInUseItemOff != 0 || a.itemInUseDurationOff != 8
            || !isCodePtrInImage(a.levelFetchEntityVa, a) || !isSanePtr(level))
            return unavailable("holdItemUseBetweenTicks");
        auto local = rt.readLocalIdentity();
        if (local.worldSessionId != g.sessionId || !local.isValid()) return unavailable("holdItemUseBetweenTicks");
        using Fetch = void* (*)(void*, int64_t, bool);
        auto fetchActor = reinterpret_cast<Fetch>(mc::stripTag(a.levelFetchEntityVa));
        struct Use {
            uint64_t runtimeId;
            uintptr_t item;
            int32_t duration;
        };
        using Uses = std::unordered_map<int64_t, Use>;
        static thread_local WorldGuard previousGuard{};
        static thread_local Uses previous;
        Uses next;
        for (auto const& actor : rt.enumerateLiveActorsOnGameThread(g.dimensionId)) {
            if (!actor.isPlayer || actor.runtimeId == *local.runtimeId || actor.uniqueId == *local.uniqueId
                || actor.dimensionId != g.dimensionId) continue;
            auto raw = fetchActor(level, actor.uniqueId, false);
            if (!isSanePtr(raw)) continue;
            auto address = mc::stripTag(reinterpret_cast<uintptr_t>(raw));
            if (probeEnttActorComponent<uint64_t>(address, platform::android::kRuntimeIdComponentId) != actor.runtimeId)
                continue;
            uint8_t bytes[0x10]{};
            void* component{};
            auto reader = [&](uintptr_t at, size_t size, void* out) {
                if (!readProcessMemory(at, size, out)) return false;
                if (out == bytes) component = reinterpret_cast<void*>(at);
                return true;
            };
            auto probe = platform::android::probeEntityComponentBytes(
                reader, address, a.itemInUseTypeHash, a.itemInUseStride, 0, bytes, sizeof(bytes)
            );
            if (probe.stage != platform::android::ProbeStage::ok || !isSanePtr(component)) continue;
            Use use{actor.runtimeId, 0, 0};
            std::memcpy(&use.item, bytes + a.itemInUseItemOff, sizeof(use.item));
            std::memcpy(&use.duration, bytes + a.itemInUseDurationOff, sizeof(use.duration));
            if (auto it = previous.find(actor.uniqueId); previousGuard == g && it != previous.end()
                && it->second.runtimeId == use.runtimeId && it->second.item == use.item && use.duration < it->second.duration) {
                use.duration = it->second.duration;
                writeField(component, a.itemInUseDurationOff, use.duration);
            }
            next.emplace(actor.uniqueId, use);
        }
        previousGuard = g;
        previous.swap(next);
        return okStatus();
    });
}
} // namespace world
} // namespace playback::game
